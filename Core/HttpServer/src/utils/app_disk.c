//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Disk: free space of a folder's volume and the upload temporaries left by a process that died.

#include "../../include/appserver.h"
#include "app_disk.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/statvfs.h>
#include <dirent.h>
#include <signal.h>
#include <errno.h>
#include <unistd.h>
#endif

bool app_disk_space(const char* path, int64* free_bytes, int64* total_bytes)
{
    if (free_bytes) *free_bytes = -1;
    if (total_bytes) *total_bytes = -1;
    if (!path || !path[0]) return false;
#ifdef _WIN32
    ULARGE_INTEGER avail, total, all_free;
    if (!GetDiskFreeSpaceExA(path, &avail, &total, &all_free)) return false;
    if (free_bytes) *free_bytes = (int64)avail.QuadPart;     // what this user may still write
    if (total_bytes) *total_bytes = (int64)total.QuadPart;
#else
    struct statvfs v;
    if (statvfs(path, &v) != 0) return false;
    if (free_bytes) *free_bytes = (int64)v.f_bavail * (int64)v.f_frsize;
    if (total_bytes) *total_bytes = (int64)v.f_blocks * (int64)v.f_frsize;
#endif
    return true;
}

// 1 = the process exists (or exists and is not ours to look at); 0 = it does not.
static int process_alive(long pid)
{
    if (pid <= 0) return 0;
#ifdef _WIN32
    if (pid > 0x7FFFFFFFL) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
    DWORD code = 0;
    int alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
#else
    return kill((pid_t)pid, 0) == 0 || errno == EPERM;
#endif
}

static long self_pid(void)
{
#ifdef _WIN32
    return (long)GetCurrentProcessId();
#else
    return (long)getpid();
#endif
}

// "appsrv_<pid>_<seq>.body" (http_parser.c). Anything else in the folder is not ours.
static int temp_owner(const char* name, long* pid)
{
    const char* p = name;
    if (strncmp(p, "appsrv_", 7) != 0) return 0;
    p += 7;
    char* end = 0;
    long v = strtol(p, &end, 10);
    if (end == p || *end != '_') return 0;
    p = end + 1;
    strtol(p, &end, 10);
    if (end == p || strcmp(end, ".body") != 0) return 0;
    *pid = v;
    return 1;
}

static int remove_if_orphan(const char* dir, const char* name, long me, int64* bytes)
{
    long pid = 0;
    if (!temp_owner(name, &pid) || pid == me || process_alive(pid)) return 0;
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE* f = fopen(path, "rb");
    int64 size = 0;
    if (f)
    {
#ifdef _WIN32
        _fseeki64(f, 0, SEEK_END); size = (int64)_ftelli64(f);
#else
        fseeko(f, 0, SEEK_END); size = (int64)ftello(f);
#endif
        fclose(f);
    }
    if (remove(path) != 0) return 0;
    if (bytes && size > 0) *bytes += size;
    return 1;
}

int app_temp_cleanup(const char* dir, int64* bytes)
{
    if (bytes) *bytes = 0;
    if (!dir || !dir[0]) return 0;
    long me = self_pid();
    int n = 0;
#ifdef _WIN32
    char pattern[1200];
    snprintf(pattern, sizeof pattern, "%s\\appsrv_*.body", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do
    {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) n += remove_if_orphan(dir, fd.cFileName, me, bytes);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR* d = opendir(dir);
    if (!d) return 0;
    struct dirent* e;
    while ((e = readdir(d)) != 0) n += remove_if_orphan(dir, e->d_name, me, bytes);
    closedir(d);
#endif
    return n;
}
