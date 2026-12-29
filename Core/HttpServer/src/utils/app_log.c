#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  One log for the whole server (see appserver_log.h).

#include "appserver_log.h"
#include "xplatbase.h"
#include "memory_pool.h"
#include "thread_handler.h"
#include "appserver_memory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <sys/time.h>
#endif

#define LOG_MAX_BYTES   (8u * 1024u * 1024u)
#define LOG_KEEP        3
#define RING_LINES      512
#define LINE_MAX        1024
#define SESSIONS_MAX    256

typedef struct Base
{
    int          used;
    char         name[48], module[24];
    MemPoolStats mem;
    AppMemoryUse use;
    time_t       at;          /* monotonic seconds (mono_s): the wall clock can jump (WSL, NTP) */
} Base;

static struct
{
    int          ready, file_failed;
    xmutex_t     lock;
    FILE*        f;
    char         path[1024];
    size_t       size;
    AppLogLevel  min;
    uint64_t     seq;
    uint64_t     per_level[4];
    char         ring[RING_LINES][LINE_MAX];
    unsigned char ring_level[RING_LINES];
    int          ring_next, ring_count;
    Base         base[SESSIONS_MAX];
    int          scan_on;     /* automatic scan (app_memory) */
    AppLogSink   sink;        /* set once, before any other thread logs */
    void*        sink_user;
} L;

static const char* LEVEL_TEXT[4] = { "DEBUG", "INFO ", "WARN ", "ERROR" };

static void now_text(char* out, size_t cap)
{
#ifdef _WIN32
    SYSTEMTIME t;
    GetLocalTime(&t);
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
#else
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d.%03d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000));
#endif
}

static void default_path(char* out, size_t cap)
{
    const char* env = getenv("APPSERVER_LOG_FILE");
    if (env && env[0]) { snprintf(out, cap, "%s", env); return; }
    char exe[1024] = "";
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, exe, (DWORD)sizeof exe);
    if (n == 0 || n >= sizeof exe) exe[0] = 0;
    char* slash = strrchr(exe, '\\');
#else
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    char* slash = strrchr(exe, '/');
#endif
    if (slash) { slash[1] = 0; snprintf(out, cap, "%sappserver.log", exe); }
    else snprintf(out, cap, "appserver.log");
}

static AppLogLevel level_of(const char* t, AppLogLevel def)
{
    if (!t || !t[0]) return def;
    if (!strcmp(t, "debug")) return APPLOG_DEBUG;
    if (!strcmp(t, "info")) return APPLOG_INFO;
    if (!strcmp(t, "warn") || !strcmp(t, "warning")) return APPLOG_WARN;
    if (!strcmp(t, "error")) return APPLOG_ERROR;
    return def;
}

static void open_file(void)
{
    if (L.f || L.file_failed) return;
    L.f = fopen(L.path, "ab");
    if (!L.f) { L.file_failed = 1; fprintf(stderr, "[log] could not open %s: only the console gets the log\n", L.path); return; }
    fseek(L.f, 0, SEEK_END);
    long s = ftell(L.f);
    L.size = s > 0 ? (size_t)s : 0;
}

/* appserver.log -> .1 -> .2 -> .3 (the oldest goes) */
static void rotate(void)
{
    if (L.f) { fclose(L.f); L.f = NULL; }
    char a[1100], b[1100];
    for (int i = LOG_KEEP; i >= 1; i--)
    {
        snprintf(b, sizeof b, "%s.%d", L.path, i);
        if (i == 1) snprintf(a, sizeof a, "%s", L.path);
        else snprintf(a, sizeof a, "%s.%d", L.path, i - 1);
        if (i == LOG_KEEP) remove(b);
        rename(a, b);
    }
    open_file();
}

static void ensure(void)
{
    if (L.ready) return;
    thread_mutex_init_inline(&L.lock);
    L.min = level_of(getenv("APPSERVER_LOG_LEVEL"), APPLOG_INFO);
    const char* sc = getenv("APPSERVER_LOG_LEAK_SCAN");
    L.scan_on = !(sc && sc[0] == '0');
    if (!L.path[0]) default_path(L.path, sizeof L.path);
    L.ready = 1;
}

void app_log_init(const char* path)
{
    if (path && path[0] && !L.ready) snprintf(L.path, sizeof L.path, "%s", path);
    ensure();
    thread_mutex_lock_inline(&L.lock);
    open_file();
    thread_mutex_unlock_inline(&L.lock);
    app_log(APPLOG_INFO, "log", NULL, NULL, "log at %s (level %s, automatic leak scan %s)", L.f ? L.path : "(console only)",
            LEVEL_TEXT[L.min], L.scan_on ? "on" : "off");
    app_memory_start(L.scan_on);
}

void app_log_memory_watch(void) { ensure(); app_memory_start(L.scan_on); }

void app_log_set_sink(AppLogSink sink, void* user) { ensure(); L.sink_user = user; L.sink = sink; }
void app_log_set_level(AppLogLevel min) { ensure(); L.min = min; }
const char* app_log_path(void) { ensure(); return L.path; }

static Base* base_find(const char* module, const char* session)
{
    if (!session) return NULL;
    for (int i = 0; i < SESSIONS_MAX; i++)
        if (L.base[i].used && !strcmp(L.base[i].name, session) && (!module || !strcmp(L.base[i].module, module))) return &L.base[i];
    return NULL;
}

/* seconds of a monotonic clock: durations (session balance, faults) must not follow wall-clock jumps */
static time_t mono_s(void)
{
#ifdef _WIN32
    return (time_t)(GetTickCount64() / 1000);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (time_t)ts.tv_sec;
#endif
}

static double mb(long long b) { return (double)b / (1024.0 * 1024.0); }

/* With the lock: the memory of a WARN/ERROR line. 1 = the session is above the limit. */
static int portrait(char* mem, size_t cap, const char* module, const char* session)
{
    MemPoolStats s;
    memop_get_stats(&s);
    long long live = (long long)(s.alloc_count - s.free_count);
    int o = snprintf(mem, cap, " | mem live=%lld reserved=%.1fMB", live, mb((long long)s.os_reserved_bytes));
    Base* b = base_find(module, session);
    if (!b) b = base_find(NULL, session);
    if (!b) return 0;
    long long dl = live - (long long)(b->mem.alloc_count - b->mem.free_count);
    long long dr = (long long)s.os_reserved_bytes - (long long)b->mem.os_reserved_bytes;
    snprintf(mem + o, cap - (size_t)o, ", since session start %+lld blocks %+.1fMB (%llds)", dl, mb(dr), (long long)(mono_s() - b->at));
    return app_memory_over(dl, dr, 0);
}

/* msg without the end of line. own = 0: a line of another process, which brings its own numbers. */
static uint64_t write_line(AppLogLevel level, const char* module, const char* session, const char* resource, const char* msg, int own)
{
    char mem[200] = "";
    int want_scan = 0;
    thread_mutex_lock_inline(&L.lock);
    if (L.sink)
    {
        char whole[LINE_MAX];
        if (level >= APPLOG_WARN) want_scan = portrait(mem, sizeof mem, module, session);
        thread_mutex_unlock_inline(&L.lock);
        if (level >= L.min)
        {
            snprintf(whole, sizeof whole, "%s%s", msg, mem);
            L.sink(L.sink_user, level, module, session, resource, whole);
        }
        if (want_scan) app_memory_scan(0, session);
        return 0;
    }
    uint64_t ev = ++L.seq;
    L.per_level[level]++;
    if (level >= APPLOG_WARN && own) want_scan = portrait(mem, sizeof mem, module, session);
    char line[LINE_MAX], when[32];
    now_text(when, sizeof when);
    char who[160] = "";
    int w = 0;
    if (session && session[0]) w += snprintf(who + w, sizeof who - (size_t)w, " s=%s", session);
    if (resource && resource[0]) w += snprintf(who + w, sizeof who - (size_t)w, " r=%s", resource);
    snprintf(line, sizeof line, "%s %s [%s]%s #%llu %s%s", when, LEVEL_TEXT[level], module ? module : "-", who, (unsigned long long)ev, msg, mem);

    snprintf(L.ring[L.ring_next], LINE_MAX, "%s", line);
    L.ring_level[L.ring_next] = (unsigned char)level;
    L.ring_next = (L.ring_next + 1) % RING_LINES;
    if (L.ring_count < RING_LINES) L.ring_count++;

    if (level >= L.min)
    {
        open_file();
        if (L.f)
        {
            int n = fprintf(L.f, "%s\n", line);
            if (n > 0) L.size += (size_t)n;
            fflush(L.f);   /* every line: readable at once, and nothing lost if the process dies */
            if (L.size > LOG_MAX_BYTES) rotate();
        }
        /* whole lines, in order: stdout redirected to a file is buffered and stderr is not, so
         * without the flush the lines of the two came out cut into each other (and late) */
        FILE* con = level >= APPLOG_WARN ? stderr : stdout;
        fprintf(con, "%s\n", line);
        fflush(con);
    }
    thread_mutex_unlock_inline(&L.lock);
    if (want_scan) app_memory_scan(ev, session);
    return ev;
}

static AppLogLevel valid(AppLogLevel level) { return (int)level < 0 || level > APPLOG_ERROR ? APPLOG_ERROR : level; }

uint64_t app_logv(AppLogLevel level, const char* module, const char* session, const char* resource, const char* fmt, va_list ap)
{
    ensure();
    char msg[700];
    vsnprintf(msg, sizeof msg, fmt, ap);
    size_t ml = strlen(msg);
    while (ml && (msg[ml - 1] == '\n' || msg[ml - 1] == '\r')) msg[--ml] = 0;
    return write_line(valid(level), module, session, resource, msg, 1);
}

uint64_t app_log_relay(AppLogLevel level, const char* module, const char* session, const char* resource, const char* text)
{
    ensure();
    return write_line(valid(level), module, session, resource, text, 0);
}

uint64_t app_log(AppLogLevel level, const char* module, const char* session, const char* resource, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    uint64_t ev = app_logv(level, module, session, resource, fmt, ap);
    va_end(ap);
    return ev;
}

/* ------------------------------------------------------------------ sessions */

void app_log_session_begin(const char* module, const char* session)
{
    if (!session || !session[0]) return;
    ensure();
    thread_mutex_lock_inline(&L.lock);
    Base* b = base_find(module, session);
    for (int i = 0; i < SESSIONS_MAX && !b; i++) if (!L.base[i].used) b = &L.base[i];
    if (!b)
    {
        /* full: the oldest baseline goes */
        b = &L.base[0];
        for (int i = 1; i < SESSIONS_MAX; i++) if (L.base[i].at < b->at) b = &L.base[i];
    }
    memset(b, 0, sizeof *b);
    b->used = 1;
    snprintf(b->name, sizeof b->name, "%s", session);
    snprintf(b->module, sizeof b->module, "%s", module ? module : "");
    memop_get_stats(&b->mem);
    b->use = app_memory_use();
    b->at = mono_s();
    thread_mutex_unlock_inline(&L.lock);
}

int app_log_sessions(void)
{
    if (!L.ready) return 0;
    int n = 0;
    thread_mutex_lock_inline(&L.lock);
    for (int i = 0; i < SESSIONS_MAX; i++) n += L.base[i].used;
    thread_mutex_unlock_inline(&L.lock);
    return n;
}

void app_log_session_end(const char* module, const char* session, const AppLogBalance* left)
{
    if (!session || !session[0]) return;
    ensure();
    MemPoolStats s;
    memop_get_stats(&s);
    thread_mutex_lock_inline(&L.lock);
    Base* b = base_find(module, session);
    Base copy;
    int has = b != NULL;
    if (b) { copy = *b; b->used = 0; }
    thread_mutex_unlock_inline(&L.lock);
    AppLogBalance z = { 0, 0, 0, NULL };
    if (!left) left = &z;
    long long dl = 0, dr = 0, secs = 0;
    int over = 0;
    if (has)
    {
        AppMemoryUse now = app_memory_use();
        over = app_memory_over(now.Blocks - copy.use.Blocks, now.Bytes - copy.use.Bytes, app_log_sessions());
        dl = (long long)(s.alloc_count - s.free_count) - (long long)(copy.mem.alloc_count - copy.mem.free_count);
        dr = (long long)s.os_reserved_bytes - (long long)copy.mem.os_reserved_bytes;
        secs = (long long)(mono_s() - copy.at);
    }
    int leftover = left->threads > 0 || left->connections > 0 || left->devices > 0;
    app_log(leftover ? APPLOG_WARN : APPLOG_INFO, module, session, NULL,
            "session closed after %llds: memory %+lld blocks %+.1fMB (process-wide), left: %d thread(s), %d connection(s), %d device(s)%s%s%s",
            secs, dl, mb(dr), left->threads, left->connections, left->devices, left->note ? "; " : "", left->note ? left->note : "",
            over ? "; above the limit, measuring again in a moment" : "");
    if (over) app_memory_recheck(module, session, copy.use);
}

void app_log_shutdown(void)
{
    if (!L.ready) return;
    app_memory_stop();
    thread_mutex_lock_inline(&L.lock);
    if (L.f) { fclose(L.f); L.f = NULL; }
    thread_mutex_unlock_inline(&L.lock);
}

/* ------------------------------------------------------------------ test hooks */

static struct { char name[32]; time_t until; } F[8];

int app_test_hooks(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("APPSERVER_TEST_HOOKS"); v = e && e[0] == '1'; }
    return v;
}

int app_fault(const char* name)
{
    if (!app_test_hooks()) return 0;
    time_t now = mono_s();
    for (int i = 0; i < 8; i++) if (F[i].until > now && !strcmp(F[i].name, name)) return 1;
    return 0;
}

void app_fault_set(const char* name, int seconds)
{
    if (!app_test_hooks() || !name) return;
    int k = 0;
    for (int i = 7; i >= 0; i--) if (F[i].until < mono_s()) k = i;
    for (int i = 0; i < 8; i++) if (!strcmp(F[i].name, name)) { k = i; break; }       /* its own place first */
    snprintf(F[k].name, sizeof F[k].name, "%s", name);
    F[k].until = mono_s() + seconds;
    if (seconds <= 0) app_log(APPLOG_WARN, "test", NULL, name, "fault cleared (test hook)");
    else app_log(APPLOG_WARN, "test", NULL, name, "fault injected for %d s (test hook)", seconds);
}

/* ------------------------------------------------------------------ reading */

static size_t json_str(char* out, size_t cap, const char* s)
{
    size_t o = 0;
    if (o + 1 < cap) out[o++] = '"';
    for (; *s && o + 7 < cap; s++)
    {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; }
        else if (c < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
        else out[o++] = (char)c;
    }
    if (o + 1 < cap) out[o++] = '"';
    out[o] = 0;
    return o;
}

int app_log_tail_json(AppLogLevel min, int max_lines, char* out, size_t cap)
{
    if (!out || cap < 3) return 0;
    ensure();
    size_t o = 0;
    out[o++] = '[';
    thread_mutex_lock_inline(&L.lock);
    int first = (L.ring_next - L.ring_count + RING_LINES) % RING_LINES, n = 0, match = 0;
    for (int i = 0; i < L.ring_count; i++) if (L.ring_level[(first + i) % RING_LINES] >= (unsigned char)min) match++;
    int skip = max_lines > 0 && match > max_lines ? match - max_lines : 0;
    for (int i = 0; i < L.ring_count; i++)
    {
        int k = (first + i) % RING_LINES;
        if (L.ring_level[k] < (unsigned char)min) continue;
        if (skip > 0) { skip--; continue; }
        if (o + strlen(L.ring[k]) * 2 + 8 >= cap) break;
        if (n++) out[o++] = ',';
        o += json_str(out + o, cap - o, L.ring[k]);
    }
    thread_mutex_unlock_inline(&L.lock);
    out[o++] = ']';
    out[o] = 0;
    return (int)o;
}

void app_log_counters(uint64_t per_level[4], uint64_t* scans)
{
    ensure();
    thread_mutex_lock_inline(&L.lock);
    if (per_level) memcpy(per_level, L.per_level, sizeof L.per_level);
    if (scans) *scans = app_memory_scans();
    thread_mutex_unlock_inline(&L.lock);
}
