//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Dumps of the media process (see media_dump.h).

#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif
#include "media_dump.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FRAMES 48

#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#include <signal.h>
#include <stdlib.h>

typedef BOOL (WINAPI *WriteDumpFn)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION, PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);
typedef BOOL (WINAPI *SymInitFn)(HANDLE, PCSTR, BOOL);
typedef DWORD (WINAPI *SymOptFn)(DWORD);
typedef BOOL (WINAPI *SymAddrFn)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
typedef BOOL (WINAPI *SymLineFn)(HANDLE, DWORD64, PDWORD, PIMAGEHLP_LINE64);

/* Loaded before anything fails: loading a library inside a crash may wait for a lock that never opens. */
static struct
{
    HMODULE             lib;
    WriteDumpFn         write;
    SymInitFn           init;
    SymOptFn            opt;
    SymAddrFn           addr;
    SymLineFn           line;
    char                txt[1100], dmp[1100], exe_dir[1024];
    HANDLE              go, done;
    volatile LONG       busy;
    EXCEPTION_POINTERS* ex;
    DWORD               tid;
} D;

static WriteDumpFn load_help(void)
{
    if (!D.lib) D.lib = LoadLibraryExA("dbghelp.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return D.lib ? (WriteDumpFn)(void*)GetProcAddress(D.lib, "MiniDumpWriteDump") : NULL;
}

static int write_dump(WriteDumpFn fn, HANDLE process, DWORD pid, const char* path, int type, MINIDUMP_EXCEPTION_INFORMATION* ex)
{
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    int ok = fn(process, pid, f, (MINIDUMP_TYPE)type, ex, NULL, NULL) != 0;
    CloseHandle(f);
    if (!ok) DeleteFileA(path);
    return ok;
}

static void say(HANDLE f, const char* t) { DWORD n; WriteFile(f, t, (DWORD)strlen(t), &n, NULL); }

static void frame_text(DWORD64 a, int named, int first, char* out, size_t cap)
{
    HMODULE m = NULL;
    char path[600] = "";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)a, &m) && m)
        GetModuleFileNameA(m, path, sizeof path);
    const char* base = strrchr(path, '\\');
    int n = m ? snprintf(out, cap, "%s+0x%llx", base ? base + 1 : path, (unsigned long long)(a - (DWORD64)(uintptr_t)m))
              : snprintf(out, cap, "0x%llx", (unsigned long long)a);
    if (named && n > 0 && (size_t)n < cap)
    {
        /* a return address is the instruction after the call: one back is still in the caller's line */
        union { SYMBOL_INFO s; char room[sizeof(SYMBOL_INFO) + 256]; } u;
        DWORD64 off = 0, at = first ? a : a - 1;
        memset(&u, 0, sizeof u);
        u.s.SizeOfStruct = sizeof(SYMBOL_INFO);
        u.s.MaxNameLen = 255;
        if (D.addr(GetCurrentProcess(), at, &off, &u.s))
        {
            n += snprintf(out + n, cap - (size_t)n, " %s", u.s.Name);
            IMAGEHLP_LINE64 l;
            DWORD col = 0;
            memset(&l, 0, sizeof l);
            l.SizeOfStruct = sizeof l;
            if ((size_t)n < cap && D.line && D.line(GetCurrentProcess(), at, &col, &l))
            {
                const char* file = strrchr(l.FileName, '\\');
                snprintf(out + n, cap - (size_t)n, " (%s:%lu)", file ? file + 1 : l.FileName, l.LineNumber);
            }
        }
    }
}

static int walk(const CONTEXT* from, DWORD64* out, int max)
{
    int n = 0;
#ifdef _M_X64
    CONTEXT c = *from;
    while (n < max && c.Rip)
    {
        DWORD64 image = 0, frame = 0;
        void* data = NULL;
        out[n++] = c.Rip;
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &image, NULL);
        __try
        {
            if (f) RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, c.Rip, f, &c, &data, &frame, NULL);
            else { c.Rip = *(DWORD64*)c.Rsp; c.Rsp += 8; }     /* a leaf, or a jump to nowhere */
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { break; }
    }
#else
    (void)from; (void)out; (void)max;
#endif
    return n;
}

/* A thread of its own: the one that fell may have no stack left. */
static DWORD WINAPI dumper(void* arg)
{
    (void)arg;
    WaitForSingleObject(D.go, INFINITE);
    EXCEPTION_RECORD* r = D.ex->ExceptionRecord;
    DWORD64 at[FRAMES];
    int n = walk(D.ex->ContextRecord, at, FRAMES);
    /* first the text with what needs nothing else, then the dump, then the text again with the names */
    for (int named = 0; named < 2; named++)
    {
        if (named)
        {
            MINIDUMP_EXCEPTION_INFORMATION x = { D.tid, D.ex, FALSE };
            if (D.write) write_dump(D.write, GetCurrentProcess(), GetCurrentProcessId(), D.dmp,
                                    MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithUnloadedModules, &x);
            if (!D.init || !D.addr || !D.opt) break;
            D.opt(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS);
            if (!D.init(GetCurrentProcess(), D.exe_dir, TRUE)) break;       /* only next to the executable: no symbol server */
        }
        static char text[FRAMES * 420 + 400];
        int o = snprintf(text, sizeof text, "code 0x%08lX at 0x%llx, thread %lu", r->ExceptionCode, (unsigned long long)(uintptr_t)r->ExceptionAddress, D.tid);
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
            o += snprintf(text + o, sizeof text - (size_t)o, ", %s 0x%llx", r->ExceptionInformation[0] == 1 ? "writing" : r->ExceptionInformation[0] == 8 ? "executing" : "reading",
                          (unsigned long long)r->ExceptionInformation[1]);
        text[o++] = '\n';
        for (int i = 0; i < n; i++)
        {
            char f[400];
            frame_text(at[i], named, i == 0, f, sizeof f);
            o += snprintf(text + o, sizeof text - (size_t)o, "%s\n", f);
        }
        HANDLE f = CreateFileA(D.txt, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) { text[o] = 0; say(f, text); CloseHandle(f); }
    }
    SetEvent(D.done);
    return 0;
}

static LONG WINAPI on_crash(EXCEPTION_POINTERS* ex)
{
    if (InterlockedCompareExchange(&D.busy, 1, 0) == 0)
    {
        D.ex = ex;
        D.tid = GetCurrentThreadId();
        SetEvent(D.go);
    }
    WaitForSingleObject(D.done, 4000);               /* another thread falling meanwhile waits too */
    return EXCEPTION_CONTINUE_SEARCH;                /* the process ends with the code of the exception */
}

static void on_abort(int sig)
{
    (void)sig;
    CONTEXT c;
    EXCEPTION_RECORD r;
    EXCEPTION_POINTERS p = { &r, &c };
    RtlCaptureContext(&c);
    memset(&r, 0, sizeof r);
    r.ExceptionCode = 0xC0000409u;
    r.ExceptionAddress = _ReturnAddress();
    on_crash(&p);
}

int media_dump_install(const char* dir)
{
    if (!dir || !dir[0]) return 0;
    snprintf(D.txt, sizeof D.txt, "%s\\pid-%lu.txt", dir, GetCurrentProcessId());
    snprintf(D.dmp, sizeof D.dmp, "%s\\pid-%lu.dmp", dir, GetCurrentProcessId());
    DWORD n = GetModuleFileNameA(NULL, D.exe_dir, sizeof D.exe_dir);
    char* cut = n && n < sizeof D.exe_dir ? strrchr(D.exe_dir, '\\') : NULL;
    if (cut) *cut = 0; else D.exe_dir[0] = 0;
    D.write = load_help();
    if (D.lib)
    {
        D.init = (SymInitFn)(void*)GetProcAddress(D.lib, "SymInitialize");
        D.opt  = (SymOptFn)(void*)GetProcAddress(D.lib, "SymSetOptions");
        D.addr = (SymAddrFn)(void*)GetProcAddress(D.lib, "SymFromAddr");
        D.line = (SymLineFn)(void*)GetProcAddress(D.lib, "SymGetLineFromAddr64");
    }
    D.go = CreateEventA(NULL, TRUE, FALSE, NULL);
    D.done = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE t = D.go && D.done ? CreateThread(NULL, 256 * 1024, dumper, NULL, 0, NULL) : NULL;
    if (!t) return 0;
    CloseHandle(t);
    SetUnhandledExceptionFilter(on_crash);
    signal(SIGABRT, on_abort);
    return 1;
}

int media_dump_of(void* process, long pid, const char* dir, int timeout_ms)
{
    (void)timeout_ms;
    char path[1100];
    WriteDumpFn fn = load_help();
    if (!fn || !process || !dir || !dir[0]) return 0;
    snprintf(path, sizeof path, "%s\\pid-%ld.dmp", dir, pid);
    /* light: the process stands still while it is written, and may have other sessions going on */
    return write_dump(fn, (HANDLE)process, (DWORD)pid, path, MiniDumpNormal | MiniDumpWithThreadInfo, NULL);
}

#else  /* ---------------------------------------------------------------------------- Linux */

#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define SNAPSHOT SIGUSR2

static char         g_txt[1100], g_tmp[1110];
static volatile int g_busy;             /* a crash is being written */
static volatile int g_fd = -1;          /* the snapshot in progress */
static volatile int g_turn;             /* the thread whose turn it is to write its stack */

/* Everything below runs in signal handlers: only system calls, and backtrace, which is loaded before. */
static void say(int fd, const char* t) { ssize_t r = write(fd, t, strlen(t)); (void)r; }
static void say_n(int fd, unsigned long long v, unsigned base)
{
    char b[32];
    int i = sizeof b;
    b[--i] = 0;
    do b[--i] = "0123456789abcdef"[v % base]; while (v /= base);
    say(fd, b + i);
}
static void stack_to(int fd)
{
    void* at[FRAMES];
    int n = backtrace(at, FRAMES);
    backtrace_symbols_fd(at, n, fd);
}
static void short_sleep(void) { struct timespec t = { 0, 1000000 }; nanosleep(&t, NULL); }
static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000; }

static void on_crash(int sig, siginfo_t* si, void* ctx)
{
    (void)ctx;
    if (!__sync_bool_compare_and_swap(&g_busy, 0, 1)) for (;;) pause();     /* another thread is writing; the process is about to end */
    int fd = open(g_txt, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd >= 0)
    {
        say(fd, "signal "); say_n(fd, (unsigned)sig, 10);
        say(fd, " at 0x"); say_n(fd, (unsigned long long)(uintptr_t)si->si_addr, 16);
        say(fd, ", thread "); say_n(fd, (unsigned long long)syscall(SYS_gettid), 10);
        say(fd, "\n");
        stack_to(fd);
        close(fd);
    }
    signal(sig, SIG_DFL);
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, sig);
    raise(sig);
    sigprocmask(SIG_UNBLOCK, &s, NULL);
}

static void my_stack(int fd, int tid)
{
    char name[32] = "", path[64] = "/proc/self/task/";
    size_t o = strlen(path);
    char d[16];
    int i = sizeof d, v = tid;
    d[--i] = 0;
    do d[--i] = (char)('0' + v % 10); while (v /= 10);
    memcpy(path + o, d + i, strlen(d + i) + 1);
    memcpy(path + strlen(path), "/comm", 6);
    int c = open(path, O_RDONLY | O_CLOEXEC);
    if (c >= 0) { ssize_t n = read(c, name, sizeof name - 1); if (n > 0) name[n - 1] = 0; close(c); }
    say(fd, "thread "); say_n(fd, (unsigned)tid, 10); say(fd, " "); say(fd, name); say(fd, "\n");
    stack_to(fd);
}

struct entry { uint64_t ino; int64_t off; unsigned short len; unsigned char type; char name[]; };

/* The first thread to get the signal goes through all of them, one at a time. */
static void on_snapshot(int sig, siginfo_t* si, void* ctx)
{
    (void)sig; (void)ctx;
    int keep = errno, me = (int)syscall(SYS_gettid);
    if (si->si_code == SI_TKILL)
    {
        int fd = g_fd;
        if (si->si_pid == getpid() && fd >= 0 && g_turn == me) { my_stack(fd, me); __sync_bool_compare_and_swap(&g_turn, me, 0); }
        errno = keep;
        return;
    }
    if (g_busy || !__sync_bool_compare_and_swap(&g_fd, -1, -2)) { errno = keep; return; }
    int fd = open(g_tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    int dir = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0)
    {
        g_fd = fd;
        say(fd, "stacks of all threads\n");
        my_stack(fd, me);
        long long end = now_ms() + 1000;
        long n;
        char buf[2048] __attribute__((aligned(8)));
        while (dir >= 0 && (n = syscall(SYS_getdents64, dir, buf, sizeof buf)) > 0)
            for (long at = 0; at < n; )
            {
                struct entry* e = (struct entry*)(buf + at);
                at += e->len;
                int tid = 0;
                for (const char* p = e->name; *p >= '0' && *p <= '9'; p++) tid = tid * 10 + (*p - '0');
                if (!tid || tid == me || now_ms() > end) continue;
                g_turn = tid;
                if (syscall(SYS_tgkill, getpid(), tid, SNAPSHOT)) continue;
                for (long long until = now_ms() + 100; g_turn == tid && now_ms() < until; ) short_sleep();
                if (__sync_bool_compare_and_swap(&g_turn, tid, 0)) { say(fd, "thread "); say_n(fd, (unsigned)tid, 10); say(fd, " did not answer\n"); }
            }
        g_fd = -2;
        close(fd);
        rename(g_tmp, g_txt);
    }
    if (dir >= 0) close(dir);
    g_fd = -1;
    errno = keep;
}

int media_dump_install(const char* dir)
{
    if (!dir || !dir[0]) return 0;
    snprintf(g_txt, sizeof g_txt, "%s/pid-%d.txt", dir, (int)getpid());
    snprintf(g_tmp, sizeof g_tmp, "%s.part", g_txt);
    void* warm[4];
    backtrace(warm, 4);                              /* loads the unwinder now, not inside a crash */
    static char alt[64 * 1024];
    stack_t st;
    memset(&st, 0, sizeof st);
    st.ss_sp = alt;
    st.ss_size = sizeof alt;
    sigaltstack(&st, NULL);
    struct sigaction a;
    memset(&a, 0, sizeof a);
    a.sa_sigaction = on_crash;
    a.sa_flags = SA_SIGINFO | SA_ONSTACK;
    static const int fatal[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (size_t i = 0; i < sizeof fatal / sizeof *fatal; i++) sigaction(fatal[i], &a, NULL);
    a.sa_sigaction = on_snapshot;
    a.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SNAPSHOT, &a, NULL);
    return 1;
}

int media_dump_of(void* process, long pid, const char* dir, int timeout_ms)
{
    (void)process;
    char path[1100], line[256] = "";
    if (!dir || !dir[0] || pid <= 0) return 0;
    /* a process without the handler would be ended by the signal */
    snprintf(path, sizeof path, "/proc/%ld/status", pid);
    FILE* f = fopen(path, "r");
    unsigned long long caught = 0;
    while (f && fgets(line, sizeof line, f)) if (sscanf(line, "SigCgt: %llx", &caught) == 1) break;
    if (f) fclose(f);
    if (!(caught >> (SNAPSHOT - 1) & 1)) return 0;
    snprintf(path, sizeof path, "%s/pid-%ld.txt", dir, pid);
    unlink(path);
    if (kill((pid_t)pid, SNAPSHOT)) return 0;
    for (long long end = now_ms() + timeout_ms; ; short_sleep())
    {
        if (access(path, F_OK) == 0) return 1;
        if (now_ms() >= end) return 0;
    }
}

#endif
