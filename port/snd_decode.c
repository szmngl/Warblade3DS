// snd_decode.c: decodes a sound file (MP3/OGG) to 16-bit mono, at most MAX_RATE Hz, for the
// 3DS sound chip. Kept free of 3DS headers so it can be tested on a PC.
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "snd_decode.h"

#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_SIMD
#include "dr_mp3.h"

#define STB_VORBIS_NO_PUSHDATA_API
#include "stb_vorbis.inc"

static const char *Ext(const char *path)
{
    const char *dot = strrchr(path, '.');
    return dot ? dot + 1 : "";
}

// Mixes `ch` interleaved channels down to mono and resamples to at most MAX_RATE.
static bool ToMono(const int16_t *in, uint64_t frames, int ch, unsigned rate, SndPcm *out)
{
    unsigned outRate = rate > SND_MAX_RATE ? SND_MAX_RATE : rate;
    uint64_t outFrames, i;
    int16_t *mono;

    if (frames == 0 || ch < 1)
        return false;
    outFrames = frames * outRate / rate;
    if (outFrames == 0)
        outFrames = 1;
    mono = malloc(outFrames * sizeof(int16_t));
    if (!mono)
        return false;
    for (i = 0; i < outFrames; i++) {
        // Average the source frames this output frame covers (a light anti-alias filter).
        uint64_t a = i * rate / outRate, b = (i + 1) * rate / outRate;
        int64_t sum = 0;
        unsigned n = 0;
        uint64_t f;
        int c;

        if (b <= a)
            b = a + 1;
        if (b > frames)
            b = frames;
        for (f = a; f < b; f++, n++)
            for (c = 0; c < ch; c++)
                sum += in[f * ch + c];
        mono[i] = n ? (int16_t)(sum / (int64_t)(n * ch)) : 0;
    }
    out->pcm = mono;
    out->frames = (uint32_t)outFrames;
    out->rate = outRate;
    out->origRate = rate;
    return true;
}

bool SndDecodeFile(const char *path, SndPcm *out)
{
    const char *ext = Ext(path);
    bool ok = false;

    memset(out, 0, sizeof(*out));
    if (strcasecmp(ext, "mp3") == 0) {
        drmp3_config cfg;
        drmp3_uint64 frames = 0;
        int16_t *pcm = drmp3_open_file_and_read_pcm_frames_s16(path, &cfg, &frames, NULL);
        if (pcm) {
            ok = ToMono(pcm, frames, (int)cfg.channels, cfg.sampleRate, out);
            drmp3_free(pcm, NULL);
        }
    } else if (strcasecmp(ext, "ogg") == 0) {
        int ch = 0, rate = 0;
        short *pcm = NULL;
        int frames = stb_vorbis_decode_filename(path, &ch, &rate, &pcm);
        if (frames > 0 && pcm) {
            ok = ToMono(pcm, (uint64_t)frames, ch, (unsigned)rate, out);
        }
        free(pcm);
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Streams (music)
// ---------------------------------------------------------------------------------------------

// Estimates an MP3's length in frames from its file size and the first frame's bit rate,
// without reading the whole file (that took seconds on the 3DS SD card). 0 if unknown.
// Also gives the bit rate and where the audio data starts, for seeking.
static uint64_t EstimateMp3Frames(const char *path, unsigned rate, unsigned *kbpsOut, long *startOut)
{
    static const unsigned br1[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
    static const unsigned br2[16] = {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160,0};
    unsigned char b[4096];
    size_t n, i, start = 0;
    long size;
    FILE *f = fopen(path, "rb");

    if (!f)
        return 0;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    n = fread(b, 1, sizeof(b), f);
    if (n >= 10 && memcmp(b, "ID3", 3) == 0) {   // skip an ID3v2 tag
        start = 10 + ((b[6] & 0x7f) << 21 | (b[7] & 0x7f) << 14 | (b[8] & 0x7f) << 7 | (b[9] & 0x7f));
        fseek(f, (long)start, SEEK_SET);
        n = fread(b, 1, sizeof(b), f);
    }
    fclose(f);
    for (i = 0; i + 4 <= n; i++) {
        if (b[i] == 0xFF && (b[i + 1] & 0xE0) == 0xE0) {
            unsigned version = (b[i + 1] >> 3) & 3;     // 3 = MPEG1
            unsigned layer = (b[i + 1] >> 1) & 3;       // 1 = layer III
            unsigned kbps = (version == 3 ? br1 : br2)[b[i + 2] >> 4];
            if (layer != 1 || kbps == 0 || version == 1)
                continue;
            *kbpsOut = kbps;
            *startOut = (long)start + (long)i;
            return (uint64_t)(size - (long)start - (long)i) * 8 / (kbps * 1000.0) * rate;
        }
    }
    return 0;
}

struct SndStream {
    bool isMp3;
    drmp3 mp3;
    FILE *file;                     // MP3: read through these callbacks, from byte `base` on
    long base, dataStart, size;
    unsigned kbps;
    stb_vorbis *vorbis;
    unsigned channels, rate;
    uint64_t pos, length;           // in frames; length 0 = unknown
};

// The MP3 decoder reads the file through these, as if it began at `base`: seeking far into a
// song starts a new decoder there (it finds the next frame by itself) instead of decoding
// everything before it (the game resumes the level music where it was: 5 s after the shop).
static size_t Mp3Read(void *user, void *buf, size_t n)
{
    return fread(buf, 1, n, ((SndStream *)user)->file);
}

static drmp3_bool32 Mp3Seek(void *user, int offset, drmp3_seek_origin origin)
{
    SndStream *s = user;
    if (origin == DRMP3_SEEK_SET)
        return fseek(s->file, s->base + offset, SEEK_SET) == 0;
    if (origin == DRMP3_SEEK_CUR)
        return fseek(s->file, offset, SEEK_CUR) == 0;
    return fseek(s->file, offset, SEEK_END) == 0;
}

static drmp3_bool32 Mp3Tell(void *user, drmp3_int64 *cursor)
{
    SndStream *s = user;
    long at = ftell(s->file);
    if (at < 0)
        return DRMP3_FALSE;
    *cursor = at - s->base;
    return DRMP3_TRUE;
}

// (Re)starts the MP3 decoder at byte `base` of the file.
static bool Mp3Start(SndStream *s, long base)
{
    if (s->isMp3)
        drmp3_uninit(&s->mp3);
    s->isMp3 = false;
    s->base = base;
    if (fseek(s->file, base, SEEK_SET) != 0)
        return false;
    if (!drmp3_init(&s->mp3, Mp3Read, Mp3Seek, Mp3Tell, NULL, s, NULL))
        return false;
    s->isMp3 = true;
    return true;
}

SndStream *SndStreamOpen(const char *path)
{
    SndStream *s = calloc(1, sizeof(SndStream));
    const char *ext = Ext(path);

    if (!s)
        return NULL;
    if (strcasecmp(ext, "mp3") == 0 && (s->file = fopen(path, "rb")) != NULL &&
        setvbuf(s->file, NULL, _IOFBF, 32 * 1024) == 0 && fseek(s->file, 0, SEEK_END) == 0 &&
        (s->size = ftell(s->file)) > 0 && Mp3Start(s, 0)) {
        s->channels = s->mp3.channels;
        s->rate = s->mp3.sampleRate;
        s->length = EstimateMp3Frames(path, s->rate, &s->kbps, &s->dataStart);
    } else if (strcasecmp(ext, "ogg") == 0 && (s->vorbis = stb_vorbis_open_filename(path, NULL, NULL))) {
        stb_vorbis_info info = stb_vorbis_get_info(s->vorbis);
        s->channels = info.channels;
        s->rate = info.sample_rate;
        s->length = stb_vorbis_stream_length_in_samples(s->vorbis);
    } else {
        if (s->file)
            fclose(s->file);
        free(s);
        return NULL;
    }
    if (s->channels < 1 || s->channels > 2) {
        SndStreamClose(s);
        return NULL;
    }
    return s;
}

void SndStreamClose(SndStream *s)
{
    if (!s)
        return;
    if (s->isMp3)
        drmp3_uninit(&s->mp3);
    if (s->file)
        fclose(s->file);
    if (s->vorbis)
        stb_vorbis_close(s->vorbis);
    free(s);
}

unsigned SndStreamRate(const SndStream *s)     { return s->rate; }
unsigned SndStreamChannels(const SndStream *s) { return s->channels; }
uint64_t SndStreamLength(const SndStream *s)   { return s->length; }
uint64_t SndStreamPos(const SndStream *s)      { return s->pos; }

void SndStreamSeek(SndStream *s, uint64_t frame)
{
    if (s->file) {                      // MP3
        if (frame == 0 || s->kbps == 0 || s->rate == 0) {
            if (s->base != 0 || !s->isMp3)
                Mp3Start(s, 0);
            if (s->isMp3)
                drmp3_seek_to_pcm_frame(&s->mp3, frame);    // from the start: quick for 0
        } else {
            // Constant bit rate (as these files are): the byte where that moment is.
            long at = s->dataStart + (long)((double)frame / s->rate * s->kbps * 1000.0 / 8.0);
            if (at >= s->size)
                at = s->dataStart;
            if (!Mp3Start(s, at))
                Mp3Start(s, 0);
        }
    } else {
        stb_vorbis_seek(s->vorbis, (unsigned)frame);
    }
    s->pos = frame;
}

// Fills `out` with `frames` stereo frames, looping at the end of the file.
void SndStreamRead(SndStream *s, int16_t *out, unsigned frames)
{
    int16_t tmp[2048];
    unsigned done = 0;
    bool looped = false;

    while (done < frames) {
        unsigned want = frames - done, got;
        if (want > 1024)
            want = 1024;
        if (s->file)
            got = s->isMp3 ? (unsigned)drmp3_read_pcm_frames_s16(&s->mp3, want, tmp) : 0;
        else
            got = (unsigned)stb_vorbis_get_samples_short_interleaved(s->vorbis, (int)s->channels,
                                                                     tmp, (int)(want * s->channels));
        if (got == 0) {
            if (looped)                 // nothing decodes even from the start: give silence
                break;
            SndStreamSeek(s, 0);
            looped = true;
            continue;
        }
        looped = false;
        if (s->channels == 2) {
            memcpy(out + done * 2, tmp, got * 2 * sizeof(int16_t));
        } else {
            unsigned i;
            for (i = 0; i < got; i++)
                out[(done + i) * 2] = out[(done + i) * 2 + 1] = tmp[i];
        }
        done += got;
        s->pos += got;
    }
    if (done < frames)
        memset(out + done * 2, 0, (frames - done) * 2 * sizeof(int16_t));
}
