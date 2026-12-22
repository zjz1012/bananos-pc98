// MSVC host-test shim: a minimal <dirent.h> over FindFirstFileA.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <stdlib.h>
#include <string.h>

struct dirent {
    char d_name[MAX_PATH];
    int d_type;
};

#ifndef DT_UNKNOWN
#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8
#endif

typedef struct {
    HANDLE handle;
    WIN32_FIND_DATAA data;
    struct dirent entry;
    int first;
} DIR;

static __inline DIR *opendir(const char *path)
{
    char pattern[MAX_PATH * 2 + 4];
    DIR *dir = (DIR *)calloc(1, sizeof(DIR));
    if (!dir) return NULL;
    _snprintf(pattern, sizeof(pattern), "%s\\*", path);
    dir->handle = FindFirstFileA(pattern, &dir->data);
    if (dir->handle == INVALID_HANDLE_VALUE) {
        free(dir);
        return NULL;
    }
    dir->first = 1;
    return dir;
}

static __inline struct dirent *readdir(DIR *dir)
{
    if (!dir) return NULL;
    if (dir->first) {
        dir->first = 0;
    } else if (!FindNextFileA(dir->handle, &dir->data)) {
        return NULL;
    }
    strncpy(dir->entry.d_name, dir->data.cFileName, MAX_PATH - 1);
    dir->entry.d_name[MAX_PATH - 1] = '\0';
    dir->entry.d_type = (dir->data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? DT_DIR : DT_REG;
    return &dir->entry;
}

static __inline int closedir(DIR *dir)
{
    if (dir) {
        FindClose(dir->handle);
        free(dir);
    }
    return 0;
}
