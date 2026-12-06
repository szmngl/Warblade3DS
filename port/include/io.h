#pragma once
// io.h: the few MSVC low-level file calls the game uses, on newlib (port/compat.c).
#include <stddef.h>

#define _O_RDONLY 0x0000
#define _O_WRONLY 0x0001
#define _O_RDWR   0x0002
#define _O_APPEND 0x0008
#define _O_CREAT  0x0100
#define _O_TRUNC  0x0200
#define _O_EXCL   0x0400
#define _O_TEXT   0x4000
#define _O_BINARY 0x8000
#define _S_IREAD  0x0100
#define _S_IWRITE 0x0080

int  _open(const char *path, int msvcFlags, ...);
int  _close(int fd);
int  _read(int fd, void *buf, unsigned count);
int  _write(int fd, const void *buf, unsigned count);
long _filelength(int fd);
int  _set_fmode(int mode);

// 3DS port: loading-time statistics: 0 pictures, 1 sounds (port/n3ds.c, port/n3ds_audio.c),
// 2 the game's own files (port/compat.c).
typedef struct { unsigned long count; unsigned long long bytes, openMs, readMs; } LoadStats;
extern LoadStats g_loadStats[3];
unsigned long long PortMillis(void);
// Time spent in a few big jobs, for the "Pause" lines in the log (port/n3ds.c).
enum { PROF_PICTURES, PROF_ARCHIVE, PROF_MUSIC, PROF_SOUNDS, PROF_LEVEL_START, PROF_LEVEL_DATA,
       PROF_LEVEL_PACK, PROF_SAVE, PROF_GAME_MUSIC, PROF_COUNT };
void PortProf(int what, unsigned long long ms);
