//  Media process: the channel between the two processes (whole messages, a side that dies, a side
//  that stops reading) and the supervisor with the real appserver-media (crash, hang, end of the
//  server). The deadlines are shortened; the logic is the same.

#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif
#include "tests.h"
#include "ipc/ipc_channel.h"
#include "ipc/media_supervisor.h"
#include "xplatbase.h"
#include "atomics.h"
#include "memory_pool.h"
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
static long long ipc_ms(void) { return (long long)GetTickCount64(); }
static int raw_write(IpcHandle h, const uint8_t* p, uint32_t n)
{
    DWORD k = 0;
    return WriteFile((HANDLE)h, p, n, &k, NULL) && k == n;
}
static int pid_alive(long pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) return 0;
    int alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}
void t_pid_kill(long pid)
{
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)pid);
    if (h) { TerminateProcess(h, 9); CloseHandle(h); }
}
#else
#include <signal.h>
#include <unistd.h>
static long long ipc_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static int raw_write(IpcHandle h, const uint8_t* p, uint32_t n)
{
    while (n) { ssize_t k = write((int)h, p, n); if (k <= 0) return 0; p += k; n -= (uint32_t)k; }
    return 1;
}
static int pid_alive(long pid)
{
    char path[64], line[300] = "";
    snprintf(path, sizeof path, "/proc/%ld/stat", pid);
    FILE* f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(line, sizeof line, f)) line[0] = 0;
    fclose(f);
    char* p = strrchr(line, ')');
    return p && p[1] && p[2] != 'Z' && p[2] != 'X';       /* ended and not collected yet = ended */
}
void t_pid_kill(long pid) { kill((pid_t)pid, SIGKILL); }
#endif

// ---- channel -----------------------------------------------------------------------------------

#define FRAMES 40
static struct { uint32_t size[FRAMES]; xatomic_int got, bad, closed; long long closed_at; } K;

static uint8_t byte_of(int message, uint32_t i) { return (uint8_t)(message * 31 + i * 7 + (i >> 9)); }

static void on_frame(void* user, int type, uint32_t session, const uint8_t* d, uint32_t n)
{
    (void)user;
    int i = atomic_get_inline(&K.got);
    if (i >= FRAMES || type != 100 + i || session != (uint32_t)i * 3 || n != K.size[i]) atomic_set_inline(&K.bad, 1);
    else for (uint32_t k = 0; k < n; k++) if (d[k] != byte_of(i, k)) { atomic_set_inline(&K.bad, 1); break; }
    atomic_set_inline(&K.got, i + 1);
}

static void on_end(void* user) { (void)user; K.closed_at = ipc_ms(); atomic_set_inline(&K.closed, 1); }

static int wait_int(xatomic_int* v, int want, int ms)
{
    for (long long end = ipc_ms() + ms; atomic_get_inline(v) < want; xsleep_ms(2)) if (ipc_ms() > end) return 0;
    return 1;
}

static void sizes(void)
{
    memset(&K, 0, sizeof K);
    uint32_t x = 12345;
    for (int i = 0; i < FRAMES; i++) { x = x * 1103515245u + 12345u; K.size[i] = (x >> 8) % 70000; }
    K.size[0] = 0; K.size[1] = 1; K.size[2] = 4u << 20; K.size[3] = 0; K.size[4] = 16; K.size[FRAMES - 1] = 4u << 20;
}

// ---- Ipc.FramingRoundTrip: by ipc_send, and written raw in pieces that cut headers and payloads --
void test_ipc_framing(TestResult* r)
{
    t_start(r);
    uint8_t* b = (uint8_t*)malloc(IPC_HEADER_BYTES + (4u << 20));
    T_ASSERT(r, b, "no memory");
    for (int raw = 0; raw < 2; raw++)
    {
        IpcHandle a[2], z[2];
        sizes();
        T_ASSERT(r, ipc_pair(a, z), "no channel");
        IpcChannel* in = ipc_open(a, on_frame, on_end, NULL);
        IpcChannel* out = raw ? NULL : ipc_open(z, on_frame, NULL, NULL);
        T_ASSERT(r, in && (raw || out), "the channel did not open");
        uint32_t x = 99;
        for (int i = 0; i < FRAMES; i++)
        {
            uint32_t n = K.size[i];
            ipc_header_write(b, 100 + i, (uint32_t)i * 3, n);
            for (uint32_t k = 0; k < n; k++) b[IPC_HEADER_BYTES + k] = byte_of(i, k);
            if (!raw) { T_ASSERT(r, ipc_send(out, 100 + i, (uint32_t)i * 3, b + IPC_HEADER_BYTES, n), "message %d refused", i); continue; }
            for (uint32_t at = 0, left = n + IPC_HEADER_BYTES; left; )
            {
                x = x * 1103515245u + 12345u;
                uint32_t piece = 1 + (x >> 8) % (at < 64 ? 7 : 50000);
                if (piece > left) piece = left;
                T_ASSERT(r, raw_write(z[1], b + at, piece), "raw write failed");
                at += piece; left -= piece;
            }
        }
        T_ASSERT(r, wait_int(&K.got, FRAMES, 10000), "raw %d: %d of %d messages arrived", raw, atomic_get_inline(&K.got), FRAMES);
        T_ASSERT(r, !atomic_get_inline(&K.bad), "raw %d: a message arrived changed or out of order", raw);
        /* what is not a message closes the channel instead of being believed */
        if (raw)
        {
            memset(b, 'x', 32);
            raw_write(z[1], b, 32);
            T_ASSERT(r, wait_int(&K.closed, 1, 2000) && atomic_get_inline(&K.got) == FRAMES, "garbage was accepted");
            ipc_handles_close(z);
        }
        ipc_close(out);
        ipc_close(in);
    }
    free(b);
}

// ---- Ipc.PeerGone ------------------------------------------------------------------------------
void test_ipc_peer_gone(TestResult* r)
{
    t_start(r);
    IpcHandle a[2], z[2];
    sizes();
    T_ASSERT(r, ipc_pair(a, z), "no channel");
    IpcChannel* in = ipc_open(a, on_frame, on_end, NULL);
    T_ASSERT(r, in, "the channel did not open");
    xsleep_ms(50);                                    /* the reader is already waiting */
    long long t = ipc_ms();
    ipc_handles_close(z);
    T_ASSERT(r, wait_int(&K.closed, 1, 2000), "the other side closed and nobody noticed");
    T_ASSERT(r, K.closed_at - t < 100, "noticed only after %lld ms", K.closed_at - t);
    T_ASSERT(r, !ipc_send(in, 100, 0, "x", 1), "a message was accepted for a side that is gone");
    ipc_close(in);
}

// ---- Ipc.StalledReaderDoesNotBlock: the other side does not read; the sender never waits --------
void test_ipc_stalled_reader(TestResult* r)
{
    t_start(r);
    IpcHandle a[2], z[2];
    sizes();
    T_ASSERT(r, ipc_pair(a, z), "no channel");
    IpcChannel* out = ipc_open(a, on_frame, on_end, NULL);
    uint8_t* b = (uint8_t*)calloc(1, 1u << 20);
    T_ASSERT(r, out && b, "the channel did not open");
    long long worst = 0;
    int refused = 0;
    for (int i = 0; i < 60; i++)
    {
        long long t = ipc_ms();
        refused += !ipc_send(out, 100, 0, b, 1u << 20);
        t = ipc_ms() - t;
        if (t > worst) worst = t;
    }
    T_ASSERT(r, refused > 0, "60 MB were accepted with nobody reading");
    T_ASSERT(r, worst < 500, "ipc_send waited %lld ms", worst);
    long long t = ipc_ms();
    ipc_close(out);                                   /* with the writer blocked in the middle of a write */
    T_ASSERT(r, ipc_ms() - t < 1000, "closing took %lld ms", ipc_ms() - t);
    ipc_handles_close(z);
    free(b);
}

// ---- supervisor --------------------------------------------------------------------------------

static struct { xatomic_int up, down, nested; } V;
static void on_state(void* user, int up, int generation)
{
    (void)user; (void)generation;
    xatomic_int* v = up ? &V.up : &V.down;
    atomic_set_inline(v, atomic_get_inline(v) + 1);
}
static void on_other(void* user, int type, uint32_t session, const uint8_t* d, uint32_t n)
{
    (void)user; (void)session;
    uint32_t pid;
    if (type != MEDIA_MSG_NESTED || n != sizeof pid) return;
    memcpy(&pid, d, sizeof pid);
    atomic_set_inline(&V.nested, (int)pid);
}

/* appserver-media: next to the runner (Linux); one folder above the test DLL (Windows, where the
 * process is Visual Studio's own host) */
const char* t_media_exe(void)
{
    static char p[1200];
#ifdef _WIN32
    HMODULE m = NULL;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)t_media_exe, &m);
    GetModuleFileNameA(m, p, 1000);
    char* cut = strrchr(p, '\\');
    if (cut) snprintf(cut + 1, sizeof p - (size_t)(cut + 1 - p), "..\\appserver-media.exe");
#else
    ssize_t n = readlink("/proc/self/exe", p, 1000);
    p[n > 0 ? n : 0] = 0;
    char* cut = strrchr(p, '/');
    if (cut) snprintf(cut + 1, sizeof p - (size_t)(cut + 1 - p), "appserver-media");
#endif
    return p;
}

static MediaSupervisorConfig quick(void)
{
    memset(&V, 0, sizeof V);
    MediaSupervisorConfig c = media_supervisor_config_default();
    c.ExePath = t_media_exe();
    c.HeartbeatMs = 100; c.HangMs = 1000;
    c.BackoffFirstMs = 100; c.BackoffMaxMs = 400; c.StableMs = 1500;
    c.TestHooks = 1;
    c.OnState = on_state; c.OnMessage = on_other;
    return c;
}

static int pong_seen(MediaSupervisor* s, int ms)
{
    MediaSupervisorInfo f;
    for (long long end = ipc_ms() + ms; ipc_ms() < end; xsleep_ms(10))
    {
        media_supervisor_info(s, &f);
        if (f.ReservedBytes > 0) return 1;
    }
    return 0;
}

// ---- Supervisor.StartsAndStops -----------------------------------------------------------------
void test_supervisor_starts_and_stops(TestResult* r)
{
    t_start(r);
    MediaSupervisorConfig c = quick();
    MediaSupervisor* s = media_supervisor_create(&c);
    T_ASSERT(r, s, "%s was not found", c.ExePath);
    T_ASSERT(r, wait_int(&V.up, 1, 20000), "the media process did not get ready");
    T_ASSERT(r, pong_seen(s, 3000), "it did not answer with its memory");
    MediaSupervisorInfo f;
    media_supervisor_info(s, &f);
    T_ASSERT(r, f.State == MEDIA_PROC_UP && f.Pid > 0 && pid_alive(f.Pid) && f.Failures == 0, "state %d pid %ld failures %d", (int)f.State, f.Pid, f.Failures);
    long long t = ipc_ms();
    media_supervisor_destroy(s);
    t = ipc_ms() - t;
    T_ASSERT(r, !pid_alive(f.Pid), "the process stayed after the supervisor");
    T_ASSERT(r, t < 2500, "it took %lld ms to leave: it was ended, not asked", t);
    T_ASSERT(r, atomic_get_inline(&V.down) == 0, "a normal stop was announced as a failure");
}

// ---- Supervisor.RestartOnCrash: new process each time, growing wait, back to the start when stable
void test_supervisor_restart_on_crash(TestResult* r)
{
    t_start(r);
    MediaSupervisorConfig c = quick();
    MediaSupervisor* s = media_supervisor_create(&c);
    T_ASSERT(r, s, "%s was not found", c.ExePath);
    static const int wait[4] = { 100, 200, 400, 400 };
    MediaSupervisorInfo f;
    long pid = 0;
    for (int i = 0; i < 4; i++)
    {
        T_ASSERT(r, wait_int(&V.up, i + 1, 20000), "start %d did not get ready", i + 1);
        media_supervisor_info(s, &f);
        T_ASSERT(r, f.Pid > 0 && f.Pid != pid, "the same process after a crash");
        pid = f.Pid;
        const char* how = i == 1 ? "exit" : "crash";
        T_ASSERT(r, media_supervisor_send(s, MEDIA_MSG_FAULT, 0, how, (uint32_t)strlen(how) + 1), "the message was refused");
        T_ASSERT(r, wait_int(&V.down, i + 1, 5000), "the end of the process was not noticed");
        media_supervisor_info(s, &f);
        T_ASSERT(r, f.Failures == i + 1 && f.Hangs == 0 && f.BackoffMs == wait[i], "failure %d: counted %d, wait %d (expected %d)", i + 1, f.Failures, f.BackoffMs, wait[i]);
        T_ASSERT(r, strstr(f.LastCause, i == 1 ? "code 3" : "crashed"), "cause: '%s'", f.LastCause);
        T_ASSERT(r, !media_supervisor_send(s, MEDIA_MSG_LINK, 0, "x", 1), "a message was accepted with no process");
    }
    T_ASSERT(r, wait_int(&V.up, 5, 20000), "it did not come back");
    xsleep_ms(c.StableMs + 300);
    media_supervisor_send(s, MEDIA_MSG_FAULT, 0, "crash", 6);
    T_ASSERT(r, wait_int(&V.down, 5, 5000), "the end of the process was not noticed");
    media_supervisor_info(s, &f);
    T_ASSERT(r, f.BackoffMs == 100, "after a stable time the wait should start over; it was %d ms", f.BackoffMs);
    media_supervisor_destroy(s);                      /* while waiting to start again */
}

// ---- Supervisor.RestartOnHang ------------------------------------------------------------------
void test_supervisor_restart_on_hang(TestResult* r)
{
    t_start(r);
    MediaSupervisorConfig c = quick();
    MediaSupervisor* s = media_supervisor_create(&c);
    T_ASSERT(r, s, "%s was not found", c.ExePath);
    T_ASSERT(r, wait_int(&V.up, 1, 20000), "the media process did not get ready");
    MediaSupervisorInfo f;
    media_supervisor_info(s, &f);
    long pid = f.Pid;
    long long t = ipc_ms();
    media_supervisor_send(s, MEDIA_MSG_FAULT, 0, "hang", 5);
    T_ASSERT(r, wait_int(&V.down, 1, 8000), "the hang was not noticed");
    t = ipc_ms() - t;
    T_ASSERT(r, t >= 800 && t < 4000, "noticed after %lld ms with a deadline of %d", t, c.HangMs);
    T_ASSERT(r, !pid_alive(pid), "the stuck process stayed");
    media_supervisor_info(s, &f);
    T_ASSERT(r, f.Hangs == 1 && strstr(f.LastCause, "stopped answering"), "cause: '%s'", f.LastCause);
    T_ASSERT(r, wait_int(&V.up, 2, 20000), "it did not come back");
    media_supervisor_destroy(s);
}

// ---- Supervisor.DiesWithServer: the first process does the part of the server and is killed -----
void test_supervisor_dies_with_server(TestResult* r)
{
    t_start(r);
    MediaSupervisorConfig c = quick();
    MediaSupervisor* s = media_supervisor_create(&c);
    T_ASSERT(r, s, "%s was not found", c.ExePath);
    T_ASSERT(r, wait_int(&V.up, 1, 20000), "the media process did not get ready");
    MediaSupervisorInfo f;
    media_supervisor_info(s, &f);
    media_supervisor_send(s, MEDIA_MSG_FAULT, 0, "nest", 5);
    T_ASSERT(r, wait_int(&V.nested, 1, 20000), "the second process did not start");
    long inner = (long)atomic_get_inline(&V.nested);
    T_ASSERT(r, inner != f.Pid && pid_alive(inner), "the second process is not running");
    t_pid_kill(f.Pid);
    long long t = ipc_ms();
    while (pid_alive(inner) && ipc_ms() - t < 5000) xsleep_ms(10);
    t = ipc_ms() - t;
    T_ASSERT(r, t < 2000, "the media process outlived the one that started it by %lld ms", t);
    media_supervisor_destroy(s);
}

// ---- Supervisor.MissingExecutable: the server goes on without the media process -----------------
void test_supervisor_missing_executable(TestResult* r)
{
    t_start(r);
    MediaSupervisorConfig c = quick();
    c.ExePath = "/no/such/folder/appserver-media";
    T_ASSERT(r, !media_supervisor_create(&c), "a supervisor without an executable");
    MediaSupervisorInfo f;
    media_supervisor_info(NULL, &f);
    T_ASSERT(r, f.State == MEDIA_PROC_STOPPED && !media_supervisor_send(NULL, MEDIA_MSG_LINK, 0, NULL, 0), "no supervisor: nothing to answer");
    media_supervisor_destroy(NULL);
}

// ---- incidents -----------------------------------------------------------------------------------
static const char* INC;             /* a folder for each test: they may run at the same time */

static char* slurp(const char* name, const char* ext)          /* INC/<name><ext>; free() */
{
    char p[300];
    snprintf(p, sizeof p, "%s/%s%s", INC, name, ext);
    FILE* f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char* b = (char*)malloc((size_t)n + 1);
    if (b) b[fread(b, 1, (size_t)n, f)] = 0;
    fclose(f);
    return b;
}
static int has(const char* text, const char* what) { return text && strstr(text, what) != NULL; }
static void put(const char* name, const char* text) { char p[300]; snprintf(p, sizeof p, "%s/%s", INC, name); FILE* f = fopen(p, "wb"); if (f) { fputs(text, f); fclose(f); } }

// ---- Supervisor.IncidentFiles: what is kept, for how long, and the result of each session
void test_incident_files(TestResult* r)
{
    t_start(r);
    INC = "test_incidents";
    gw_rmtree(INC);
    gw_mkdir_p(INC);
    put("pid-1.txt", "of a server that is gone");
    put("notes.json", "{}");
    MediaIncidents* m = media_incidents_create(INC);
    T_ASSERT(r, m && !slurp("pid-1", ".txt"), "a leftover stayed");
    MediaIncidentCause c = { "crash", "crashed (test)", 77, 3, 2, 500, 12.5 };
    char id[12][32];
    for (int i = 0; i < 12; i++)
    {
        media_incident_begin(m, &c, id[i]);
        T_ASSERT(r, id[i][0] && (!i || strcmp(id[i], id[i - 1]) > 0), "id %d: '%s'", i, id[i]);
    }
    char* gone = slurp(id[1], ".json"), * kept = slurp(id[2], ".json"), * other = slurp("notes", ".json");
    T_ASSERT(r, !gone && kept && other, "10 are kept: second %d, third %d; someone else's file %d", !!gone, !!kept, !!other);
    free(kept); free(other);

    for (int i = 0; i < 50; i++) { char t[40]; snprintf(t, sizeof t, "line %d \"quoted\" c:\\x", i); media_incidents_line(m, 1, "media", "s1", t); }
    put("pid-77.txt", "signal 11\nframe one\nframe two\n");
    char last[32];
    media_incident_begin(m, &c, last);
    MediaAffected a = { 5, "source", "s5", "c:\\v\\a.mp4", "h264", "encode", "openh264" }, b = { 6, "live", "s6", "camera", "h264", "", "" }, d = { 7, "read", "", "x.mp4", "", "", "" };
    media_incident_affected(m, &a); media_incident_affected(m, &b); media_incident_affected(m, &d);
    MediaIncidentSummary s;
    T_ASSERT(r, media_incidents_last(m, &s) && s.RestartMs == -1 && s.Sessions == 3 && !s.Back && !s.Lost, "before: restart %d, %d sessions", s.RestartMs, s.Sessions);
    media_incidents_up(m);
    media_incidents_result(m, 5, MEDIA_BACK_YES);
    media_incidents_result(m, 6, MEDIA_BACK_NO);
    media_incidents_result(m, 7, MEDIA_BACK_CLOSED);
    media_incidents_result(m, 5, MEDIA_BACK_NO);            /* it came back; what happens later is another matter */
    media_incidents_flush(m);
    media_incidents_last(m, &s);
    T_ASSERT(r, !strcmp(s.Id, last) && s.RestartMs >= 0 && s.Back == 1 && s.Lost == 1, "after: restart %d, back %d, lost %d", s.RestartMs, s.Back, s.Lost);
    char* t = slurp(last, ".json");
    T_ASSERT(r, has(t, "frame two") && has(t, "line 49 \\\"quoted\\\" c:\\\\x") && !has(t, "line 9 ") && has(t, "\"restartMs\"") && has(t, "c:\\\\v\\\\a.mp4")
             && has(t, "\"back\"") && has(t, "\"lost\"") && has(t, "\"closed\""), "written:\n%.900s", t ? t : "(nothing)");
    free(t);
    StringX* j = media_incidents_json(m);
    const char* p1 = j ? strstr(j->Content, last) : NULL, * p2 = j ? strstr(j->Content, id[11]) : NULL;
    T_ASSERT(r, p1 && p2 && p1 < p2 && !strstr(j->Content, id[2]), "the list is not newest first, or has more than 10");
    string_release(j);
    memop_free_raw(j);
    media_incidents_destroy(m);
    /* a later one is already there, as when the clock is set back: the new one still counts as the newest */
    put("20991231-235959-999.json", "{}");
    m = media_incidents_create(INC);
    media_incident_begin(m, &c, last);
    t = slurp(last, ".json");
    T_ASSERT(r, strcmp(last, "20991231-235959-999") > 0 && has(t, "crashed (test)") && !has(t, "\"at\":\"2099"), "id '%s' after the clock went back:\n%.300s", last, t ? t : "(nothing)");
    free(t);
    media_incidents_destroy(m);
    gw_rmtree(INC);
}

// ---- Supervisor.LeavesRecord: the real process crashes and hangs; the stack and the dump are there
void test_supervisor_leaves_record(TestResult* r)
{
    t_start(r);
    INC = "test_incidents_process";
    gw_rmtree(INC);
    MediaSupervisorConfig c = quick();
    c.Incidents = media_incidents_create(INC);
    MediaSupervisor* s = media_supervisor_create(&c);
    T_ASSERT(r, s, "%s was not found", c.ExePath);
    static const char* const how[2] = { "crash", "hang" };
    for (int i = 0; i < 2; i++)
    {
        T_ASSERT(r, wait_int(&V.up, i + 1, 20000), "it did not get ready");
        media_supervisor_send(s, MEDIA_MSG_FAULT, 0, how[i], (uint32_t)strlen(how[i]) + 1);
        T_ASSERT(r, wait_int(&V.down, i + 1, 12000), "%s: the end was not noticed", how[i]);
        MediaIncidentSummary f;
        T_ASSERT(r, media_incidents_last(c.Incidents, &f) && !strcmp(f.Kind, how[i]), "%s: no incident ('%s')", how[i], f.Kind);
        char* j = slurp(f.Id, ".json"), * t = slurp(f.Id, ".txt"), * d = slurp(f.Id, ".dmp");
        T_ASSERT(r, has(j, "failure provoked (test hook)"), "%s: the last line of the log is missing:\n%.600s", how[i], j ? j : "(nothing)");
#ifdef _WIN32
        T_ASSERT(r, d && !memcmp(d, "MDMP", 4), "%s: no dump", how[i]);
        if (i == 0) T_ASSERT(r, has(t, "0xC0000005") && has(t, "appserver-media.exe+0x") && has(t, "media_main.c:"), "the stack does not say where:\n%.900s", t ? t : "(nothing)");
#else
        T_ASSERT(r, has(t, i ? "stacks of all threads" : "signal 11") && has(t, "appserver-media"), "%s: the stack does not say where:\n%.900s", how[i], t ? t : "(nothing)");
        if (i) T_ASSERT(r, has(strstr(t, "thread ") + 7, "thread ") && !has(t, "did not answer"), "not all the threads:\n%.900s", t);
#endif
        T_ASSERT(r, has(j, "\"stack\"") && (i ? 1 : has(j, "appserver-media")), "the stack is not in the JSON");
        free(j); free(t); free(d);
    }
    T_ASSERT(r, wait_int(&V.up, 3, 20000), "it did not come back");
    MediaIncidentSummary f;
    media_incidents_last(c.Incidents, &f);
    T_ASSERT(r, f.RestartMs >= 0, "the return was not recorded");
    media_supervisor_destroy(s);
    media_incidents_destroy(c.Incidents);
    gw_rmtree(INC);
}
