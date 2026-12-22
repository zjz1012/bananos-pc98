// MSVC host-test shim: the handful of <unistd.h> calls the core makes.
#pragma once

#include <io.h>
#include <direct.h>
#include <process.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif

#define close _close
#define read _read
#define write _write
#define lseek _lseek
#define unlink _unlink
#define access _access
#define isatty _isatty
#define getcwd _getcwd
#define chdir _chdir
#define getpid _getpid
#define fsync _commit
#define rmdir _rmdir
#define usleep(us) Sleep((us) / 1000)
#undef F_OK
#define F_OK 0
#ifndef R_OK
#define R_OK 4
#define W_OK 2
#endif

static __inline int kairo98_msvc_ftruncate(int fd, long long size)
{
    return _chsize_s(fd, size) == 0 ? 0 : -1;
}
#define ftruncate kairo98_msvc_ftruncate
