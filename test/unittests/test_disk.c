//  Disk: free space, the upload temporaries a crash leaves behind, the body refused before it is
//  written, and the library's disk guard (minimum free space and size limit).

#include "tests.h"
#include "../../Core/HttpServer/include/appserver.h"
#include "../../Core/HttpServer/src/http/http_parser.h"
#include "../../Core/HttpServer/src/utils/xpb_compat.h"
#include "media/disk_guard.h"
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <sys/utime.h>
static long disk_pid(void) { return (long)GetCurrentProcessId(); }
static long alive_other(void) { return 4; }     /* System: always there, and not ours to open */
static void disk_temp(char* out, int cap, const char* tag)
{
    char t[MAX_PATH]; GetTempPathA(MAX_PATH, t);
    snprintf(out, cap, "%sappsrv_disk_%s_%lu_%llu", t, tag, (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
}
#define set_time _utime
typedef struct _utimbuf disk_utimbuf;
#else
#include <unistd.h>
#include <utime.h>
static long disk_pid(void) { return (long)getpid(); }
static long alive_other(void) { return 1; }     /* init: always there */
static void disk_temp(char* out, int cap, const char* tag)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    snprintf(out, cap, "/tmp/appsrv_disk_%s_%ld_%ld", tag, (long)getpid(), (long)ts.tv_nsec);
}
#define set_time utime
typedef struct utimbuf disk_utimbuf;
#endif

static int write_file(const char* dir, const char* name, int bytes, long long age_s)
{
    char p[1200];
    gw_path_join(p, sizeof p, dir, name);
    FILE* f = fopen(p, "wb");
    if (!f) return 0;
    char block[4096]; memset(block, 'x', sizeof block);
    for (int left = bytes; left > 0; left -= (int)sizeof block) fwrite(block, 1, left < (int)sizeof block ? (size_t)left : sizeof block, f);
    fclose(f);
    if (age_s > 0)
    {
        disk_utimbuf u; u.actime = u.modtime = (time_t)(time(NULL) - age_s);
        set_time(p, &u);
    }
    return 1;
}

static int has(const char* dir, const char* name)
{
    char p[1200];
    gw_path_join(p, sizeof p, dir, name);
    return gw_file_exists(p) || gw_dir_exists(p);
}

// ---- Disk.SpaceOfAFolder ---------------------------------------------------------------------
void test_disk_space(TestResult* r)
{
    t_start(r);
    char dir[700];
    disk_temp(dir, sizeof dir, "space");
    T_ASSERT(r, gw_mkdir_p(dir), "could not create %s", dir);
    int64 fr = -2, total = -2;
    T_ASSERT(r, app_disk_space(dir, &fr, &total), "no answer for an existing folder");
    T_ASSERT(r, fr > 0 && total >= fr, "free %lld of %lld bytes", (long long)fr, (long long)total);
    char missing[800];
    snprintf(missing, sizeof missing, "%s/does/not/exist", dir);
    T_ASSERT(r, !app_disk_space(missing, &fr, &total) && fr == -1 && total == -1, "a missing path should give false and -1");
    gw_rmtree(dir);
}

// ---- Disk.OrphanTemporariesRemoved -----------------------------------------------------------
// A server that dies in the middle of an upload leaves appsrv_<pid>_<n>.body behind; the next
// server removes those of processes that no longer exist, and only those.
void test_disk_orphan_temporaries(TestResult* r)
{
    t_start(r);
    char dir[700], dead[64], mine[64], alive[64];
    disk_temp(dir, sizeof dir, "temp");
    T_ASSERT(r, gw_mkdir_p(dir), "could not create %s", dir);
    snprintf(dead, sizeof dead, "appsrv_%ld_7.body", 2147480000L);
    snprintf(mine, sizeof mine, "appsrv_%ld_7.body", disk_pid());
    snprintf(alive, sizeof alive, "appsrv_%ld_7.body", alive_other());
    T_ASSERT(r, write_file(dir, dead, 300000, 0) && write_file(dir, mine, 10, 0) && write_file(dir, alive, 10, 0)
                && write_file(dir, "appsrv_x_1.body", 10, 0) && write_file(dir, "notes.txt", 10, 0), "could not write the files");

    AppServerConfig c = appserver_config_default();
    c.Port = 0; c.Prefix = "api"; c.LogRequests = false; c.TempDir = dir;
    FunctionBindList* routes = bind_list_create();
    AppServerInfo* s = appserver_create(&c, routes);
    T_ASSERT(r, s, "the server did not start");
    appserver_destroy(s);
    bind_list_release(routes);

    T_ASSERT(r, !has(dir, dead), "the temporary of a process that no longer exists stayed");
    T_ASSERT(r, has(dir, mine), "this process's own temporary was removed");
    T_ASSERT(r, has(dir, alive), "the temporary of a live process was removed");
    T_ASSERT(r, has(dir, "appsrv_x_1.body") && has(dir, "notes.txt"), "a file that is not an upload temporary was removed");
    gw_rmtree(dir);
}

// ---- Disk.BodyRefusedWithoutSpace ------------------------------------------------------------
static HttpStatusCode g_disk_error;
static int g_disk_messages;
static void disk_on_msg(void* ctx, Message* m) { (void)ctx; g_disk_messages++; message_release(m); }
static void disk_on_err(void* ctx, HttpStatusCode st) { (void)ctx; g_disk_error = st; }

void test_disk_body_refused(TestResult* r)
{
    t_start(r);
    char dir[700];
    disk_temp(dir, sizeof dir, "body");
    T_ASSERT(r, gw_mkdir_p(dir), "could not create %s", dir);
    int64 fr = 0;
    T_ASSERT(r, app_disk_space(dir, &fr, 0) && fr > 0, "no free space reading");
    HttpParserLimits l;
    memset(&l, 0, sizeof l);
    l.MaxHeaderBytes = 64 * 1024; l.MaxBodyBytes = (int64)1 << 60; l.BodyToDiskBytes = 1024; l.TempDir = dir;
    g_disk_error = (HttpStatusCode)0; g_disk_messages = 0;
    HttpParser* p = http_parser_create(&l, disk_on_msg, disk_on_err, 0);
    char req[300];
    long long cl = (long long)fr + (128LL << 20);   /* more than is free */
    int n = snprintf(req, sizeof req, "POST /api/up HTTP/1.1\r\nHost: a\r\nContent-Length: %lld\r\n\r\nabc", cl);
    http_parser_feed(p, (const byte*)req, n);
    http_parser_destroy(p);
    T_ASSERT(r, g_disk_error == HTTP_STATUS_INSUFFICIENT_STORAGE, "a body larger than the free space: status %d, expected 507", (int)g_disk_error);
    int files = 0;
    char probe[800];
    snprintf(probe, sizeof probe, "%s/appsrv_%ld_1.body", dir, disk_pid());
    files = gw_file_exists(probe);
    T_ASSERT(r, !files && g_disk_messages == 0, "the body was started on disk anyway");
    gw_rmtree(dir);
}

// ---- Disk.GuardMinimumFree -------------------------------------------------------------------
void test_disk_guard_minimum(TestResult* r)
{
    t_start(r);
    char dir[700], msg[300];
    disk_temp(dir, sizeof dir, "min");
    T_ASSERT(r, gw_mkdir_p(dir), "could not create %s", dir);
    disk_guard_start(dir, 0, 0);
    T_ASSERT(r, !disk_guard_refuses(msg, sizeof msg) && !disk_guard_critical(), "no minimum: nothing should be refused");
    disk_guard_start(dir, 1LL << 40, 0);              /* a minimum no disk has */
    msg[0] = 0;
    T_ASSERT(r, disk_guard_refuses(msg, sizeof msg), "below the minimum: new work should be refused");
    T_ASSERT(r, strstr(msg, "almost full") != NULL, "the message for the person is missing: '%s'", msg);
    T_ASSERT(r, disk_guard_critical(), "below half the minimum: the recordings should close");
    DiskGuardState s;
    disk_guard_state(&s);
    T_ASSERT(r, s.Low && s.Critical && s.FreeBytes > 0 && s.TotalBytes >= s.FreeBytes, "state: low %d critical %d free %lld", s.Low, s.Critical, s.FreeBytes);
    disk_guard_start(dir, 1, 0);                      /* back to a minimum every disk has */
    T_ASSERT(r, !disk_guard_refuses(msg, sizeof msg) && !disk_guard_critical(), "the guard did not leave the low state");
    disk_guard_stop();
    gw_rmtree(dir);
}

// ---- Disk.LibraryLimit -----------------------------------------------------------------------
// Over the limit, the folders used least recently go; one in use and one written now stay.
void test_disk_library_limit(TestResult* r)
{
    t_start(r);
    char dir[700], sub[800];
    disk_temp(dir, sizeof dir, "lib");
    const char* names[4] = { "old-busy", "old", "middle", "recent" };
    long long ages[4] = { 4 * 86400, 3 * 86400, 2 * 86400, 0 };
    for (int i = 0; i < 4; i++)
    {
        gw_path_join(sub, sizeof sub, dir, names[i]);
        T_ASSERT(r, gw_mkdir_p(sub) && write_file(sub, "segment.m4s", 600 * 1024, ages[i]), "could not write %s", names[i]);
    }
    disk_guard_start(dir, 0, 0);
    DiskGuardState s;
    disk_guard_state(&s);
    T_ASSERT(r, s.LibraryBytes >= 4 * 600 * 1024 && s.Removed == 0, "without a limit nothing goes (library %lld, removed %d)", s.LibraryBytes, s.Removed);

    disk_guard_busy("old-busy", 1);
    disk_guard_start(dir, 0, 1);                       /* 1 MB: 2.4 MB do not fit */
    disk_guard_state(&s);
    T_ASSERT(r, has(dir, "old-busy"), "a folder in use was deleted");
    T_ASSERT(r, !has(dir, "old") && !has(dir, "middle"), "the least recently used folders stayed (old %d, middle %d)", has(dir, "old"), has(dir, "middle"));
    T_ASSERT(r, has(dir, "recent"), "a folder written now was deleted");
    T_ASSERT(r, s.Removed == 2 && s.LibraryBytes >= 2 * 600 * 1024 && s.LibraryBytes < 3 * 600 * 1024, "removed %d, library %lld", s.Removed, s.LibraryBytes);

    disk_guard_busy("old-busy", 0);
    disk_guard_check_now();
    T_ASSERT(r, !has(dir, "old-busy") && has(dir, "recent"), "released, the old folder should go and the recent one stay");
    disk_guard_stop();
    gw_rmtree(dir);
}
