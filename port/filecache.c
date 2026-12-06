// filecache.c: see filecache.h.
//
// File layout:
//   0       header (512 bytes): magic, version, entry count, capacity
//   512     index: FC_CAPACITY entries of 128 bytes (only the first `count` are valid)
//   DATA0   data, each entry's starting at a multiple of 512 (the card's sector size)
// Data is written before its index entry, and the count last, so an interrupted write at
// worst loses the newest entries (they are converted again). Entries whose data reaches
// past the end of the file are dropped when the file is opened.
//
// The file is read and written with the system's file calls directly (one call per read,
// straight into the destination), not with stdio: stdio reads SD files 1 KB per call.
#include <stdlib.h>
#include <string.h>
#include "filecache.h"

#define FC_MAGIC     0x43464257u        // "WBFC"
#define FC_FORMAT    1u
#define FC_CAPACITY  2048
#define FC_HDR       512u
#define FC_DATA0     (FC_HDR + FC_CAPACITY * 128u)
#define FC_CHUNK     (1024u * 1024u)    // largest single read or write
#define HASH_SIZE    4096               // power of two, > 2 * FC_CAPACITY

typedef struct {
    uint32_t magic, version, count, capacity;
} FcHeader;

_Static_assert(sizeof(FcEntry) == 128, "index entry size");

// ---- the file itself: the 3DS file system, or POSIX for tests on a PC ----------------------

#ifdef __3DS__
#include <3ds.h>

static FS_Archive s_arch;
static Handle     s_file;
static bool       s_archOpen, s_fileOpen;

static bool IoOpen(const char *path)
{
    if (R_FAILED(FSUSER_OpenArchive(&s_arch, ARCHIVE_SDMC, fsMakePath(PATH_EMPTY, ""))))
        return false;
    s_archOpen = true;
    if (R_FAILED(FSUSER_OpenFile(&s_file, s_arch, fsMakePath(PATH_ASCII, path),
                                 FS_OPEN_READ | FS_OPEN_WRITE | FS_OPEN_CREATE, 0)))
        return false;
    s_fileOpen = true;
    return true;
}

static void IoClose(void)
{
    if (s_fileOpen)
        FSFILE_Close(s_file);
    if (s_archOpen)
        FSUSER_CloseArchive(s_arch);
    s_fileOpen = s_archOpen = false;
}

static bool IoRead(uint64_t off, void *buf, uint32_t size)
{
    u32 got = 0;
    return R_SUCCEEDED(FSFILE_Read(s_file, &got, off, buf, size)) && got == size;
}

static bool IoWrite(uint64_t off, const void *buf, uint32_t size)
{
    u32 put = 0;
    return R_SUCCEEDED(FSFILE_Write(s_file, &put, off, buf, size, 0)) && put == size;
}

static uint64_t IoSize(void)
{
    u64 size = 0;
    if (R_FAILED(FSFILE_GetSize(s_file, &size)))
        return 0;
    return size;
}

static bool IoSetSize(uint64_t size) { return R_SUCCEEDED(FSFILE_SetSize(s_file, size)); }
static void IoFlush(void)            { if (s_fileOpen) FSFILE_Flush(s_file); }

#else   // PC (tests)
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>

static int s_fd = -1;

static bool IoOpen(const char *path)
{
    s_fd = open(path, O_RDWR | O_CREAT, 0644);
    return s_fd >= 0;
}

static void IoClose(void)
{
    if (s_fd >= 0)
        close(s_fd);
    s_fd = -1;
}

static bool IoRead(uint64_t off, void *buf, uint32_t size)
{
    return pread(s_fd, buf, size, (off_t)off) == (ssize_t)size;
}

static bool IoWrite(uint64_t off, const void *buf, uint32_t size)
{
    return pwrite(s_fd, buf, size, (off_t)off) == (ssize_t)size;
}

static uint64_t IoSize(void)
{
    struct stat st;
    return fstat(s_fd, &st) == 0 ? (uint64_t)st.st_size : 0;
}

static bool IoSetSize(uint64_t size) { return ftruncate(s_fd, (off_t)size) == 0; }
static void IoFlush(void)            { if (s_fd >= 0) fsync(s_fd); }
#endif

// ---- index ---------------------------------------------------------------------------------

static FcEntry  *s_entries;
static uint32_t  s_count;
static uint32_t  s_version;
static uint64_t  s_end;                 // end of the data written so far
static int16_t   s_hash[HASH_SIZE];     // entry index + 1, 0 = empty
static bool      s_open;

static uint32_t HashName(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s)
        h = (h ^ (unsigned char)*s++) * 16777619u;
    return h;
}

static void HashInsert(uint32_t i)
{
    uint32_t slot = HashName(s_entries[i].name) & (HASH_SIZE - 1);
    while (s_hash[slot])
        slot = (slot + 1) & (HASH_SIZE - 1);
    s_hash[slot] = (int16_t)(i + 1);
}

static int FindIndex(const char *name)
{
    uint32_t slot = HashName(name) & (HASH_SIZE - 1);
    while (s_hash[slot]) {
        int i = s_hash[slot] - 1;
        if (strcmp(s_entries[i].name, name) == 0)
            return i;
        slot = (slot + 1) & (HASH_SIZE - 1);
    }
    return -1;
}

static bool WriteHeader(void)
{
    uint8_t block[FC_HDR];
    FcHeader h = { FC_MAGIC, s_version, s_count, FC_CAPACITY };

    memset(block, 0, sizeof(block));
    memcpy(block, &h, sizeof(h));
    return IoWrite(0, block, sizeof(block));
}

// Starts the file empty: header, and room for the index.
static bool Reset(void)
{
    s_count = 0;
    memset(s_hash, 0, sizeof(s_hash));
    s_end = FC_DATA0;
    return IoSetSize(0) && IoSetSize(FC_DATA0) && WriteHeader();
}

static bool EntryValid(const FcEntry *e, uint64_t fileSize)
{
    return memchr(e->name, 0, FC_NAME_LEN) != NULL && e->name[0] &&
           e->offset >= FC_DATA0 && e->offset % 512 == 0 &&
           (uint64_t)e->offset + e->size <= fileSize;
}

bool FcOpen(const char *path, uint32_t version)
{
    FcHeader h;
    uint64_t size;
    uint32_t i, kept = 0;

    FcClose();
    s_version = (version << 8) | FC_FORMAT;
    s_entries = calloc(FC_CAPACITY, sizeof(FcEntry));
    if (!s_entries || !IoOpen(path)) {
        FcClose();
        return false;
    }
    s_open = true;
    size = IoSize();
    if (size < FC_DATA0 || !IoRead(0, &h, sizeof(h)) || h.magic != FC_MAGIC ||
        h.version != s_version || h.capacity != FC_CAPACITY || h.count > FC_CAPACITY ||
        (h.count && !IoRead(FC_HDR, s_entries, h.count * (uint32_t)sizeof(FcEntry)))) {
        if (!Reset()) {
            FcClose();
            return false;
        }
        return true;
    }
    // Keep the valid entries (and the newest of any duplicate names).
    s_end = FC_DATA0;
    memset(s_hash, 0, sizeof(s_hash));
    for (i = 0; i < h.count; i++) {
        FcEntry *e = &s_entries[i];
        int dup;
        if (!EntryValid(e, size))
            continue;
        s_count = kept;
        dup = FindIndex(e->name);
        if (dup >= 0) {
            s_entries[dup] = *e;
        } else {
            if (kept != i)
                s_entries[kept] = *e;
            HashInsert(kept++);
        }
        if ((uint64_t)e->offset + e->size > s_end)
            s_end = (uint64_t)e->offset + e->size;
    }
    s_count = kept;
    // Entries were dropped: write the index back so that its positions match.
    if (kept != h.count &&
        (!(kept == 0 || IoWrite(FC_HDR, s_entries, kept * (uint32_t)sizeof(FcEntry))) || !WriteHeader())) {
        if (!Reset()) {
            FcClose();
            return false;
        }
    }
    return true;
}

void FcClose(void)
{
    if (s_open)
        IoFlush();
    IoClose();
    free(s_entries);
    s_entries = NULL;
    s_count = 0;
    s_open = false;
    memset(s_hash, 0, sizeof(s_hash));
}

void FcFlush(void)
{
    if (s_open)
        IoFlush();
}

unsigned FcCount(void) { return s_count; }

const FcEntry *FcFind(const char *name)
{
    int i;
    if (!s_open || !name)
        return NULL;
    i = FindIndex(name);
    return i >= 0 ? &s_entries[i] : NULL;
}

bool FcRead(const FcEntry *e, void *dst)
{
    uint32_t done = 0;

    if (!s_open)
        return false;
    while (done < e->size) {
        uint32_t n = e->size - done > FC_CHUNK ? FC_CHUNK : e->size - done;
        if (!IoRead((uint64_t)e->offset + done, (uint8_t *)dst + done, n))
            return false;
        done += n;
    }
    return true;
}

bool FcAdd(const char *name, const uint32_t info[5], const void *data, uint32_t size)
{
    uint64_t offset = (s_end + 511) / 512 * 512;
    uint32_t done = 0, pos;
    int existing;
    FcEntry e;

    if (!s_open || !name || !name[0] || strlen(name) >= FC_NAME_LEN || offset + size > 0xFFFFFFFFu)
        return false;
    existing = FindIndex(name);
    if (existing < 0 && s_count >= FC_CAPACITY)
        return false;
    if (offset > s_end && !IoSetSize(offset))       // padding up to the sector boundary
        return false;
    while (done < size) {
        uint32_t n = size - done > FC_CHUNK ? FC_CHUNK : size - done;
        if (!IoWrite(offset + done, (const uint8_t *)data + done, n))
            return false;
        done += n;
    }
    s_end = offset + size;
    memset(&e, 0, sizeof(e));
    strcpy(e.name, name);
    e.offset = (uint32_t)offset;
    e.size = size;
    memcpy(e.info, info, sizeof(e.info));
    pos = existing >= 0 ? (uint32_t)existing : s_count;
    if (!IoWrite(FC_HDR + (uint64_t)pos * sizeof(FcEntry), &e, sizeof(e)))
        return false;
    s_entries[pos] = e;
    if (existing < 0) {
        HashInsert(pos);
        s_count++;
        WriteHeader();      // if this fails, the next start just doesn't see the entry
    }
    return true;
}
