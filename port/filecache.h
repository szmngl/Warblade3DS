#pragma once
// filecache: the converted pictures and sounds, all in one file on the SD card.
//
// The 3DS finds a file on the SD card by reading its folder from the start, slowly (about
// 0.2 ms per entry, deleted entries included), so opening ~330 separate files took 40 s of
// every start. Here everything is in one file, opened once, with its index in memory.
#include <stdbool.h>
#include <stdint.h>

#define FC_NAME_LEN 100

typedef struct {
    char     name[FC_NAME_LEN];     // NUL-terminated key
    uint32_t offset, size;          // of the data in the file (offset is 512-aligned)
    uint32_t info[5];               // the caller's (picture or sound format)
} FcEntry;                          // 128 bytes, as stored in the file

// Opens the file (path on the SD card, e.g. "/3ds/warblade/cache.pak"), creating it if
// missing; starts it empty if it is from another `version` or damaged.
bool FcOpen(const char *path, uint32_t version);
void FcClose(void);
void FcFlush(void);                 // makes the additions so far safe on the card

const FcEntry *FcFind(const char *name);
bool FcRead(const FcEntry *e, void *dst);       // reads the whole entry's data into dst
// Adds (or replaces) an entry. False if the file is full or can't be written.
bool FcAdd(const char *name, const uint32_t info[5], const void *data, uint32_t size);
unsigned FcCount(void);
