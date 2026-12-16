// snd_decode.c: decodes a sound file (MP3/OGG) to 16-bit mono, at most MAX_RATE Hz, for the
// 3DS sound chip, and plays music (MP3, OGG or a tracker module through libxmp) a piece at a
// time. Kept free of 3DS headers so it can be tested on a PC.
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

#define LIBXMP_STATIC
#include "libxmp/include/xmp.h"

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

#define MOD_RATE     32000          // tracker modules are mixed at this rate
#define MOD_MAX_SIZE (16u << 20)    // larger files are not taken for modules
#define MOD_KEEP     4              // closed modules kept loaded, up to MOD_KEEP_BYTES of files
#define MOD_KEEP_BYTES (6u << 20)

struct SndStream {
    xmp_context xmp;                // a tracker module (the game's .mus files), or NULL
    char modPath[256];              // the module's file, for keeping it loaded once closed
    long modSize;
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

// Reads a whole file into memory (one read: quick on the SD card). NULL if it can't.
static void *ReadWhole(const char *path, long *sizeOut)
{
    FILE *f = fopen(path, "rb");
    void *data = NULL;
    long size;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > 0 && (unsigned long)size <= MOD_MAX_SIZE &&
        fseek(f, 0, SEEK_SET) == 0 && (data = malloc((size_t)size)) != NULL) {
        if (fread(data, 1, (size_t)size, f) != (size_t)size) {
            free(data);
            data = NULL;
        }
        *sizeOut = size;
    }
    fclose(f);
    return data;
}

// Closed modules stay loaded (newest first) while they fit, so the game's restarts of a song
// at its end, and the level music coming back after the shop, don't read and parse the file
// again (a pause of a frame or more on the 3DS). Only the main thread opens and closes music.
static struct { xmp_context xmp; char path[256]; long size; } s_kept[MOD_KEEP];

static void ModFree(xmp_context xmp)
{
    xmp_release_module(xmp);
    xmp_free_context(xmp);
}

static void ModKeep(xmp_context xmp, const char *path, long size)
{
    long total = size;
    int i;

    if (!path[0] || (unsigned long)size > MOD_KEEP_BYTES) {
        ModFree(xmp);
        return;
    }
    // This one goes first; the older ones follow while they fit, the rest are let go.
    if (s_kept[MOD_KEEP - 1].xmp)
        ModFree(s_kept[MOD_KEEP - 1].xmp);
    memmove(&s_kept[1], &s_kept[0], sizeof(s_kept[0]) * (MOD_KEEP - 1));
    s_kept[0].xmp = xmp;
    s_kept[0].size = size;
    snprintf(s_kept[0].path, sizeof(s_kept[0].path), "%s", path);
    for (i = 1; i < MOD_KEEP; i++) {
        if (!s_kept[i].xmp)
            continue;
        if ((unsigned long)(total + s_kept[i].size) <= MOD_KEEP_BYTES) {
            total += s_kept[i].size;
        } else {
            ModFree(s_kept[i].xmp);
            s_kept[i].xmp = NULL;
        }
    }
}

static xmp_context ModTake(const char *path, long *sizeOut)
{
    int i;

    for (i = 0; i < MOD_KEEP; i++) {
        if (s_kept[i].xmp && strcmp(s_kept[i].path, path) == 0) {
            xmp_context xmp = s_kept[i].xmp;
            *sizeOut = s_kept[i].size;
            memmove(&s_kept[i], &s_kept[i + 1], sizeof(s_kept[0]) * (MOD_KEEP - 1 - i));
            memset(&s_kept[MOD_KEEP - 1], 0, sizeof(s_kept[0]));
            return xmp;
        }
    }
    return NULL;
}

// Opens a tracker module (MOD, XM, S3M, IT and the other formats libxmp knows), whatever the
// file is called: the game's are .mus. It is mixed to stereo at MOD_RATE and plays forever.
static bool ModOpen(SndStream *s, const char *path)
{
    struct xmp_frame_info fi;
    long size = 0;

    if (strlen(path) < sizeof(s->modPath))
        s->xmp = ModTake(path, &size);
    if (!s->xmp) {
        void *data = ReadWhole(path, &size);
        int ok;

        if (!data)
            return false;
        s->xmp = xmp_create_context();
        ok = s->xmp && xmp_load_module_from_memory(s->xmp, data, size) == 0;
        free(data);                 // libxmp keeps its own copy of what it needs
        if (!ok) {
            if (s->xmp)
                xmp_free_context(s->xmp);
            s->xmp = NULL;
            return false;
        }
    }
    if (xmp_start_player(s->xmp, MOD_RATE, 0) != 0) {
        ModFree(s->xmp);
        s->xmp = NULL;
        return false;
    }
    if (strlen(path) < sizeof(s->modPath))
        strcpy(s->modPath, path);
    s->modSize = size;
    xmp_get_frame_info(s->xmp, &fi);
    s->channels = 2;
    s->rate = MOD_RATE;
    s->length = fi.total_time > 0 ? (uint64_t)fi.total_time * MOD_RATE / 1000 : 0;
    return true;
}

SndStream *SndStreamOpen(const char *path)
{
    SndStream *s = calloc(1, sizeof(SndStream));
    const char *ext = Ext(path);

    if (!s)
        return NULL;
    if (strcasecmp(ext, "mp3") != 0 && strcasecmp(ext, "ogg") != 0) {
        if (ModOpen(s, path))
            return s;
        free(s);
        return NULL;
    }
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
    if (s->xmp) {
        xmp_end_player(s->xmp);
        ModKeep(s->xmp, s->modPath, s->modSize);
    }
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
    if (s->xmp) {                       // module: to the pattern playing at that moment
        if (s->length)
            frame %= s->length;
        xmp_seek_time(s->xmp, (int)(frame * 1000 / MOD_RATE));
    } else if (s->file) {               // MP3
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

    if (s->xmp) {                       // module: libxmp loops it by itself
        if (xmp_play_buffer(s->xmp, out, (int)(frames * 2 * sizeof(int16_t)), 0) != 0)
            memset(out, 0, frames * 2 * sizeof(int16_t));
        s->pos += frames;
        if (s->length && s->pos >= s->length)
            s->pos %= s->length;
        return;
    }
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
