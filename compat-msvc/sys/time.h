// MSVC host-test shim: <sys/time.h> (struct timeval + gettimeofday) for the core.
#pragma once

#include <time.h>
#include <winsock2.h>

#ifdef __cplusplus
extern "C" {
#endif

static __inline int kairo98_msvc_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    if (tv) {
        FILETIME ft;
        ULARGE_INTEGER t;
        GetSystemTimeAsFileTime(&ft);
        t.LowPart = ft.dwLowDateTime;
        t.HighPart = ft.dwHighDateTime;
        t.QuadPart = (t.QuadPart - 116444736000000000ULL) / 10ULL;
        tv->tv_sec = (long)(t.QuadPart / 1000000ULL);
        tv->tv_usec = (long)(t.QuadPart % 1000000ULL);
    }
    return 0;
}

#ifdef __cplusplus
}
#endif

#ifndef gettimeofday
#define gettimeofday kairo98_msvc_gettimeofday
#endif
