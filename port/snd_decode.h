#pragma once
#include <stdbool.h>
#include <stdint.h>

#define SND_MAX_RATE 22050

// A decoded sound: 16-bit mono, malloc'd.
typedef struct {
    int16_t *pcm;
    uint32_t frames;
    unsigned rate;          // of pcm
    unsigned origRate;      // of the file: the game's "normal pitch" frequency
} SndPcm;

bool SndDecodeFile(const char *path, SndPcm *out);     // .mp3 or .ogg

// A file decoded a piece at a time (music), always as stereo.
typedef struct SndStream SndStream;
SndStream *SndStreamOpen(const char *path);              // .mp3, .ogg or a tracker module
void       SndStreamClose(SndStream *s);
unsigned   SndStreamRate(const SndStream *s);
unsigned   SndStreamChannels(const SndStream *s);
uint64_t   SndStreamLength(const SndStream *s);          // frames, 0 if unknown
uint64_t   SndStreamPos(const SndStream *s);
void       SndStreamSeek(SndStream *s, uint64_t frame);
void       SndStreamRead(SndStream *s, int16_t *out, unsigned frames);   // loops at the end
