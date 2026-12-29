//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  appserver-media: the process that does the video and audio work for the server
//  (docs/plano-isolamento-midia.html, step 1.1). The server's supervisor starts it with one end of
//  the channel; it is not meant to be run by hand.
//
//      appserver-media --channel <read> <write> [--test-hooks] [--incidents <folder>]
//
//  It leaves when the server says so (MEDIA_MSG_STOP) or when the channel closes. Its log goes to
//  the server's log through the channel. The work itself is media_jobs, one thread per stream; the
//  thread that reads the channel only hands the messages over and answers the supervisor.
//
//  With --test-hooks, APPSERVERTESTER_CAMERA=raw|h264 replaces the cameras by a simulated one.

#include "../src/ipc/media_supervisor.h"
#include "../src/ipc/media_jobs.h"
#include "../src/ipc/media_dump.h"
#include "../../../test/simulated_camera/test_camera.h"
#include "appserver_log.h"
#include "appserver_memory.h"
#include "mem_leak_watch.h"
#include "codec_plugin.h"
#include "xplatbase.h"
#include "atomics.h"
#include "memory_pool.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static uint32_t my_pid(void) { return (uint32_t)GetCurrentProcessId(); }
#else
#include <unistd.h>
static uint32_t my_pid(void) { return (uint32_t)getpid(); }
#endif

static IpcChannel* g_ch;
static MediaJobs*  g_jobs;
static xatomic_int g_stop;
static xatomic_int g_nest;
static int         g_hooks;

static void log_sink(void* user, AppLogLevel level, const char* module, const char* session, const char* resource, const char* text)
{
    (void)user;
    char b[1100];
    b[0] = (char)level;
    int n = snprintf(b + 1, sizeof b - 1, "%s%c%s%c%s%c%s", module ? module : "media", 0, session ? session : "", 0, resource ? resource : "", 0, text);
    if (n < 0) return;
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    ipc_send(g_ch, MEDIA_MSG_LOG, 0, b, (uint32_t)n + 2);      /* level + text + its zero */
}

static void fault(const char* name)
{
    int over = name[0] == '-';
    if (!strcmp(name + over, "camera-stall") || !strcmp(name + over, "encoder-fail") || !strcmp(name + over, "devices-hang")) { app_fault_set(name + over, over ? 0 : 3600); return; }
    app_log(APPLOG_WARN, "test", NULL, name, "failure provoked (test hook)");
    if (!strcmp(name, "stall") || !strcmp(name, "stall-all")) { media_jobs_stall(g_jobs, name[5] != 0); return; }
    if (!strcmp(name, "nest")) { atomic_set_inline(&g_nest, 1); return; }
    if (!strcmp(name, "leak")) { for (int i = 0; i < 80000; i++) { volatile char* p = (char*)memop_alloc_raw(256); if (p) p[0] = 1; } return; }
    if (!strcmp(name, "hang")) for (;;) xsleep_ms(1000);       /* this thread answers the pings: no more answers */
    /* the line above has to arrive; the writing is another thread's */
    ipc_flush(g_ch, 500);
    if (!strcmp(name, "crash")) { volatile int* volatile p = NULL; *p = 1; }   /* both volatile: gcc drops the write otherwise */
    if (!strcmp(name, "exit")) _exit(3);
}

static void on_message(void* user, int type, uint32_t session, const uint8_t* data, uint32_t size)
{
    (void)user;
    switch (type)
    {
    case MEDIA_MSG_PING:
    {
        MediaPong p;
        memset(&p, 0, sizeof p);
        if (size == sizeof p.Number) memcpy(&p.Number, data, sizeof p.Number);
        MemPoolStats st;
        memop_get_stats(&st);
        p.LiveBlocks = (int64_t)(st.alloc_count - st.free_count);
        p.ReservedBytes = st.os_reserved_bytes;
        p.Instances = app_memory_instances(NULL, 0);
        ipc_send(g_ch, MEDIA_MSG_PONG, 0, &p, sizeof p);
        break;
    }
    case MEDIA_MSG_STOP:
        atomic_set_inline(&g_stop, 1);
        break;
    case MEDIA_MSG_FAULT:
        if (g_hooks && size && data[size - 1] == 0) fault((const char*)data);
        break;
    default:
        media_jobs_handle(g_jobs, type, session, data, size);
        break;
    }
}

static int jobs_send(void* user, int type, uint32_t stream, const void* head, uint32_t head_n, const void* data, uint32_t n, uint32_t pending_max)
{
    (void)user;
    return ipc_send_parts(g_ch, type, stream, head, head_n, data, n, pending_max);
}

/* The scans of this process go to a file of their own: the server's is in the same folder. */
static void own_leak_log(void)
{
#ifdef _WIN32
    char path[1024];
    DWORD n = GetModuleFileNameA(NULL, path, (DWORD)sizeof path - 40);
    char* slash = n && n < sizeof path - 40 ? strrchr(path, '\\') : NULL;
    if (!slash) return;
    strcpy(slash + 1, "mem_leak_watch-media.log");
    mem_leak_watch_set_log_path(path);
#endif
}

static void on_closed(void* user) { (void)user; atomic_set_inline(&g_stop, 1); }

/* Test: this process supervises another one, so that killing this one shows what happens to the
 * media process of a server that was killed. */
static MediaSupervisor* nest(void)
{
    MediaSupervisor* s = media_supervisor_create(NULL);
    for (int i = 0; s && i < 400 && !atomic_get_inline(&g_stop); i++, xsleep_ms(50))
    {
        MediaSupervisorInfo f;
        media_supervisor_info(s, &f);
        if (f.State != MEDIA_PROC_UP) continue;
        uint32_t pid = (uint32_t)f.Pid;
        ipc_send(g_ch, MEDIA_MSG_NESTED, 0, &pid, sizeof pid);
        break;
    }
    return s;
}

int main(int argc, char** argv)
{
    IpcHandle h[2] = { IPC_NONE, IPC_NONE };
    const char* incidents = NULL;
    for (int i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "--channel") && i + 2 < argc)
        {
            h[0] = (IpcHandle)strtoll(argv[i + 1], NULL, 10);
            h[1] = (IpcHandle)strtoll(argv[i + 2], NULL, 10);
            i += 2;
        }
        else if (!strcmp(argv[i], "--test-hooks")) g_hooks = 1;
        else if (!strcmp(argv[i], "--incidents") && i + 1 < argc) incidents = argv[++i];
    }
    if (h[0] == IPC_NONE || h[1] == IPC_NONE)
    {
        fprintf(stderr, "appserver-media is started by the server (see docs/appserver.html)\n");
        return 2;
    }
#ifdef _WIN32
    /* a crash ends the process at once, with no window waiting for someone */
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    SetHandleInformation((HANDLE)h[0], HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation((HANDLE)h[1], HANDLE_FLAG_INHERIT, 0);
#endif
    platform_init();
    /* xplatbase turns a crash into "exit code 1" (and a crash.log in the working folder); here the
     * supervisor has to see what really happened */
    signal(SIGSEGV, SIG_DFL);
    signal(SIGABRT, SIG_DFL);
    media_dump_install(incidents);
    own_leak_log();

    /* a ping that arrives before g_ch is set goes without an answer; the next one gets it */
    g_ch = ipc_open(h, on_message, on_closed, NULL);
    if (!g_ch) return 3;
    app_log_set_sink(log_sink, NULL);
    MediaHello hello;
    memset(&hello, 0, sizeof hello);
    hello.Version = MEDIA_IPC_VERSION;
    hello.Pid = my_pid();
    app_memory_instances(hello.Pool, sizeof hello.Pool);
    ipc_send(g_ch, MEDIA_MSG_HELLO, 0, &hello, sizeof hello);

    test_camera_install(getenv("APPSERVERTESTER_CAMERA"));      /* simulated camera of the tests; nothing without the variable */
    g_jobs = media_jobs_create(jobs_send, NULL);    /* before READY: no work arrives until then */
    if (!g_jobs) return 4;
    media_jobs_balance(g_jobs);
    ipc_send(g_ch, MEDIA_MSG_READY, 0, NULL, 0);
    app_log(APPLOG_INFO, "media", NULL, NULL, "ready");
    app_log_memory_watch();

    MediaSupervisor* nested = NULL;
    for (int i = 0; !atomic_get_inline(&g_stop); i++)
    {
        xsleep_ms(50);
        if (i % 10 == 0) media_jobs_count(g_jobs);      /* frees the ones that ended, and tells their balance */
        if (atomic_get_inline(&g_nest) && !nested) nested = nest();
    }
    media_supervisor_destroy(nested);
    media_jobs_destroy(g_jobs);                     /* publishes the recordings */
    app_log(APPLOG_INFO, "media", NULL, NULL, "leaving");
    app_memory_stop();
    ipc_flush(g_ch, 500);
    app_log_set_sink(NULL, NULL);
    ipc_close(g_ch);
    return 0;
}
