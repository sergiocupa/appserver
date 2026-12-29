//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  One log for the whole server (docs/plano-primeiro-uso-appserver.html, group 9).
//
//  Each line: time, level, module, session, resource, event number and the message:
//      2026-12-07 10:11:12.345 WARN  [direct] s=4 r=camera:0 #812 camera stopped delivering | mem live=81234 reserved=48.0MB, since session start +201 blocks +0.0MB (12s)
//  - goes to "appserver.log" next to the executable (rotated: 8 MB, 3 old files kept) and to
//    the console, and the last lines stay in memory for GET /api/health/log;
//  - WARN and ERROR lines carry the xplatbase pool (memop_get_stats): live blocks and reserved
//    memory now, and the change since the session started (app_log_session_begin). That change
//    is process-wide while other sessions run: it points, it does not prove;
//  - app_log_session_end writes the balance of a session (memory, and what the caller says was
//    left: threads, connections, devices) and warns about what remained. New code that keeps memory
//    for a while (a route, a job) should have a session: it is what tells WHO grew;
//  - memory above the limit (a session, or the process as a whole, with or without sessions) is a WARN
//    and asks for ONE mem_leak_watch scan, whose result, with the place where the suspect blocks were
//    created, goes to this log referring to the event number that triggered it (appserver_memory.h);
//  - the xplatbase instance in use is in the log at the start, and a second one is an ERROR.
//
//  How to read it, module by module: docs/appserver.html, "Diagnostico".
//
//  Environment: APPSERVER_LOG_LEVEL=debug|info|warn|error (console and file; default info),
//               APPSERVER_LOG_FILE=<path> (default: next to the executable),
//               APPSERVER_LOG_LEAK_SCAN=0 turns the automatic scan off.

#ifndef APPSERVER_LOG_H
#define APPSERVER_LOG_H

#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum AppLogLevel
{
    APPLOG_DEBUG = 0,
    APPLOG_INFO,
    APPLOG_WARN,
    APPLOG_ERROR
} AppLogLevel;

typedef struct AppLogBalance
{
    int threads;        /* still running when the session ended (should be 0) */
    int connections;    /* still open */
    int devices;        /* still held (camera, encoder) */
    const char* note;   /* free text (may be NULL) */
} AppLogBalance;

/* Optional: the log opens by itself on the first line. path NULL = default. */
void     app_log_init(const char* path);
void     app_log_shutdown(void);
void     app_log_set_level(AppLogLevel min);

/* One line. module: short name ("direct"); session and resource may be NULL. Returns the event
 * number (to refer to it elsewhere: an API answer, another line). */
uint64_t app_log(AppLogLevel level, const char* module, const char* session, const char* resource, const char* fmt, ...);
uint64_t app_logv(AppLogLevel level, const char* module, const char* session, const char* resource, const char* fmt, va_list ap);

#define LOG_DEBUG(mod, ...)  app_log(APPLOG_DEBUG, mod, NULL, NULL, __VA_ARGS__)
#define LOG_INFO(mod, ...)   app_log(APPLOG_INFO,  mod, NULL, NULL, __VA_ARGS__)
#define LOG_WARN(mod, ...)   app_log(APPLOG_WARN,  mod, NULL, NULL, __VA_ARGS__)
#define LOG_ERROR(mod, ...)  app_log(APPLOG_ERROR, mod, NULL, NULL, __VA_ARGS__)
/* with session and resource */
#define LOG_S(lvl, mod, sess, res, ...) app_log(lvl, mod, sess, res, __VA_ARGS__)

/* Memory baseline of a session (its name, any text up to 47 chars). Up to 256 at a time. */
void     app_log_session_begin(const char* module, const char* session);
/* Balance at the end (writes INFO, or WARN when something remained); forgets the baseline. */
void     app_log_session_end(const char* module, const char* session, const AppLogBalance* left);

/* Sessions open now (begin without end). */
int      app_log_sessions(void);

/* The media process has no log file of its own: with a sink, every line (at or above the level) goes
 * to it instead of the file and the console, and the server writes it. NULL = back to the file. */
typedef void (*AppLogSink)(void* user, AppLogLevel level, const char* module, const char* session, const char* resource, const char* text);
void     app_log_set_sink(AppLogSink sink, void* user);
/* A line that came from a sink of another process: written as it is, without the memory of this one. */
uint64_t app_log_relay(AppLogLevel level, const char* module, const char* session, const char* resource, const char* text);
/* With a sink there is no app_log_init: starts what the log says about memory by itself. */
void     app_log_memory_watch(void);

/* The last lines in memory, oldest first, at or above 'min', as a JSON array of strings, into out
 * (NUL-terminated). Returns the length. */
int      app_log_tail_json(AppLogLevel min, int max_lines, char* out, size_t cap);
/* Counters since start: lines per level, scans run. */
void     app_log_counters(uint64_t per_level[4], uint64_t* scans);
const char* app_log_path(void);

/* Test hooks (only with APPSERVER_TEST_HOOKS=1; otherwise always 0 / ignored): a named fault is
 * active for some seconds. Used: "camera-stall" (no camera frame), "encoder-fail" (each encode
 * fails), "disk-full" (the library's disk looks full: disk_guard), "media-crash", "media-hang" and "media-exit"
 * (the media process fails that way, once: media_supervisor), "media-leak" (it leaves 80,000 blocks behind). Set by POST /api/health/fault/<name>/<seconds>. */
int      app_fault(const char* name);
void     app_fault_set(const char* name, int seconds);
int      app_test_hooks(void);

#ifdef __cplusplus
}
#endif

#endif /* APPSERVER_LOG_H */
