// n3ds_audio.c: the audio half of sdlhelp.h on the 3DS sound chip (ndsp), shaped like BASS:
// - A sample is decoded once (MP3/OGG -> 16-bit mono, at most 22 kHz) and kept in the cache
//   file on the SD card (filecache.c). Each voice playing it is a hardware channel; the chip does pitch, volume and pan.
// - A sample has a fixed number of voices; when all are busy, SampleGetVoice takes over the
//   quietest one (BASS_SAMPLE_OVER_VOL), and the old voice's handle goes stale.
// - Music is streamed: MP3/OGG decoded, or a tracker module (.mus) mixed by libxmp, a piece at
//   a time into a ring of buffers, refilled by the music thread. A missing .mus plays its .mp3.
// - Slides (fades, pitch bends) are stepped every frame by AudioTick.
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "sdlhelp.h"
#include "snd_decode.h"
#include "filecache.h"
#include "io.h"

void PortLog(const char *fmt, ...);
const char *PortDataPath(const char *path);
void PortProgress(const char *title, int done, int total);
void PortBusy(const char *what);
void PortTrace(const char *fmt, ...);

// DSP hooks run newest first: one added before ndspInit runs after ndsp's own (sleep done),
// one added after runs before it (sleep starting).
static dspHookCookie s_dspAfterCookie, s_dspBeforeCookie;
static volatile bool s_dspAsleep;      // put to sleep for HOME and not woken (yet)
static void DspAfterHook(DSP_HookType t)
{
    s_dspAsleep = t == DSPHOOK_ONSLEEP;
    PortTrace("dsp hook %d: ndsp done", (int)t);
}
static void DspBeforeHook(DSP_HookType t) { PortTrace("dsp hook %d: starting", (int)t); }

#define MAX_SAMPLES    512
#define MAX_STREAMS    2
#define FIRST_VOICE    MAX_STREAMS      // channels 0-1 music, the rest voices
#define NUM_CHANNELS   24
#define STREAM_BUFS    4
#define STREAM_FRAMES  4096             // per buffer: about 0.1 s at 44.1 kHz

enum { H_SAMPLE = 1, H_VOICE = 2, H_STREAM = 3 };

typedef struct {
    bool used;
    bool isVoice;                       // an announcer line (samples/voices/): kept when stealing
    int16_t *pcm;                       // linear memory
    u32 frames, rate, origRate;
    int maxVoices;
    bool loop;
    u16 gen;
} Sample;

typedef struct {
    bool active;
    float from, to;
    u64 start, ms;
} Slide;

typedef struct {
    int sample;                         // -1: none
    u16 gen;
    float vol, pan, freq;
    Slide slide[4];                     // by AudioAttrib
    ndspWaveBuf wb;
    bool reserved;                      // handed out, not yet started
} Voice;

typedef struct {
    bool used;
    u16 gen;
    SndStream *file;
    int16_t *buf;                       // STREAM_BUFS * STREAM_FRAMES stereo frames, linear
    ndspWaveBuf wb[STREAM_BUFS];
    bool playing;
    float vol, pan, freq;
    Slide slide[4];
} Stream;

static bool    s_ok;
static bool    s_paused;
static Sample  s_samples[MAX_SAMPLES];
static Voice   s_voices[NUM_CHANNELS];      // index = hardware channel
static Stream  s_streams[MAX_STREAMS];      // index = hardware channel
static u16     s_gen = 1;

// Music buffers are refilled by a thread of higher priority than the game, so music keeps
// playing while the game is busy (loading, a slow frame). The lock guards s_streams.
static LightLock s_streamLock;
static Thread    s_streamThread;
static volatile bool s_threadRun;
static volatile bool s_threadPaused;    // system suspend (HOME, sleep): hands off the DSP
static bool     s_hookHoldsLock;
static aptHookCookie s_aptCookie;

// Handle: type in bits 28-31, generation in 12-27, index in 0-11.
static AudioHandle MakeHandle(unsigned type, unsigned gen, unsigned index)
{
    return ((AudioHandle)type << 28) | ((AudioHandle)(gen & 0xFFFF) << 12) | (index & 0xFFF);
}

static unsigned HType(AudioHandle h)  { return (unsigned)(h >> 28) & 0xF; }
static unsigned HGen(AudioHandle h)   { return (unsigned)(h >> 12) & 0xFFFF; }
static unsigned HIndex(AudioHandle h) { return (unsigned)h & 0xFFF; }

static u16 NextGen(void)
{
    if (++s_gen == 0)
        s_gen = 1;
    return s_gen;
}

static Sample *SampleOf(AudioHandle h)
{
    unsigned i = HIndex(h);
    if (HType(h) != H_SAMPLE || i >= MAX_SAMPLES || !s_samples[i].used || s_samples[i].gen != HGen(h))
        return NULL;
    return &s_samples[i];
}

static Voice *VoiceOf(AudioHandle h)
{
    unsigned i = HIndex(h);
    if (HType(h) != H_VOICE || i < FIRST_VOICE || i >= NUM_CHANNELS || s_voices[i].gen != HGen(h) ||
        s_voices[i].sample < 0)
        return NULL;
    return &s_voices[i];
}

static Stream *StreamOf(AudioHandle h)
{
    unsigned i = HIndex(h);
    if (HType(h) != H_STREAM || i >= MAX_STREAMS || !s_streams[i].used || s_streams[i].gen != HGen(h))
        return NULL;
    return &s_streams[i];
}

static void StreamThreadMain(void *arg);
static void RefillStreams(void);

#define LOCK()   LightLock_Lock(&s_streamLock)
#define UNLOCK() LightLock_Unlock(&s_streamLock)

// BASS-style pan: the far side is turned down, the near side stays at the volume.
static void ApplyMix(int ch, float vol, float pan)
{
    float mix[12] = {0};
    if (vol < 0) vol = 0;
    if (vol > 1) vol = 1;
    mix[0] = vol * (pan > 0 ? 1.0f - pan : 1.0f);
    mix[1] = vol * (pan < 0 ? 1.0f + pan : 1.0f);
    ndspChnSetMix(ch, mix);
}

// ---------------------------------------------------------------------------------------------
// Device
// ---------------------------------------------------------------------------------------------

// HOME, sleep and closing put the sound chip to sleep, and the system waits for it to
// acknowledge; the music thread must not touch it meanwhile. Hooks run on the main thread,
// before the sound chip is put to sleep and after it wakes.
static void AudioAptHook(APT_HookType type, void *param)
{
    (void)param;
    switch (type) {
    case APTHOOK_ONSUSPEND:
    case APTHOOK_ONSLEEP:
    case APTHOOK_ONEXIT:
        PortTrace("apt hook %d: first hook (audio), pausing music thread", (int)type);
        s_threadPaused = true;
        if (!s_hookHoldsLock) {
            LOCK();                     // waits for a refill in progress to finish
            s_hookHoldsLock = true;
        }
        PortTrace("apt hook %d: music thread paused", (int)type);
        break;
    case APTHOOK_ONRESTORE:
    case APTHOOK_ONWAKEUP:
        if (s_hookHoldsLock) {
            s_hookHoldsLock = false;
            UNLOCK();
        }
        s_threadPaused = false;
        break;
    default:
        break;
    }
}

bool AudioInit(void)
{
    int i;

    if (s_ok)
        return true;
    dspHook(&s_dspAfterCookie, DspAfterHook);
    if (R_FAILED(ndspInit())) {
        PortLog("Sound: no DSP firmware. In Rosalina (L+Down+Select):\n"
                "Miscellaneous options > Dump DSP firmware, then restart.\n");
        return false;
    }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    for (i = 0; i < NUM_CHANNELS; i++) {
        ndspChnReset(i);
        s_voices[i].sample = -1;
    }
    LightLock_Init(&s_streamLock);
    dspHook(&s_dspBeforeCookie, DspBeforeHook);
    aptHook(&s_aptCookie, AudioAptHook, NULL);
    s_ok = true;
    {
        s32 prio = 0x30;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        s_threadRun = true;
        s_streamThread = threadCreate(StreamThreadMain, NULL, 128 * 1024, prio - 1, -2, false);
        if (!s_streamThread)
            PortLog("Sound: no music thread; music refills once a frame\n");
    }
    return true;
}

// The system closes the game while it is suspended (HOME > Close): no "restore" will come, so
// the lock the suspend hook holds is let go here. Otherwise the game's own clean-up, which
// stops the music, waits for it forever ("Closing software..." stayed up).
void AudioOnSystemExit(void)
{
    if (s_hookHoldsLock) {
        s_hookHoldsLock = false;
        UNLOCK();
    }
    PortTrace("audio: released for exit");
}

void AudioShutdown(void)
{
    int i;

    if (!s_ok)
        return;
    aptUnhook(&s_aptCookie);
    if (s_hookHoldsLock) {
        s_hookHoldsLock = false;
        UNLOCK();
    }
    if (s_streamThread) {
        s_threadRun = false;
        threadJoin(s_streamThread, U64_MAX);
        threadFree(s_streamThread);
        s_streamThread = NULL;
    }
    for (i = 0; i < NUM_CHANNELS; i++)
        ndspChnWaveBufClear(i);
    for (i = 0; i < MAX_STREAMS; i++)
        StreamFree(MakeHandle(H_STREAM, s_streams[i].gen, i));
    for (i = 0; i < MAX_SAMPLES; i++)
        if (s_samples[i].used)
            SampleFree(MakeHandle(H_SAMPLE, s_samples[i].gen, i));
    // Closed from the HOME Menu, the sound chip is still asleep; ndspExit waits for it.
    if (s_dspAsleep)
        PortTrace("audio: chip asleep, ndspExit skipped");
    else
        ndspExit();
    s_ok = false;
}

int  AudioError(void) { return 0; }

void AudioTick(void);
void AudioUpdate(void) {}           // AudioTick runs every frame from SysFlip

void AudioStart(void)
{
    int i;
    if (!s_ok)
        return;
    s_paused = false;
    for (i = 0; i < NUM_CHANNELS; i++)
        ndspChnSetPaused(i, false);
}

void AudioPause(void)
{
    int i;
    if (!s_ok)
        return;
    s_paused = true;
    for (i = 0; i < NUM_CHANNELS; i++)
        ndspChnSetPaused(i, true);
}

void AudioStop(void)
{
    int i;
    if (!s_ok)
        return;
    for (i = FIRST_VOICE; i < NUM_CHANNELS; i++) {
        ndspChnWaveBufClear(i);
        s_voices[i].reserved = false;
    }
    LOCK();
    for (i = 0; i < MAX_STREAMS; i++) {
        ndspChnWaveBufClear(i);
        s_streams[i].playing = false;
    }
    UNLOCK();
    AudioPause();
}

// ---------------------------------------------------------------------------------------------
// Samples
// ---------------------------------------------------------------------------------------------

// Converted sounds are kept in the cache file (filecache.c) under "snd:" + their path in the
// data folder. info: rate, original rate, frames.
static bool LoadPcm(const char *file, Sample *s)
{
    char key[FC_NAME_LEN];
    const char *rel;
    const FcEntry *e;
    SndPcm pcm;
    FILE *f;
    u64 t0, t1;

    file = PortDataPath(file);
    // The game asks for each sound as .wav first; those don't exist (found out without
    // touching the SD card: PortDataPath gives a name inside the .cia that fails at once).
    f = fopen(file, "rb");
    if (!f)
        return false;
    fclose(f);
    PortBusy(file);
    rel = strstr(file, "/data/");
    snprintf(key, sizeof(key), "snd:%s", rel ? rel + 6 : file);
    t0 = osGetTime();
    e = FcFind(key);
    t1 = osGetTime();
    g_loadStats[1].openMs += t1 - t0;
    if (e && e->info[2] > 0 && e->size == e->info[2] * sizeof(int16_t)) {
        s->pcm = linearAlloc(e->size);
        if (s->pcm && FcRead(e, s->pcm)) {
            s->rate = e->info[0];
            s->origRate = e->info[1];
            s->frames = e->info[2];
            g_loadStats[1].readMs += osGetTime() - t1;
            g_loadStats[1].count++;
            g_loadStats[1].bytes += e->size;
            return true;
        }
        if (s->pcm) {
            linearFree(s->pcm);
            s->pcm = NULL;
        }
    }

    // Not cached: decode.
    {
        static int converted;
        if (++converted % 4 == 1)
            PortProgress("Preparing sounds", converted, 0);
    }
    if (!SndDecodeFile(file, &pcm))
        return false;
    s->pcm = linearAlloc(pcm.frames * sizeof(int16_t));
    if (!s->pcm) {
        free(pcm.pcm);
        PortLog("Sound: out of memory (%s)\n", file);
        return false;
    }
    memcpy(s->pcm, pcm.pcm, pcm.frames * sizeof(int16_t));
    free(pcm.pcm);
    s->frames = pcm.frames;
    s->rate = pcm.rate;
    s->origRate = pcm.origRate;
    {
        u32 info[5] = { s->rate, s->origRate, s->frames, 0, 0 };
        FcAdd(key, info, s->pcm, s->frames * sizeof(int16_t));
    }
    return true;
}

// Converts every sound in the data folders' samples/ that isn't in the cache yet (first start,
// with a progress bar), so that no sound is converted in the middle of play.
int PortDataCount(void);
const char *PortDataReal(int i);

static bool SampleKey(const char *real, char *key, size_t size)
{
    const char *rel = strstr(real, "/data/"), *dot;

    if (!rel || strncasecmp(rel + 6, "samples/", 8) != 0)
        return false;
    dot = strrchr(rel, '.');
    if (!dot || (strcasecmp(dot, ".mp3") != 0 && strcasecmp(dot, ".ogg") != 0))
        return false;
    snprintf(key, size, "snd:%s", rel + 6);
    return true;
}

void AudioPrecacheAll(void)
{
    char key[FC_NAME_LEN];
    int i, n = PortDataCount(), todo = 0, done = 0;
    u64 t0 = osGetTime();

    for (i = 0; i < n; i++)
        if (SampleKey(PortDataReal(i), key, sizeof(key)) && !FcFind(key))
            todo++;
    if (todo == 0)
        return;
    PortLog("Converting %d sounds...\n", todo);
    for (i = 0; i < n; i++) {
        const char *real = PortDataReal(i);
        SndPcm pcm;

        if (!SampleKey(real, key, sizeof(key)) || FcFind(key))
            continue;
        if (SndDecodeFile(real, &pcm)) {
            u32 info[5] = { pcm.rate, pcm.origRate, pcm.frames, 0, 0 };
            FcAdd(key, info, pcm.pcm, pcm.frames * sizeof(int16_t));
            free(pcm.pcm);
        }
        done++;
        if (done % 2 == 0 || done == todo)
            PortProgress("Preparing sounds", done, todo);
    }
    FcFlush();
    PortLog("Sounds: %d converted in %.1f s\n", done, (osGetTime() - t0) / 1000.0);
}

static AudioHandle SampleLoadUntimed(const char *file, int maxVoices, int flags)
{
    int i;
    Sample *s = NULL;

    if (!s_ok)
        return 0;
    for (i = 0; i < MAX_SAMPLES; i++) {
        if (!s_samples[i].used) {
            s = &s_samples[i];
            break;
        }
    }
    if (!s)
        return 0;
    memset(s, 0, sizeof(*s));
    if (!LoadPcm(file, s))
        return 0;
    s->isVoice = strstr(file, "/voices/") != NULL;
    DSP_FlushDataCache(s->pcm, s->frames * sizeof(int16_t));
    s->used = true;
    s->maxVoices = maxVoices > 0 ? maxVoices : 1;
    s->loop = (flags & AUDIO_SAMPLE_LOOP) != 0;
    s->gen = NextGen();
    return MakeHandle(H_SAMPLE, s->gen, i);
}

void SampleFree(AudioHandle sample)
{
    Sample *s = SampleOf(sample);
    int idx, ch;

    if (!s)
        return;
    idx = (int)(s - s_samples);
    for (ch = FIRST_VOICE; ch < NUM_CHANNELS; ch++) {
        if (s_voices[ch].sample == idx) {
            ndspChnWaveBufClear(ch);
            s_voices[ch].sample = -1;
            s_voices[ch].gen = NextGen();
        }
    }
    // Let the chip finish with the memory before freeing it.
    svcSleepThread(1000000);
    linearFree(s->pcm);
    memset(s, 0, sizeof(*s));
}

// Busy: handed out, or its sound not finished. The sound chip reports a channel as playing
// only from its next update, up to 5 ms after the sound was started, so a sound started a
// moment ago is recognised by its buffer's status. Before this, the next sound started in that
// moment took the same "free" channel and cut the first one off: the "alright" after a perfect
// bonus round (played together with a hit sound), layered explosions, most sounds of busy frames.
static bool VoiceBusy(int ch)
{
    const Voice *v = &s_voices[ch];
    return v->reserved || v->wb.status == NDSP_WBUF_QUEUED || v->wb.status == NDSP_WBUF_PLAYING ||
           ndspChnIsPlaying(ch);
}

static void ResetVoice(int ch, int sample)
{
    Voice *v = &s_voices[ch];
    ndspChnWaveBufClear(ch);
    memset(v->slide, 0, sizeof(v->slide));
    v->sample = sample;
    v->gen = NextGen();
    v->vol = 1.0f;
    v->pan = 0.0f;
    v->freq = (float)s_samples[sample].origRate;
    v->reserved = true;
}

// How loud a voice is about to be: a sound that has just started fades in from 0 (SoundPlay),
// so its current volume alone would make it the first to be taken over.
static float HeardVol(int ch)
{
    const Slide *sl = &s_voices[ch].slide[AUDIO_VOL];
    return sl->active && sl->to > s_voices[ch].vol ? sl->to : s_voices[ch].vol;
}

AudioHandle SampleGetVoice(AudioHandle sample)
{
    Sample *s = SampleOf(sample);
    int idx, ch, users = 0, quietest = -1, freeCh = -1, anyQuiet = -1, anyVoice = -1;

    if (!s)
        return 0;
    idx = (int)(s - s_samples);
    for (ch = FIRST_VOICE; ch < NUM_CHANNELS; ch++) {
        bool busy = VoiceBusy(ch);
        if (busy && s_voices[ch].sample == idx) {
            users++;
            if (quietest < 0 || HeardVol(ch) < HeardVol(quietest))
                quietest = ch;
        }
        if (!busy && freeCh < 0)
            freeCh = ch;
        if (busy) {
            // When every hardware channel is busy (the PC had as many as it needed), take over
            // the quietest effect; an announcer line only if nothing else is playing.
            bool voice = s_voices[ch].sample >= 0 && s_samples[s_voices[ch].sample].isVoice;
            int *best = voice ? &anyVoice : &anyQuiet;
            if (*best < 0 || HeardVol(ch) < HeardVol(*best))
                *best = ch;
        }
    }
    if (users >= s->maxVoices && quietest >= 0)
        ch = quietest;                  // take over this sample's quietest voice
    else if (freeCh >= 0)
        ch = freeCh;
    else if (anyQuiet >= 0)
        ch = anyQuiet;                  // all hardware channels busy: the quietest effect
    else
        ch = anyVoice;
    if (ch < 0)
        return 0;
    ResetVoice(ch, idx);
    return MakeHandle(H_VOICE, s_voices[ch].gen, ch);
}

static void StartVoice(int ch)
{
    Voice *v = &s_voices[ch];
    Sample *s = &s_samples[v->sample];

    ndspChnWaveBufClear(ch);
    ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(ch, NDSP_FORMAT_MONO_PCM16);
    ndspChnSetRate(ch, v->freq * s->rate / s->origRate);
    ApplyMix(ch, v->vol, v->pan);
    memset(&v->wb, 0, sizeof(v->wb));
    v->wb.data_pcm16 = s->pcm;
    v->wb.nsamples = s->frames;
    v->wb.looping = s->loop;
    ndspChnWaveBufAdd(ch, &v->wb);
    ndspChnSetPaused(ch, s_paused);
    v->reserved = false;
}

// ---------------------------------------------------------------------------------------------
// Streams
// ---------------------------------------------------------------------------------------------

static void FillStreamBuf(Stream *st, int i)
{
    int16_t *data = st->buf + i * STREAM_FRAMES * 2;
    SndStreamRead(st->file, data, STREAM_FRAMES);
    DSP_FlushDataCache(data, STREAM_FRAMES * 2 * sizeof(int16_t));
    memset(&st->wb[i], 0, sizeof(st->wb[i]));
    st->wb[i].data_pcm16 = data;
    st->wb[i].nsamples = STREAM_FRAMES;
}

static AudioHandle StreamLoadUntimed(const char *file)
{
    int i;
    Stream *st = NULL;
    SndStream *f;
    int16_t *buf;
    AudioHandle h = 0;

    if (!s_ok)
        return 0;
    PortBusy(file);
    f = SndStreamOpen(PortDataPath(file));
    if (!f)
        return 0;
    buf = linearAlloc(STREAM_BUFS * STREAM_FRAMES * 2 * sizeof(int16_t));
    if (!buf) {
        SndStreamClose(f);
        return 0;
    }
    LOCK();
    for (i = 0; i < MAX_STREAMS; i++) {
        if (!s_streams[i].used) {
            st = &s_streams[i];
            break;
        }
    }
    if (st) {
        memset(st, 0, sizeof(*st));
        st->buf = buf;
        st->file = f;
        st->used = true;
        st->gen = NextGen();
        st->vol = 1.0f;
        st->freq = (float)SndStreamRate(f);
        h = MakeHandle(H_STREAM, st->gen, i);
    }
    UNLOCK();
    if (!h) {
        SndStreamClose(f);
        linearFree(buf);
    }
    return h;
}

void StreamFree(AudioHandle stream)
{
    Stream *st;
    int ch;

    LOCK();
    st = StreamOf(stream);
    if (st) {
        ch = (int)(st - s_streams);
        st->playing = false;
        ndspChnWaveBufClear(ch);
        svcSleepThread(1000000);
        SndStreamClose(st->file);
        linearFree(st->buf);
        memset(st, 0, sizeof(*st));
    }
    UNLOCK();
}

// Tracker modules (the game's .mus files) are played by libxmp. When a module isn't there,
// the .mp3 of the same name plays instead, so the music never goes silent.
AudioHandle MusicLoad(const char *file)
{
    static int logged;              // say once which kind of music plays (L+R log)
    char path[512];
    const char *dot = strrchr(file, '.');
    size_t n = dot ? (size_t)(dot - file) : strlen(file);
    AudioHandle h = StreamLoad(file);

    if (h || (dot && strcasecmp(dot, ".mp3") == 0) || n + 5 > sizeof(path)) {
        if (h && !(logged & 1) && dot && strcasecmp(dot, ".mus") == 0) {
            PortLog("Music: tracker modules (.mus)\n");
            logged |= 1;
        }
        return h;
    }
    memcpy(path, file, n);
    strcpy(path + n, ".mp3");
    h = StreamLoad(path);
    if (h && !(logged & 2) && dot && strcasecmp(dot, ".mus") == 0) {
        PortLog("Music: no %s, playing the .mp3\n", strrchr(file, '/') ? strrchr(file, '/') + 1 : file);
        logged |= 2;
    }
    return h;
}

void MusicFree(AudioHandle music) { StreamFree(music); }

static void StartStream(int ch, bool restart)
{
    Stream *st = &s_streams[ch];
    int i;

    ndspChnWaveBufClear(ch);
    if (restart)
        SndStreamSeek(st->file, 0);
    ndspChnSetInterp(ch, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(ch, NDSP_FORMAT_STEREO_PCM16);
    ndspChnSetRate(ch, st->freq);
    ApplyMix(ch, st->vol, st->pan);
    for (i = 0; i < STREAM_BUFS; i++) {
        FillStreamBuf(st, i);
        ndspChnWaveBufAdd(ch, &st->wb[i]);
    }
    ndspChnSetPaused(ch, s_paused);
    st->playing = true;
}

// ---------------------------------------------------------------------------------------------
// Channels
// ---------------------------------------------------------------------------------------------

static bool ChanPlayUntimed(AudioHandle ch, bool restart)
{
    Voice *v;
    Stream *st;

    if (!s_ok)
        return false;
    if ((v = VoiceOf(ch)) != NULL) {
        StartVoice((int)HIndex(ch));
        return true;
    }
    LOCK();
    if ((st = StreamOf(ch)) != NULL) {
        StartStream((int)HIndex(ch), restart);
        UNLOCK();
        return true;
    }
    UNLOCK();
    return false;
}

void ChanStop(AudioHandle ch)
{
    Voice *v;
    Stream *st;

    if ((v = VoiceOf(ch)) != NULL) {
        ndspChnWaveBufClear((int)HIndex(ch));
        v->reserved = false;
    } else {
        LOCK();
        if ((st = StreamOf(ch)) != NULL) {
            ndspChnWaveBufClear((int)HIndex(ch));
            st->playing = false;
        }
        UNLOCK();
    }
}

// Sets an attribute and applies it to the hardware channel.
static void SetAttrib(AudioHandle h, enum AudioAttrib attrib, float value, bool stopSlide)
{
    Voice *v = VoiceOf(h);
    Stream *st = v ? NULL : StreamOf(h);
    int ch = (int)HIndex(h);
    float *vol, *pan, *freq;
    Slide *slide;

    if (!v && !st)
        return;
    vol = v ? &v->vol : &st->vol;
    pan = v ? &v->pan : &st->pan;
    freq = v ? &v->freq : &st->freq;
    slide = v ? v->slide : st->slide;
    if (stopSlide && attrib >= 1 && attrib <= 3)
        slide[attrib].active = false;
    switch (attrib) {
    case AUDIO_FREQ:
        if (value <= 0)
            return;
        *freq = value;
        if (v)
            ndspChnSetRate(ch, value * s_samples[v->sample].rate / s_samples[v->sample].origRate);
        else
            ndspChnSetRate(ch, value);
        break;
    case AUDIO_VOL:
        *vol = value < 0 ? 0 : value > 1 ? 1 : value;
        ApplyMix(ch, *vol, *pan);
        break;
    case AUDIO_PAN:
        if (value < -1 || value > 1)
            return;                     // as BASS: out of range is ignored
        *pan = value;
        ApplyMix(ch, *vol, *pan);
        break;
    }
}

void ChanSet(AudioHandle ch, enum AudioAttrib attrib, float value)
{
    SetAttrib(ch, attrib, value, true);
}

void ChanSlide(AudioHandle ch, enum AudioAttrib attrib, float value, int ms)
{
    Voice *v = VoiceOf(ch);
    Stream *st = v ? NULL : StreamOf(ch);
    Slide *s;
    float from;

    if ((!v && !st) || attrib < 1 || attrib > 3)
        return;
    if (ms <= 0) {
        ChanSet(ch, attrib, value);
        return;
    }
    from = attrib == AUDIO_VOL ? (v ? v->vol : st->vol)
         : attrib == AUDIO_PAN ? (v ? v->pan : st->pan)
         : (v ? v->freq : st->freq);
    s = v ? &v->slide[attrib] : &st->slide[attrib];
    s->active = true;
    s->from = from;
    s->to = value;
    s->start = osGetTime();
    s->ms = (u64)ms;
}

static void StepSlides(AudioHandle h, Slide *slides, u64 now)
{
    int a;
    for (a = 1; a <= 3; a++) {
        Slide *s = &slides[a];
        float t;
        if (!s->active)
            continue;
        t = s->ms ? (float)(now - s->start) / s->ms : 1.0f;
        if (t >= 1.0f) {
            s->active = false;
            SetAttrib(h, (enum AudioAttrib)a, s->to, false);
        } else {
            SetAttrib(h, (enum AudioAttrib)a, s->from + (s->to - s->from) * t, false);
        }
    }
}

// Decodes music into the buffers the chip has finished playing.
static void RefillStreams(void)
{
    int ch, i;

    LOCK();
    for (ch = 0; ch < MAX_STREAMS; ch++) {
        Stream *st = &s_streams[ch];
        if (!st->used || !st->playing)
            continue;
        for (i = 0; i < STREAM_BUFS; i++) {
            if (st->wb[i].status == NDSP_WBUF_DONE) {
                FillStreamBuf(st, i);
                ndspChnWaveBufAdd(ch, &st->wb[i]);
            }
        }
    }
    UNLOCK();
}

static void StreamThreadMain(void *arg)
{
    (void)arg;
    while (s_threadRun) {
        if (!s_threadPaused)
            RefillStreams();
        svcSleepThread(10 * 1000000LL);     // 10 ms; a buffer lasts about 90 ms
    }
}

// Every frame (SysFlip): slides, and refilling the music buffers the chip has finished.
void AudioTick(void)
{
    u64 now;
    int ch;

    if (!s_ok)
        return;
    now = osGetTime();
    for (ch = FIRST_VOICE; ch < NUM_CHANNELS; ch++) {
        Voice *v = &s_voices[ch];
        if (v->sample >= 0 && (v->slide[1].active || v->slide[2].active || v->slide[3].active))
            StepSlides(MakeHandle(H_VOICE, v->gen, ch), v->slide, now);
    }
    for (ch = 0; ch < MAX_STREAMS; ch++) {
        Stream *st = &s_streams[ch];
        if (!st->used)
            continue;
        StepSlides(MakeHandle(H_STREAM, st->gen, ch), st->slide, now);
    }
    if (!s_streamThread)
        RefillStreams();
    // A voice handed out but never started is free again next frame.
    for (ch = FIRST_VOICE; ch < NUM_CHANNELS; ch++)
        s_voices[ch].reserved = false;
}

double ChanLength(AudioHandle ch)
{
    Sample *s;
    Voice *v;
    Stream *st;

    if ((s = SampleOf(ch)) != NULL)
        return (double)s->frames / s->rate;
    if ((v = VoiceOf(ch)) != NULL)
        return (double)s_samples[v->sample].frames / s_samples[v->sample].rate;
    {
        double len = 0;
        LOCK();
        if ((st = StreamOf(ch)) != NULL && SndStreamRate(st->file))
            len = (double)SndStreamLength(st->file) / SndStreamRate(st->file);
        UNLOCK();
        return len;
    }
}

// Music positions are in frames (the game only hands them back to ChanSetPos).
unsigned long ChanGetPos(AudioHandle ch)
{
    Stream *st;
    unsigned long pos = 0;
    LOCK();
    st = StreamOf(ch);
    if (st)
        pos = (unsigned long)SndStreamPos(st->file);
    UNLOCK();
    return pos;
}

void ChanSetPos(AudioHandle ch, unsigned long pos)
{
    Stream *st;
    LOCK();
    st = StreamOf(ch);
    if (st) {
        SndStreamSeek(st->file, pos);
        if (st->playing)
            StartStream((int)HIndex(ch), false);
    }
    UNLOCK();
}

// Timed, for the "Pause" lines in the log.
AudioHandle StreamLoad(const char *file)
{
    u64 t = osGetTime();
    AudioHandle r = StreamLoadUntimed(file);
    PortProf(PROF_MUSIC, osGetTime() - t);
    return r;
}

// Timed, for the "Pause" lines in the log.
AudioHandle SampleLoad(const char *file, int maxVoices, int flags)
{
    u64 t = osGetTime();
    AudioHandle r = SampleLoadUntimed(file, maxVoices, flags);
    PortProf(PROF_SOUNDS, osGetTime() - t);
    return r;
}

// Timed, for the "Pause" lines in the log.
bool ChanPlay(AudioHandle ch, bool restart)
{
    u64 t = osGetTime();
    bool r = ChanPlayUntimed(ch, restart);
    PortProf(PROF_MUSIC, osGetTime() - t);
    return r;
}
