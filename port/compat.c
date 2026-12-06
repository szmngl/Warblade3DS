// compat.c: MSVC's _open family on top of newlib's POSIX calls.
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>
#include "io.h"

const char *PortDataPath(const char *path);

int _open(const char *path, int msvcFlags, ...)
{
    int flags = 0;

    if ((msvcFlags & 3) == _O_RDONLY)
        path = PortDataPath(path);      // game data may come from inside the .cia
    switch (msvcFlags & 3) {
    case _O_WRONLY: flags = O_WRONLY; break;
    case _O_RDWR:   flags = O_RDWR; break;
    default:        flags = O_RDONLY; break;
    }
    if (msvcFlags & _O_APPEND) flags |= O_APPEND;
    if (msvcFlags & _O_CREAT)  flags |= O_CREAT;
    if (msvcFlags & _O_TRUNC)  flags |= O_TRUNC;
    if (msvcFlags & _O_EXCL)   flags |= O_EXCL;
    {
        unsigned long long t0 = PortMillis();
        int fd = open(path, flags, 0666);
        g_loadStats[2].openMs += PortMillis() - t0;
        if (fd >= 0)
            g_loadStats[2].count++;
        return fd;
    }
}

// Timed, for the "Pause" lines in the log (n3ds.c).
int _close(int fd)
{
    unsigned long long t0 = PortMillis();
    int r = close(fd);
    g_loadStats[2].readMs += PortMillis() - t0;
    return r;
}

int _read(int fd, void *buf, unsigned count)
{
    unsigned long long t0 = PortMillis();
    int r = (int)read(fd, buf, count);
    g_loadStats[2].readMs += PortMillis() - t0;
    if (r > 0)
        g_loadStats[2].bytes += (unsigned)r;
    return r;
}

int _write(int fd, const void *buf, unsigned count)
{
    unsigned long long t0 = PortMillis();
    int r = (int)write(fd, buf, count);
    g_loadStats[2].readMs += PortMillis() - t0;
    if (r > 0)
        g_loadStats[2].bytes += (unsigned)r;
    return r;
}
int _set_fmode(int mode)                             { (void)mode; return 0; }

long _filelength(int fd)
{
    struct stat st;
    return fstat(fd, &st) == 0 ? (long)st.st_size : -1;
}
