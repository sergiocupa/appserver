//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Supervisor of the media process (see media_supervisor.h).

#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif
#include "media_supervisor.h"
#include "media_dump.h"
#include "appserver_log.h"
#include "gw_path.h"
#include "xplatbase.h"
#include "atomics.h"
#include "memory_pool.h"
#include "thread_handler.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#define MEDIA_EXE "appserver-media.exe"
#else
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define MEDIA_EXE "appserver-media"
#endif

#define TICK_MS      50
#define DUMP_MS      1500      /* for a stuck process to say where it is (Linux) */
#define KILL_WAIT_MS 5000      /* for the system to finish ending it (a driver may hold it) */

typedef struct Proc
{
#ifdef _WIN32
    HANDLE h, job;
#else
    int    reaped;             /* waitpid already gave the status */
    int    status;
#endif
    long   pid;
} Proc;

#define FAULTS_ALL 8                    /* test hooks: see FAULTS */

struct MediaSupervisor
{
    MediaSupervisorConfig cfg;
    char                  exe[1024];
    xmutex_t              lock;                 /* everything below */
    MediaSupervisorInfo   info;
    IpcChannel*           ch;
    int                   hello, ready, bad_version;
    xatomic_int           closed;               /* the process closed its end and everything was read */
    int64_t               last_pong, up_at;
    Proc                  proc;                 /* only the supervisor's thread */
    uint64_t              pings;
    char                  end_why[160];         /* media_supervisor_restart */
    int                   fault_on[FAULTS_ALL];          /* what the process was told of each test hook */
    xatomic_int           stop;
    Thread*               thr;
};

static int64_t now_ms(void)
{
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
#endif
}

static int default_exe(char* out, size_t cap)
{
    char me[1000] = "";
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, me, (DWORD)sizeof me);
    if (n == 0 || n >= sizeof me) return 0;
#else
    ssize_t n = readlink("/proc/self/exe", me, sizeof me - 1);
    if (n <= 0) return 0;
    me[n] = '\0';
#endif
    char* a = strrchr(me, '/'), * b = strrchr(me, '\\');
    if (b > a) a = b;
    if (!a) return 0;
    a[1] = '\0';
    return snprintf(out, cap, "%s" MEDIA_EXE, me) < (int)cap;
}

// ---- process -----------------------------------------------------------------------------------

#ifdef _WIN32

static int proc_start(MediaSupervisor* s, IpcHandle child[2], char* err, size_t cap)
{
    Proc* p = &s->proc;
    memset(p, 0, sizeof *p);
    HANDLE inherit[2] = { (HANDLE)child[0], (HANDLE)child[1] };
    char cmd[2600];
    const char* dir = media_incidents_dir(s->cfg.Incidents);
    snprintf(cmd, sizeof cmd, "\"%s\" --channel %lld %lld%s%s%s%s", s->exe, (long long)child[0], (long long)child[1],
             s->cfg.TestHooks ? " --test-hooks" : "", dir[0] ? " --incidents \"" : "", dir, dir[0] ? "\"" : "");

    /* The job ends the process when its last handle closes, that is, when the server ends in any way */
    p->job = CreateJobObjectA(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!p->job || !SetInformationJobObject(p->job, JobObjectExtendedLimitInformation, &li, sizeof li))
    {
        snprintf(err, cap, "job object: error %lu", GetLastError());
        if (p->job) CloseHandle(p->job);
        p->job = NULL;
        return 0;
    }

    /* Only the two ends of the channel are inherited: the server's sockets and files stay out
     * (a listening socket held by the media process would keep the port taken after the server). */
    char attr[256];
    SIZE_T need = sizeof attr;
    STARTUPINFOEXA si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attr;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    int ok = 0;
    if (InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &need))
    {
        SetHandleInformation(inherit[0], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        SetHandleInformation(inherit[1], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        /* no console window, and no Ctrl+C of the server's console: the server tells it when to leave */
        ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, NULL, NULL)
          && CreateProcessA(s->exe, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                            NULL, NULL, &si.StartupInfo, &pi);
        if (!ok) snprintf(err, cap, "could not start %s: error %lu", s->exe, GetLastError());
        DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    else snprintf(err, cap, "attribute list: error %lu", GetLastError());
    if (ok && !AssignProcessToJobObject(p->job, pi.hProcess))
    {
        snprintf(err, cap, "job object: error %lu", GetLastError());
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        ok = 0;
    }
    if (!ok)
    {
        CloseHandle(p->job);
        p->job = NULL;
        return 0;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p->h = pi.hProcess;
    p->pid = (long)pi.dwProcessId;
    return 1;
}

static void* proc_handle(Proc* p) { return p->h; }
static uint64_t proc_rss(Proc* p)
{
    PROCESS_MEMORY_COUNTERS m;
    return p->h && GetProcessMemoryInfo(p->h, &m, sizeof m) ? (uint64_t)m.WorkingSetSize : 0;
}
static int proc_exited(Proc* p) { return !p->h || WaitForSingleObject(p->h, 0) == WAIT_OBJECT_0; }
static void proc_kill(Proc* p) { if (p->h) TerminateProcess(p->h, 0xDEAD); }

static void proc_cause(Proc* p, char* out, size_t cap)
{
    DWORD code = 0;
    GetExitCodeProcess(p->h, &code);
    if (code >= 0xC0000000u)
        snprintf(out, cap, "crashed (0x%08lX%s)", code, code == 0xC0000005u ? ", access violation" : code == 0xC00000FDu ? ", stack overflow"
                 : code == 0xC0000374u ? ", heap corruption" : code == 0xC0000409u ? ", abort" : "");
    else snprintf(out, cap, "exited on its own (code %lu)", code);
}

static void proc_forget(Proc* p)
{
    if (p->h) CloseHandle(p->h);
    if (p->job) CloseHandle(p->job);
    memset(p, 0, sizeof *p);
}

#else

/* Runs in the child between fork and exec: only calls that are safe there. */
static void child_run(const char* exe, char* const argv[], int fd, pid_t parent)
{
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent) _exit(127);         /* the server ended before the line above */
    setpgid(0, 0);                               /* Ctrl+C on the terminal is the server's */
    sigset_t none;
    sigemptyset(&none);
    sigprocmask(SIG_SETMASK, &none, NULL);
    if (fd != 3) { if (dup2(fd, 3) < 0) _exit(127); }
    else fcntl(3, F_SETFD, 0);
    /* the server's sockets and files stay out: a listening socket held here would keep the port taken */
    int closed = 0;
#ifdef SYS_close_range
    closed = syscall(SYS_close_range, 4u, ~0u, 0u) == 0;
#endif
    if (!closed) for (int i = 4; i < 65536; i++) close(i);
    execv(exe, argv);
    _exit(127);
}

static int proc_start(MediaSupervisor* s, IpcHandle child[2], char* err, size_t cap)
{
    Proc* p = &s->proc;
    memset(p, 0, sizeof *p);
    char* argv[8];
    int n = 0;
    argv[n++] = s->exe;
    argv[n++] = (char*)"--channel";
    argv[n++] = (char*)"3";
    argv[n++] = (char*)"3";
    if (s->cfg.TestHooks) argv[n++] = (char*)"--test-hooks";
    if (media_incidents_dir(s->cfg.Incidents)[0]) { argv[n++] = (char*)"--incidents"; argv[n++] = (char*)media_incidents_dir(s->cfg.Incidents); }
    argv[n] = NULL;
    /* PR_SET_PDEATHSIG follows the THREAD that forked: always the supervisor's, which only ends
     * after the process did */
    pid_t me = getpid();
    pid_t pid = fork();
    if (pid == 0) child_run(s->exe, argv, (int)child[0], me);
    if (pid < 0) { snprintf(err, cap, "fork: %s", strerror(errno)); return 0; }
    p->pid = (long)pid;
    return 1;
}

static void* proc_handle(Proc* p) { (void)p; return NULL; }
static uint64_t proc_rss(Proc* p)
{
    char path[64];
    unsigned long long all = 0, rss = 0;
    snprintf(path, sizeof path, "/proc/%ld/statm", p->pid);
    FILE* f = fopen(path, "r");
    if (f) { if (fscanf(f, "%llu %llu", &all, &rss) != 2) rss = 0; fclose(f); }
    return (uint64_t)rss * (uint64_t)sysconf(_SC_PAGESIZE);
}
static int proc_exited(Proc* p)
{
    if (p->pid <= 0 || p->reaped) return 1;
    pid_t r = waitpid((pid_t)p->pid, &p->status, WNOHANG);
    if (r == 0 || (r < 0 && errno == EINTR)) return 0;
    if (r < 0) p->status = -1;                   /* someone else collected it: ended, cause unknown */
    p->reaped = 1;
    return 1;
}

static void proc_kill(Proc* p) { if (p->pid > 0 && !p->reaped) kill((pid_t)p->pid, SIGKILL); }

static void proc_cause(Proc* p, char* out, size_t cap)
{
    if (p->status == -1) snprintf(out, cap, "ended (cause unknown)");
    else if (WIFSIGNALED(p->status)) snprintf(out, cap, "crashed (signal %d, %s)", WTERMSIG(p->status), strsignal(WTERMSIG(p->status)));
    else if (WIFEXITED(p->status) && WEXITSTATUS(p->status) == 127) snprintf(out, cap, "could not run");
    else snprintf(out, cap, "exited on its own (code %d)", WIFEXITED(p->status) ? WEXITSTATUS(p->status) : -1);
}

static void proc_forget(Proc* p) { memset(p, 0, sizeof *p); }

#endif

static int proc_wait(Proc* p, int ms)
{
    for (int64_t end = now_ms() + ms; !proc_exited(p); xsleep_ms(5))
        if (now_ms() >= end) return 0;
    return 1;
}

// ---- messages ----------------------------------------------------------------------------------

static void on_log(MediaSupervisor* s, const uint8_t* d, uint32_t n)
{
    /* level, module\0 session\0 resource\0 text\0 */
    if (n < 5 || d[n - 1] != 0) return;
    const char* part[4];
    uint32_t at = 1;
    for (int i = 0; i < 4; i++)
    {
        if (at >= n) return;
        part[i] = (const char*)d + at;
        at += (uint32_t)strlen(part[i]) + 1;
    }
    thread_mutex_lock_inline(&s->lock);
    long pid = s->info.Pid;
    thread_mutex_unlock_inline(&s->lock);
    media_incidents_line(s->cfg.Incidents, d[0], part[0], part[1], part[3]);
    char text[1100];
    snprintf(text, sizeof text, "[media pid=%ld] %s", pid, part[3]);
    app_log_relay((AppLogLevel)d[0], part[0], part[1][0] ? part[1] : NULL, part[2][0] ? part[2] : NULL, text);
}

static void on_message(void* user, int type, uint32_t session, const uint8_t* d, uint32_t n)
{
    MediaSupervisor* s = (MediaSupervisor*)user;
    switch (type)
    {
    case MEDIA_MSG_HELLO:
    {
        MediaHello h;
        memset(&h, 0, sizeof h);
        if (n == sizeof h) memcpy(&h, d, sizeof h);
        thread_mutex_lock_inline(&s->lock);
        s->hello = 1;
        s->last_pong = now_ms();
        s->bad_version = h.Version != MEDIA_IPC_VERSION;
        h.Pool[sizeof h.Pool - 1] = '\0';
        memcpy(s->info.Pool, h.Pool, sizeof h.Pool);
        s->info.Instances = h.Pool[0] != '\0';
        thread_mutex_unlock_inline(&s->lock);
        break;
    }
    case MEDIA_MSG_READY:
        thread_mutex_lock_inline(&s->lock);
        s->ready = s->hello;
        thread_mutex_unlock_inline(&s->lock);
        break;
    case MEDIA_MSG_PONG:
    {
        MediaPong p;
        if (n != sizeof p) break;
        memcpy(&p, d, sizeof p);
        thread_mutex_lock_inline(&s->lock);
        s->last_pong = now_ms();
        s->info.LiveBlocks = p.LiveBlocks;
        s->info.ReservedBytes = p.ReservedBytes;
        s->info.Instances = p.Instances;
        thread_mutex_unlock_inline(&s->lock);
        break;
    }
    case MEDIA_MSG_LOG:
        on_log(s, d, n);
        break;
    default:
        if (s->cfg.OnMessage) s->cfg.OnMessage(s->cfg.User, type, session, d, n);
    }
}

static void on_closed(void* user) { atomic_set_inline(&((MediaSupervisor*)user)->closed, 1); }

// ---- supervision -------------------------------------------------------------------------------

static void set_state(MediaSupervisor* s, MediaProcState st)
{
    thread_mutex_lock_inline(&s->lock);
    s->info.State = st;
    thread_mutex_unlock_inline(&s->lock);
}

/* sleeps up to ms, leaving early when asked to stop */
static void nap(MediaSupervisor* s, int ms)
{
    for (int64_t end = now_ms() + ms; !atomic_get_inline(&s->stop) && now_ms() < end; ) xsleep_ms(ms < TICK_MS ? ms : TICK_MS);
}

static IpcChannel* take_channel(MediaSupervisor* s)
{
    thread_mutex_lock_inline(&s->lock);
    IpcChannel* c = s->ch;
    s->ch = NULL;
    thread_mutex_unlock_inline(&s->lock);
    return c;
}

/* The test hooks of POST /api/health/fault/<name>/<s>. The first FAULTS_ONCE happen once; the others
 * last, and the process is told when they begin and when they are over. */
#define FAULTS_ONCE 5
static const char* const FAULTS[FAULTS_ALL] = { "media-crash", "media-hang", "media-exit", "media-stall", "media-leak", "camera-stall", "encoder-fail", "devices-hang" };
static void forward_faults(MediaSupervisor* s)
{
    if (!s->cfg.TestHooks || !app_test_hooks()) return;
    for (int i = 0; i < FAULTS_ALL; i++)
    {
        int on = app_fault(FAULTS[i]);
        if (on == s->fault_on[i]) continue;
        s->fault_on[i] = on;
        if (!on && i < FAULTS_ONCE) continue;
        char t[40];
        int n = snprintf(t, sizeof t, "%s%s", on ? "" : "-", FAULTS[i] + (i < FAULTS_ONCE ? 6 : 0));
        media_supervisor_send(s, MEDIA_MSG_FAULT, 0, t, (uint32_t)n + 1);
    }
}

/* One life of the process, from the start to the end. 'cause' says how it ended; 'was_up' if it got
 * ready. Returns 1 when it was a hang. */
static int one_life(MediaSupervisor* s, char* cause, size_t cap, int* was_up, long* pid)
{
    *was_up = 0;
    *pid = 0;
    cause[0] = '\0';
    IpcHandle mine[2], child[2];
    if (!ipc_pair(mine, child)) { snprintf(cause, cap, "could not create the channel"); return 0; }

    thread_mutex_lock_inline(&s->lock);
    s->hello = s->ready = s->bad_version = 0;
    s->end_why[0] = '\0';
    for (int i = FAULTS_ONCE; i < FAULTS_ALL; i++) s->fault_on[i] = 0;     /* a new process does not know of them */
    s->info.State = MEDIA_PROC_STARTING;
    s->info.LiveBlocks = 0;
    s->info.ReservedBytes = s->info.RssBytes = 0;
    int generation = ++s->info.Generation;
    thread_mutex_unlock_inline(&s->lock);

    atomic_set_inline(&s->closed, 0);
    int64_t started = now_ms();
    if (!proc_start(s, child, cause, cap))
    {
        ipc_handles_close(mine);
        ipc_handles_close(child);
        return 0;
    }
    ipc_handles_close(child);                      /* the process has its own copy: its end closes the channel */
    thread_mutex_lock_inline(&s->lock);
    s->info.Pid = *pid = s->proc.pid;
    thread_mutex_unlock_inline(&s->lock);
    IpcChannel* ch = ipc_open(mine, on_message, on_closed, s);
    thread_mutex_lock_inline(&s->lock);
    s->ch = ch;
    s->last_pong = now_ms();
    thread_mutex_unlock_inline(&s->lock);
    if (!ch) snprintf(cause, cap, "could not open the channel");

    int hang = 0;
    int64_t next_ping = 0, last_tick = now_ms();
    while (!cause[0] && !atomic_get_inline(&s->stop))
    {
        if (proc_exited(&s->proc)) { proc_cause(&s->proc, cause, cap); break; }
        int64_t t = now_ms();
        thread_mutex_lock_inline(&s->lock);
        /* The machine slept or froze (this very thread was late): the silence proves nothing yet */
        if (t - last_tick > s->cfg.HangMs / 2) s->last_pong = t;
        int hello = s->hello, ready = s->ready, bad = s->bad_version;
        int64_t quiet = t - s->last_pong;
        if (s->end_why[0]) { hang = 1; snprintf(cause, cap, "%s", s->end_why); }
        thread_mutex_unlock_inline(&s->lock);
        last_tick = t;

        if (cause[0]) break;
        if (bad) { snprintf(cause, cap, "is from another version of the server"); break; }
        if (hello && quiet > s->cfg.HangMs) { hang = 1; snprintf(cause, cap, "stopped answering for %.1f s", (double)quiet / 1000.0); break; }
        if (!ready && t - started > s->cfg.StartMs) { hang = 1; snprintf(cause, cap, "was not ready after %.1f s", (double)(t - started) / 1000.0); break; }
        if (ready && !*was_up)
        {
            *was_up = 1;
            thread_mutex_lock_inline(&s->lock);
            s->info.State = MEDIA_PROC_UP;
            s->up_at = t;
            thread_mutex_unlock_inline(&s->lock);
            media_incidents_up(s->cfg.Incidents);
            app_log(APPLOG_INFO, "media", NULL, NULL, "media process up (pid %ld, start %d, %lld ms)\n", s->proc.pid, generation, (long long)(t - started));
            if (s->cfg.OnState) s->cfg.OnState(s->cfg.User, 1, generation);
        }
        if (t >= next_ping)
        {
            uint64_t number = ++s->pings;
            ipc_send(ch, MEDIA_MSG_PING, 0, &number, sizeof number);
            next_ping = t + s->cfg.HeartbeatMs;
            uint64_t rss = proc_rss(&s->proc);
            thread_mutex_lock_inline(&s->lock);
            s->info.RssBytes = rss;
            thread_mutex_unlock_inline(&s->lock);
        }
        if (*was_up)
        {
            forward_faults(s);
            if (s->cfg.OnTick) s->cfg.OnTick(s->cfg.User);
            media_incidents_flush(s->cfg.Incidents);
        }
        nap(s, TICK_MS);
    }

    if (!cause[0] && ch)                            /* asked to stop */
    {
        ipc_send(ch, MEDIA_MSG_STOP, 0, NULL, 0);
        if (!proc_wait(&s->proc, s->cfg.StopMs))
            app_log(APPLOG_WARN, "media", NULL, NULL, "media process %ld did not leave in %d ms: ended\n", s->proc.pid, s->cfg.StopMs);
    }
    if (hang) media_supervisor_dump(s);             /* where it is stuck: after this it is gone */
    if (!proc_exited(&s->proc))
    {
        proc_kill(&s->proc);
        if (!proc_wait(&s->proc, KILL_WAIT_MS))
            app_log(APPLOG_ERROR, "media", NULL, NULL, "media process %ld was ended but the system still holds it (a driver?)\n", s->proc.pid);
    }
    /* the last lines of its log may still be in the channel: the other end is closed now, so the
     * reader gets to the end by itself */
    for (int i = 0; ch && i < 100 && !atomic_get_inline(&s->closed); i++) xsleep_ms(5);
    ipc_close(take_channel(s));
    proc_forget(&s->proc);
    thread_mutex_lock_inline(&s->lock);
    s->info.Pid = 0;
    thread_mutex_unlock_inline(&s->lock);
    return hang;
}

static xthread_result_t WINAPI supervisor_loop(void* arg)
{
    MediaSupervisor* s = (MediaSupervisor*)arg;
    int wait = s->cfg.BackoffFirstMs, never = 0;
    while (!atomic_get_inline(&s->stop))
    {
        char cause[160];
        int was_up = 0;
        long pid = 0;
        int64_t began = now_ms();
        int hang = one_life(s, cause, sizeof cause, &was_up, &pid);
        if (!cause[0]) break;                       /* stopped by the server */

        int64_t lived = now_ms() - began;
        if (was_up && lived >= s->cfg.StableMs) wait = s->cfg.BackoffFirstMs;
        thread_mutex_lock_inline(&s->lock);
        s->info.State = MEDIA_PROC_WAITING;
        s->info.Failures++;
        s->info.Hangs += hang;
        s->info.BackoffMs = wait;
        snprintf(s->info.LastCause, sizeof s->info.LastCause, "%s", cause);
        int failures = s->info.Failures, generation = s->info.Generation, instances = s->info.Instances;
        char pool[sizeof s->info.Pool];
        memcpy(pool, s->info.Pool, sizeof pool);
        thread_mutex_unlock_inline(&s->lock);
        /* one that does not even start would fill the folder with the same incident and push out the others */
        char id[32] = "";
        if (was_up || !never)
        {
            MediaIncidentCause c = { hang ? "hang" : !strncmp(cause, "crashed", 7) ? "crash" : "exit", cause, pid, generation, failures, wait, (double)lived / 1000.0, pool, instances };
            media_incident_begin(s->cfg.Incidents, &c, id);
        }
        never = !was_up;
        app_log(APPLOG_ERROR, "media", NULL, NULL, "media process %s after %.1f s (failure %d); starting again in %d ms%s%s\n",
                cause, (double)lived / 1000.0, failures, wait, id[0] ? "; incident " : "", id);
        if (was_up && s->cfg.OnState) s->cfg.OnState(s->cfg.User, 0, generation);
        media_incidents_flush(s->cfg.Incidents);
        nap(s, wait);
        wait = wait > s->cfg.BackoffMaxMs / 2 ? s->cfg.BackoffMaxMs : wait * 2;
    }
    set_state(s, MEDIA_PROC_STOPPED);
    return 0;
}

// ---- API ---------------------------------------------------------------------------------------

MediaSupervisorConfig media_supervisor_config_default(void)
{
    MediaSupervisorConfig c;
    memset(&c, 0, sizeof c);
    c.HeartbeatMs = 1000;
    c.HangMs = 5000;
    c.StartMs = 20000;
    c.StopMs = 3000;
    c.BackoffFirstMs = 500;
    c.BackoffMaxMs = 30000;
    c.StableMs = 5 * 60 * 1000;
    c.SessionStallMs = 3000;
    return c;
}

MediaSupervisor* media_supervisor_create(const MediaSupervisorConfig* cfg)
{
    MediaSupervisorConfig d = media_supervisor_config_default(), c = cfg ? *cfg : d;
    if (c.HeartbeatMs <= 0)    c.HeartbeatMs = d.HeartbeatMs;
    if (c.HangMs <= 0)         c.HangMs = d.HangMs;
    if (c.HangMs < 2 * c.HeartbeatMs) c.HangMs = 2 * c.HeartbeatMs;    /* one late answer is not a hang */
    if (c.StartMs <= 0)        c.StartMs = d.StartMs;
    if (c.StopMs <= 0)         c.StopMs = d.StopMs;
    if (c.BackoffFirstMs <= 0) c.BackoffFirstMs = d.BackoffFirstMs;
    if (c.BackoffMaxMs < c.BackoffFirstMs) c.BackoffMaxMs = c.BackoffFirstMs > d.BackoffMaxMs ? c.BackoffFirstMs : d.BackoffMaxMs;
    if (c.StableMs <= 0)       c.StableMs = d.StableMs;

    MediaSupervisor* s = (MediaSupervisor*)memop_calloc_raw(1, sizeof *s);
    if (!s) return NULL;
    s->cfg = c;
    if (c.ExePath && c.ExePath[0]) snprintf(s->exe, sizeof s->exe, "%s", c.ExePath);
    else default_exe(s->exe, sizeof s->exe);
    s->cfg.ExePath = NULL;                          /* the caller's text may not outlive the call */
    if (!s->exe[0] || !gw_file_exists(s->exe))
    {
        app_log(APPLOG_WARN, "media", NULL, NULL, "media process not found (%s): video and audio run inside the server, without isolation\n",
                s->exe[0] ? s->exe : MEDIA_EXE);
        memop_free_raw(s);
        return NULL;
    }
    thread_mutex_init_inline(&s->lock);
    int st = 0;
    s->thr = thread_create(supervisor_loop, s, &st);
    if (!s->thr)
    {
        thread_mutex_destroy_inline(&s->lock);
        memop_free_raw(s);
        return NULL;
    }
    return s;
}

void media_supervisor_destroy(MediaSupervisor* s)
{
    if (!s) return;
    atomic_set_inline(&s->stop, 1);
    thread_join(&s->thr);
    thread_mutex_destroy_inline(&s->lock);
    memop_free_raw(s);
}

int media_supervisor_send(MediaSupervisor* s, int type, uint32_t session, const void* data, uint32_t size)
{
    return media_supervisor_send_parts(s, type, session, NULL, 0, data, size);
}

int media_supervisor_send_parts(MediaSupervisor* s, int type, uint32_t session, const void* head, uint32_t head_n, const void* data, uint32_t n)
{
    if (!s) return 0;
    thread_mutex_lock_inline(&s->lock);             /* the channel cannot be closed meanwhile; ipc_send does not wait */
    int ok = s->ch && s->ready && ipc_send_parts(s->ch, type, session, head, head_n, data, n, 0);
    thread_mutex_unlock_inline(&s->lock);
    return ok;
}

void media_supervisor_restart(MediaSupervisor* s, const char* why)
{
    if (!s) return;
    thread_mutex_lock_inline(&s->lock);
    if (s->ready && !s->end_why[0]) snprintf(s->end_why, sizeof s->end_why, "%s", why);
    thread_mutex_unlock_inline(&s->lock);
}

int media_supervisor_dump(MediaSupervisor* s)
{
    return media_dump_of(proc_handle(&s->proc), s->proc.pid, media_incidents_dir(s->cfg.Incidents), DUMP_MS);
}

void media_supervisor_info(MediaSupervisor* s, MediaSupervisorInfo* out)
{
    memset(out, 0, sizeof *out);
    if (!s) return;
    thread_mutex_lock_inline(&s->lock);
    *out = s->info;
    if (out->State == MEDIA_PROC_UP) out->UpSeconds = (double)(now_ms() - s->up_at) / 1000.0;
    thread_mutex_unlock_inline(&s->lock);
}
