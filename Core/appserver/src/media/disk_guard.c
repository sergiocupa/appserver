//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Disk guard of the video library (see disk_guard.h).

#include "disk_guard.h"
#include "appserver.h"
#include "appserver_log.h"
#include "frag_session.h"
#include "gw_path.h"
#include "thread_handler.h"
#include "xplatbase.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define GUARD_FREE_EVERY_MS    5000
#define GUARD_LIBRARY_EVERY_MS (5 * 60 * 1000)
#define GUARD_KICK_DELAY_MS    2000
#define GUARD_RECENT_S         60          /* a folder written this recently is never deleted */
#define GUARD_BUSY_MAX         64
#define GUARD_FOLDERS_MAX      4096
#define MB                     (1024LL * 1024LL)

typedef struct { char name[128]; int count; } Busy;
typedef struct { char name[128]; long long bytes; long long newest; } Folder;

static struct
{
    int            init, started;
    xmutex_t       lock;           /* the state below */
    xmutex_t       run;            /* one measure at a time */
    Thread*        thr;
    volatile int   stop, kick;
    DiskGuardState st;
    Busy           busy[GUARD_BUSY_MAX];
} G;

static void ensure(void)
{
    if (G.init) return;
    G.init = 1;
    thread_mutex_init_inline(&G.lock);
    thread_mutex_init_inline(&G.run);
    G.st.FreeBytes = G.st.TotalBytes = G.st.LibraryBytes = -1;
}

// ---- measure ---------------------------------------------------------------------------------

typedef struct { const char* dir; long long bytes; long long newest; int depth; } Walk;

static void walk_entry(void* user, const char* name, int is_dir)
{
    Walk* w = (Walk*)user;
    char p[1100];
    gw_path_join(p, sizeof p, w->dir, name);
#ifdef _WIN32
    struct _stat64 s;
    int ok = _stat64(p, &s) == 0;
#else
    struct stat s;
    int ok = stat(p, &s) == 0;
#endif
    /* the files' times: a folder's own time changes when anything inside is deleted */
    if (ok && !is_dir && (long long)s.st_mtime > w->newest) w->newest = (long long)s.st_mtime;
    if (is_dir)
    {
        if (w->depth >= 16) return;
        Walk sub = { p, 0, w->newest, w->depth + 1 };
        gw_dir_list(p, walk_entry, &sub);
        w->bytes += sub.bytes;
        if (sub.newest > w->newest) w->newest = sub.newest;
    }
    else if (ok) w->bytes += (long long)s.st_size;
}

typedef struct { const char* root; Folder* f; int n; long long loose; } Top;

static void top_entry(void* user, const char* name, int is_dir)
{
    Top* t = (Top*)user;
    if (!is_dir)
    {
        Walk w = { t->root, 0, 0, 0 };
        walk_entry(&w, name, 0);
        t->loose += w.bytes;
        return;
    }
    if (t->n >= GUARD_FOLDERS_MAX || strlen(name) >= sizeof t->f[0].name) return;
    char p[1100];
    gw_path_join(p, sizeof p, t->root, name);
    Walk w = { p, 0, 0, 0 };
    gw_dir_list(p, walk_entry, &w);
    Folder* f = &t->f[t->n++];
    snprintf(f->name, sizeof f->name, "%s", name);
    f->bytes = w.bytes;
    f->newest = w.newest;
}

static int by_age(const void* a, const void* b)
{
    long long x = ((const Folder*)a)->newest, y = ((const Folder*)b)->newest;
    return x < y ? -1 : x > y;
}

static int is_busy(const char* name)
{
    for (int i = 0; i < GUARD_BUSY_MAX; i++) if (G.busy[i].count > 0 && !strcmp(G.busy[i].name, name)) return 1;
    return 0;
}

static void measure_free(void)
{
    int64 fr = -1, total = -1;
    char path[700];
    thread_mutex_lock_inline(&G.lock);
    snprintf(path, sizeof path, "%s", G.st.Path);
    thread_mutex_unlock_inline(&G.lock);
    app_disk_space(path, &fr, &total);
    if (app_fault("disk-full")) fr = 0;               /* test hook: the disk looks full */

    thread_mutex_lock_inline(&G.lock);
    long long min = G.st.MinFreeBytes;
    int was_low = G.st.Low, was_critical = G.st.Critical;
    G.st.FreeBytes = fr;
    G.st.TotalBytes = total;
    G.st.Low = fr >= 0 && min > 0 && fr < min;
    G.st.Critical = fr >= 0 && min > 0 && fr < min / 2;
    int low = G.st.Low, critical = G.st.Critical;
    thread_mutex_unlock_inline(&G.lock);

    if (critical && !was_critical)
        app_log(APPLOG_ERROR, "disk", NULL, NULL, "%.0f MB free in %s, below half the minimum (%.0f MB): recordings in progress are closed\n",
                (double)fr / MB, path, (double)min / MB);
    else if (low && !was_low)
        app_log(APPLOG_WARN, "disk", NULL, NULL, "%.0f MB free in %s, below the minimum of %.0f MB: new uploads, preparations and recordings are refused\n",
                (double)fr / MB, path, (double)min / MB);
    else if (!low && was_low)
        app_log(APPLOG_INFO, "disk", NULL, NULL, "%.0f MB free in %s: new work accepted again\n", (double)fr / MB, path);
}

// Measures the library and, over the limit, deletes the folders used least recently.
static int apply_limit(void)
{
    char root[700];
    thread_mutex_lock_inline(&G.lock);
    snprintf(root, sizeof root, "%s", G.st.Path);
    long long max = G.st.LibraryMaxBytes;
    thread_mutex_unlock_inline(&G.lock);
    if (!root[0]) return 0;

    Top t = { root, (Folder*)calloc(GUARD_FOLDERS_MAX, sizeof(Folder)), 0, 0 };
    if (!t.f) return 0;
    gw_dir_list(root, top_entry, &t);
    long long total = t.loose;
    for (int i = 0; i < t.n; i++) total += t.f[i].bytes;

    int removed = 0;
    long long removed_bytes = 0;
    if (max > 0 && total > max)
    {
        qsort(t.f, (size_t)t.n, sizeof(Folder), by_age);
        long long now = (long long)time(NULL);
        for (int i = 0; i < t.n && total > max; i++)
        {
            Folder* f = &t.f[i];
            thread_mutex_lock_inline(&G.lock);
            int busy = is_busy(f->name);
            thread_mutex_unlock_inline(&G.lock);
            if (busy || frag_session_running(f->name) || now - f->newest < GUARD_RECENT_S) continue;
            char p[1100];
            gw_path_join(p, sizeof p, root, f->name);
            int ok = gw_rmtree(p);           /* a session being prepared was skipped above */
            if (!ok)
            {
                app_log(APPLOG_WARN, "disk", NULL, NULL, "library over its limit: could not delete %s (in use?)\n", f->name);
                continue;
            }
            total -= f->bytes;
            removed++;
            removed_bytes += f->bytes;
            app_log(APPLOG_INFO, "disk", NULL, NULL, "library over its limit of %.0f MB: deleted %s (%.1f MB, the least recently used)\n",
                    (double)max / MB, f->name, (double)f->bytes / MB);
        }
        if (total > max)
            app_log(APPLOG_WARN, "disk", NULL, NULL, "library still over its limit: %.0f MB of %.0f MB; the rest is in use or recent\n", (double)total / MB, (double)max / MB);
    }
    free(t.f);
    thread_mutex_lock_inline(&G.lock);
    G.st.LibraryBytes = total;
    G.st.Removed += removed;
    G.st.RemovedBytes += removed_bytes;
    thread_mutex_unlock_inline(&G.lock);
    return removed;
}

int disk_guard_check_now(void)
{
    ensure();
    thread_mutex_lock_inline(&G.run);
    int removed = apply_limit();
    measure_free();                                   /* after: what was deleted counts */
    thread_mutex_unlock_inline(&G.run);
    return removed;
}

#ifdef _WIN32
static DWORD WINAPI guard_loop(void* arg)
#else
static void* guard_loop(void* arg)
#endif
{
    (void)arg;
    int since_free = GUARD_FREE_EVERY_MS, since_lib = 0, kick_wait = -1;
    while (!G.stop)
    {
        xsleep_ms(200);
        since_free += 200; since_lib += 200;
        if (G.kick) { G.kick = 0; kick_wait = GUARD_KICK_DELAY_MS; }
        if (kick_wait >= 0) kick_wait -= 200;
        if (since_lib >= GUARD_LIBRARY_EVERY_MS || (kick_wait >= 0 && kick_wait < 200))
        {
            kick_wait = -1; since_lib = 0; since_free = 0;
            disk_guard_check_now();
        }
        else if (since_free >= GUARD_FREE_EVERY_MS)
        {
            since_free = 0;
            thread_mutex_lock_inline(&G.run);
            measure_free();
            thread_mutex_unlock_inline(&G.run);
        }
    }
    return 0;
}

// ---- API -------------------------------------------------------------------------------------

void disk_guard_start(const char* library, long long min_free_mb, long long library_max_mb)
{
    ensure();
    thread_mutex_lock_inline(&G.lock);
    snprintf(G.st.Path, sizeof G.st.Path, "%s", library ? library : "");
    G.st.MinFreeBytes = (min_free_mb < 0 ? 1024 : min_free_mb) * MB;
    G.st.LibraryMaxBytes = library_max_mb > 0 ? library_max_mb * MB : 0;
    thread_mutex_unlock_inline(&G.lock);
    disk_guard_check_now();                            /* the first answer already knows the disk */
    if (G.started) return;
    G.stop = 0;
    int st = 0;
    G.thr = thread_create(guard_loop, NULL, &st);
    G.started = G.thr != NULL;
    thread_mutex_lock_inline(&G.lock);
    DiskGuardState s = G.st;
    thread_mutex_unlock_inline(&G.lock);
    app_log(APPLOG_INFO, "disk", NULL, NULL, "library in %s: %.0f MB free, minimum %.0f MB, library %.0f MB%s\n", s.Path,
            (double)s.FreeBytes / MB, (double)s.MinFreeBytes / MB, (double)s.LibraryBytes / MB, s.LibraryMaxBytes ? "" : " (no size limit)");
}

void disk_guard_stop(void)
{
    if (!G.started) return;
    G.stop = 1;
    thread_join(&G.thr);
    G.thr = NULL;
    G.started = 0;
}

int disk_guard_refuses(char* msg, int cap)
{
    ensure();
    thread_mutex_lock_inline(&G.lock);
    int low = G.st.Low;
    long long fr = G.st.FreeBytes, min = G.st.MinFreeBytes;
    thread_mutex_unlock_inline(&G.lock);
    if (!low && app_fault("disk-full")) { low = 1; fr = 0; }   /* the hook answers before the next measure */
    if (low && msg && cap > 0)
        snprintf(msg, (size_t)cap, "The server's disk is almost full (%.0f MB free; at least %.0f MB are needed). Delete videos or recordings, or free space on the disk, and try again.",
                 (double)(fr < 0 ? 0 : fr) / MB, (double)min / MB);
    return low;
}

int disk_guard_critical(void)
{
    ensure();
    thread_mutex_lock_inline(&G.lock);
    int c = G.st.Critical;
    thread_mutex_unlock_inline(&G.lock);
    return c || app_fault("disk-full");
}

void disk_guard_busy(const char* name, int on)
{
    if (!name || !name[0] || strlen(name) >= sizeof G.busy[0].name) return;
    ensure();
    thread_mutex_lock_inline(&G.lock);
    int free_slot = -1, done = 0;
    for (int i = 0; i < GUARD_BUSY_MAX && !done; i++)
    {
        if (G.busy[i].count > 0 && !strcmp(G.busy[i].name, name))
        {
            G.busy[i].count += on ? 1 : -1;
            done = 1;
        }
        else if (G.busy[i].count <= 0 && free_slot < 0) free_slot = i;
    }
    if (!done && on && free_slot >= 0)
    {
        snprintf(G.busy[free_slot].name, sizeof G.busy[0].name, "%s", name);
        G.busy[free_slot].count = 1;
    }
    thread_mutex_unlock_inline(&G.lock);
}

void disk_guard_kick(void) { G.kick = 1; }

void disk_guard_state(DiskGuardState* out)
{
    ensure();
    thread_mutex_lock_inline(&G.lock);
    *out = G.st;
    thread_mutex_unlock_inline(&G.lock);
}
