#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  What the log says about memory by itself (see appserver_memory.h).

#include "appserver_memory.h"
#include "appserver_log.h"
#include "xplatbase.h"
#include "memory_pool.h"
#include "thread_handler.h"
#include "mem_leak_verifier.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#include <unistd.h>
#endif

#define TICK_MS       500
#define WINDOW_MS     60000             /* APPSERVER_TEST_WATCH_S changes it (tests) */
#define SCAN_GAP_MS   600000            /* at most one automatic scan each 10 min */
#define PAGE_BYTES    65536ll           /* unit of MemPoolStats.cached_chunks */
#define RECHECKS      16
#define INSTANCES     16

typedef struct Recheck
{
    int          used;
    char         module[24], session[48];
    AppMemoryUse before;
    int64_t      due;
} Recheck;

static struct
{
    int          ready;
    xmutex_t     lock;
    Thread*      thread;
    volatile int stop;
    int          window_ms, instances;      /* instances already told */
    /* scan */
    int          scan_on, scan_pending;
    uint64_t     scan_event, scans;
    char         scan_session[48];
    int64_t      scan_last;                 /* 0 = never */
    Recheck      recheck[RECHECKS];
} M;

static int64_t now_ms(void)
{
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static double mb(int64_t b) { return (double)b / (1024.0 * 1024.0); }

static long my_pid(void)
{
#ifdef _WIN32
    return (long)GetCurrentProcessId();
#else
    return (long)getpid();
#endif
}

// ---- the rule -----------------------------------------------------------------------------------

AppMemoryUse app_memory_use(void)
{
    MemPoolStats s;
    memop_get_stats(&s);
    AppMemoryUse u = { (int64_t)(s.alloc_count - s.free_count), (int64_t)s.os_reserved_bytes - (int64_t)s.cached_chunks * PAGE_BYTES };
    return u;
}

int app_memory_over(int64_t blocks, int64_t bytes, int sessions)
{
    int64_t k = 1 + (sessions > 0 ? sessions : 0);
    return blocks > APP_GROWTH_BLOCKS * k || bytes > APP_GROWTH_BYTES * k;
}

int app_growth_window(AppGrowth* g, AppMemoryUse floor, int sessions, AppMemoryUse* grew)
{
    if (!g->started) { g->started = 1; g->ref = floor; return 0; }
    if (floor.Blocks < g->ref.Blocks) g->ref.Blocks = floor.Blocks;
    if (floor.Bytes < g->ref.Bytes) g->ref.Bytes = floor.Bytes;
    AppMemoryUse d = { floor.Blocks - g->ref.Blocks, floor.Bytes - g->ref.Bytes };
    if (!app_memory_over(d.Blocks, d.Bytes, sessions)) { g->high = 0; return 0; }
    if (++g->high < 2) return 0;
    g->high = 0;
    g->ref = floor;
    if (grew) *grew = d;
    return 1;
}

// ---- instances ----------------------------------------------------------------------------------

int app_memory_instances(char* self, size_t cap)
{
    XplatInstanceInfo all[INSTANCES], me;
    int n = xplat_instance_list(all, INSTANCES);
    memset(&me, 0, sizeof me);
    me.Identity = xplat_instance_id();
    snprintf(me.Module, sizeof me.Module, "%s", xplat_instance_module());
    if (self && cap) xplat_instance_text(&me, self, (int)cap);
    return n;
}

static size_t quoted(char* out, size_t cap, const char* s)
{
    size_t o = 0;
    out[o++] = '"';
    for (; *s && o + 4 < cap; s++)
    {
        if (*s == '"' || *s == '\\') out[o++] = '\\';
        if ((unsigned char)*s >= 0x20) out[o++] = *s;
    }
    out[o++] = '"';
    out[o] = '\0';
    return o;
}

int app_memory_instances_json(char* out, size_t cap)
{
    XplatInstanceInfo all[INSTANCES];
    char self[160], text[160], line[440], q[900];
    int n = xplat_instance_list(all, INSTANCES);
    app_memory_instances(self, sizeof self);
    quoted(q, sizeof q, self);
    size_t o = (size_t)snprintf(out, cap, "{\"count\":%d,\"self\":%s,\"list\":[", n, q);
    for (int i = 0; i < n && i < INSTANCES && o < cap; i++)
    {
        snprintf(line, sizeof line, "%s from %s", xplat_instance_text(&all[i], text, sizeof text), all[i].Module);
        quoted(q, sizeof q, line);
        o += (size_t)snprintf(out + o, cap - o, "%s%s", i ? "," : "", q);
    }
    if (o + 3 > cap) { if (cap) out[0] = '\0'; return 0; }
    memcpy(out + o, "]}", 3);
    return (int)o + 2;
}

/* The first time says which one it is; after that, only what is new. */
static void look_for_instances(void)
{
    XplatInstanceInfo all[INSTANCES];
    char text[160], first[160];
    int n = xplat_instance_list(all, INSTANCES);
    if (n > INSTANCES) n = INSTANCES;
    if (n <= M.instances) return;
    if (M.instances == 0)
    {
        app_memory_instances(text, sizeof text);
        app_log(APPLOG_INFO, "memory", NULL, NULL, "pool instance %s, pid %ld, %s, from %s", text, my_pid(),
                n == 1 ? "single" : "NOT the only one", xplat_instance_module());
        M.instances = 1;
    }
    xplat_instance_text(&all[0], first, sizeof first);
    for (int i = M.instances; i < n; i++)
        app_log(APPLOG_ERROR, "memory", NULL, NULL,
                "SECOND pool instance %s, pid %ld, from %s; the first is %s: that module has its own copy of xplatbase, and memory freed "
                "across the two corrupts the heap. Link it to the shared library (XPLATBASE_USE_SHARED)",
                xplat_instance_text(&all[i], text, sizeof text), my_pid(), all[i].Module, first);
    M.instances = n;
}

// ---- scan ---------------------------------------------------------------------------------------

static void scan(uint64_t ev, const char* session)
{
    char why[40] = "the warning above";
    if (ev) snprintf(why, sizeof why, "event #%llu", (unsigned long long)ev);
    if (M.instances > 1)
    {
        app_log(APPLOG_WARN, "log", session, NULL, "memory above the limit (%s): NOT scanned, because this process has %d pool instances", why, M.instances);
        return;
    }
#ifdef _WIN32
    MemLeakReport rep;
    MemLeakItem items[MEM_LEAK_MAX_ITEMS];
    memset(&rep, 0, sizeof rep);
    app_log(APPLOG_INFO, "log", session, NULL, "memory above the limit (%s): scanning with mem_leak_watch", why);
    mem_leak_verify_scan_now(&rep, items, MEM_LEAK_MAX_ITEMS);
    app_log(rep.IsClean ? APPLOG_INFO : APPLOG_WARN, "log", session, NULL, "scan for %s: %s (%u suspect block(s) of the application, %llu bytes)",
            why, rep.Summary, rep.AppLeakCandidates, (unsigned long long)rep.AppLeakBytes);
    int shown = 0;
    for (int i = 0; i < MEM_LEAK_MAX_ITEMS && i < (int)rep.TotalCandidates && shown < 5; i++)
    {
        /* one line for each place, with everything created there */
        MemLeakItem* a = &items[i];
        if (a->IsInternalFalsePositive || !a->Bytes) continue;
        for (int k = i + 1; k < MEM_LEAK_MAX_ITEMS && k < (int)rep.TotalCandidates; k++)
        {
            MemLeakItem* b = &items[k];
            if (b->IsInternalFalsePositive || a->PrimaryLine != b->PrimaryLine || strcmp(a->PrimaryFunc, b->PrimaryFunc) || strcmp(a->PrimaryFile, b->PrimaryFile)) continue;
            a->Bytes += b->Bytes;
            a->UsedBlocks += b->UsedBlocks;
            if (b->AgeMs > a->AgeMs) a->AgeMs = b->AgeMs;
            b->Bytes = 0;
        }
        app_log(APPLOG_WARN, "log", session, NULL, "scan for %s: %llu bytes, %u block(s), up to %llu ms old, created at %s (%s:%d)",
                why, (unsigned long long)a->Bytes, a->UsedBlocks, (unsigned long long)a->AgeMs,
                a->PrimaryFunc[0] ? a->PrimaryFunc : "?", a->PrimaryFile[0] ? a->PrimaryFile : "?", a->PrimaryLine);
        shown++;
    }
#else
    app_log(APPLOG_INFO, "log", session, NULL, "memory above the limit (%s); mem_leak_watch exists only on Windows: no scan here", why);
#endif
}

void app_memory_scan(uint64_t ev, const char* session)
{
    if (!M.ready || !M.scan_on) return;
    thread_mutex_lock_inline(&M.lock);
    int64_t t = now_ms();
    if (!M.scan_pending && (!M.scan_last || t - M.scan_last >= SCAN_GAP_MS))
    {
        M.scan_pending = 1;
        M.scan_last = t;
        M.scan_event = ev;
        snprintf(M.scan_session, sizeof M.scan_session, "%s", session ? session : "");
    }
    thread_mutex_unlock_inline(&M.lock);
}

uint64_t app_memory_scans(void) { return M.scans; }

// ---- sessions that ended above the limit --------------------------------------------------------

void app_memory_recheck(const char* module, const char* session, AppMemoryUse before)
{
    if (!M.ready) return;
    thread_mutex_lock_inline(&M.lock);
    for (int i = 0; i < RECHECKS; i++)
    {
        Recheck* r = &M.recheck[i];
        if (r->used) continue;          /* all taken: the growth of the process still tells */
        r->used = 1;
        snprintf(r->module, sizeof r->module, "%s", module ? module : "");
        snprintf(r->session, sizeof r->session, "%s", session ? session : "");
        r->before = before;
        r->due = now_ms() + M.window_ms / 6;
        break;
    }
    thread_mutex_unlock_inline(&M.lock);
}

/* 1 = warned */
static int rechecks(int64_t t)
{
    int warned = 0;
    for (int i = 0; i < RECHECKS; i++)
    {
        Recheck r;
        thread_mutex_lock_inline(&M.lock);
        r = M.recheck[i];
        if (r.used && t >= r.due) M.recheck[i].used = 0;
        else r.used = 0;
        thread_mutex_unlock_inline(&M.lock);
        if (!r.used) continue;
        AppMemoryUse u = app_memory_use();
        int open = app_log_sessions();
        long long db = u.Blocks - r.before.Blocks, dy = u.Bytes - r.before.Bytes;
        if (!app_memory_over(db, dy, open)) continue;
        uint64_t ev = app_log(APPLOG_WARN, r.module, r.session, NULL,
                              "%d s after the session closed, memory did not come back: %+lld blocks %+.1fMB since it started (process-wide, %d session(s) open)",
                              M.window_ms / 6000, db, mb(dy), open);
        app_memory_scan(ev, r.session);
        warned = 1;
    }
    return warned;
}

// ---- the thread ---------------------------------------------------------------------------------

#ifdef _WIN32
static DWORD WINAPI watch(void* arg)
#else
static void* watch(void* arg)
#endif
{
    (void)arg;
    AppGrowth g;
    AppMemoryUse low = app_memory_use();
    int64_t began = now_ms(), sampled = began, since = began;
    memset(&g, 0, sizeof g);
    while (!M.stop)
    {
        xsleep_ms(TICK_MS);
        int64_t t = now_ms();
        look_for_instances();
        if (rechecks(t)) { memset(&g, 0, sizeof g); since = t; }      /* told already: a new reference */
        if (t - sampled >= M.window_ms / 12)
        {
            AppMemoryUse u = app_memory_use();
            sampled = t;
            if (u.Blocks < low.Blocks) low.Blocks = u.Blocks;
            if (u.Bytes < low.Bytes) low.Bytes = u.Bytes;
            if (t - began >= M.window_ms)
            {
                AppMemoryUse d;
                int open = app_log_sessions();
                if (app_growth_window(&g, low, open, &d))
                {
                    uint64_t ev = app_log(APPLOG_WARN, "memory", NULL, NULL,
                                          "memory keeps above where it was: %+lld blocks %+.1fMB in the last %llds, with %d session(s) open",
                                          (long long)d.Blocks, mb(d.Bytes), (long long)((t - since) / 1000), open);
                    app_memory_scan(ev, NULL);
                    since = t;
                }
                began = t;
                low = u;
            }
        }
        uint64_t ev = 0;
        char session[48] = "";
        thread_mutex_lock_inline(&M.lock);
        int go = M.scan_pending;
        if (go) { ev = M.scan_event; memcpy(session, M.scan_session, sizeof session); M.scan_pending = 0; M.scans++; }
        thread_mutex_unlock_inline(&M.lock);
        if (go) scan(ev, session[0] ? session : NULL);
    }
    return 0;
}

void app_memory_start(int scan_on)
{
    if (!M.ready) { thread_mutex_init_inline(&M.lock); M.ready = 1; }
    if (M.thread) return;
    const char* s = app_test_hooks() ? getenv("APPSERVER_TEST_WATCH_S") : NULL;
    int st = 0;
    M.window_ms = s && atoi(s) > 0 ? atoi(s) * 1000 : WINDOW_MS;
    M.scan_on = scan_on;
    M.stop = 0;
    look_for_instances();
    M.thread = thread_create(watch, NULL, &st);
}

void app_memory_stop(void)
{
    if (!M.thread) return;
    M.stop = 1;
    thread_join(&M.thread);
    M.thread = NULL;
    M.instances = 0;            /* a server created again says it again */
}
