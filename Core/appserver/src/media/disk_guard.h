//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Disk guard of the video library: one per process, like the library.
//
//  - Minimum free space (AppMediaConfig.MinFreeMB, 1024 by default): below it, new work that
//    writes to the library (upload, file copy, preparation, recording) is refused with 507 and a
//    message for the person; below half of it, the recordings in progress are closed (what was
//    recorded stays playable). Leaving the low state is logged too.
//  - Library limit (AppMediaConfig.LibraryMaxMB, 0 = off): when the library passes it, the folders
//    used least recently are deleted until it fits. Never one being prepared, recorded or played
//    by the server, and never one written in the last minute.
//
//  A thread of its own measures the free space every 5 s; the library size is measured every
//  5 minutes and after each preparation or recording ends (disk_guard_kick).

#ifndef DISK_GUARD_H
#define DISK_GUARD_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DiskGuardState
{
    char      Path[700];          /* the library */
    long long FreeBytes;          /* -1 = unknown */
    long long TotalBytes;
    long long LibraryBytes;       /* -1 = not measured yet */
    long long MinFreeBytes;
    long long LibraryMaxBytes;    /* 0 = no limit */
    int       Low;                /* new work refused */
    int       Critical;           /* recordings in progress closed */
    int       Removed;            /* folders deleted by the limit since the start */
    long long RemovedBytes;
} DiskGuardState;

/* Starts (or reconfigures) the guard. min_free_mb < 0 = the default (1024); 0 = no minimum. */
void disk_guard_start(const char* library, long long min_free_mb, long long library_max_mb);
void disk_guard_stop(void);

/* 1 = new work that writes to the library must be refused now; 'msg' gets the text for the person. */
int  disk_guard_refuses(char* msg, int cap);

/* 1 = so little space that the recordings in progress must close. Cheap: reads the last measure. */
int  disk_guard_critical(void);

/* A library folder in use outside a preparation (recording, played as a source): the limit does
 * not delete it. Counted: each 1 needs its 0. */
void disk_guard_busy(const char* name, int on);

/* Something that writes to the library ended: measure (and apply the limit) soon. */
void disk_guard_kick(void);

/* Measures now and applies the limit on this thread. Returns how many folders it deleted. */
int  disk_guard_check_now(void);

void disk_guard_state(DiskGuardState* out);

#ifdef __cplusplus
}
#endif

#endif
