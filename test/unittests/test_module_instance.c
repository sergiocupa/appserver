//  Instancia unica vista de FORA: carregando modulos em tempo de execucao.
//
//  Os testes do test_xplatbase.c olham para dentro do proprio processo. Estes aqui provam o
//  que interessa para o futuro de plugin de codec:
//    POSITIVO  - um modulo que consome a biblioteca COMPARTILHADA usa o mesmo pool e o mesmo
//                registro de threads do host;
//    NEGATIVO  - um modulo que linka o xplatbase ESTATICAMENTE e DENUNCIADO. Um detector que
//                nunca foi visto acusando nao vale nada.

#include "tests.h"
#include "xplatbase.h"
#include "appserver_memory.h"
#include "memory_pool.h"
#include "thread_handler.h"
#include "thread_pool.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
  #define MOD_SHARED "mod_shared.dll"
  #define MOD_DUPLICATE     "mod_duplicate.dll"
  typedef HMODULE Module;
  static Module open_item(const char* name)          { return LoadLibraryA(name); }
  static void*  symbol(Module m, const char* s){ return (void*)GetProcAddress(m, s); }
  static void   close_item(Module m)                 { FreeLibrary(m); }
  static void   environment(const char* n, const char* v) { _putenv_s(n, v); }
#else
  #include <dlfcn.h>
  #define MOD_SHARED "./libmod_shared.so"
  #define MOD_DUPLICATE     "./libmod_duplicate.so"
  typedef void* Module;
  static Module open_item(const char* name)          { return dlopen(name, RTLD_NOW | RTLD_LOCAL); }
  static void*  symbol(Module m, const char* s){ return dlsym(m, s); }
  static void   close_item(Module m)                 { dlclose(m); }
  static void   environment(const char* n, const char* v) { setenv(n, v, 1); }
#endif

typedef void (*FnAlloc)(int, unsigned long long);
typedef void (*FnFree)(int);
typedef void (*FnModule)(char*, int);
typedef int  (*FnDuplicate)(char*, int);
typedef int  (*FnSubmits)(void (*)(void*), void*, int);
typedef void (*FnPoolDims)(int*, int*);
typedef int  (*FnThreadRaises)(void);
typedef void (*FnThreadDown)(void);

static int g_threads_counted;
static void count_items(const Thread* t, void* ctx) { (void)t; (void)ctx; g_threads_counted++; }

static int count_threads(void)
{
    g_threads_counted = 0;
    thread_enum(count_items, 0);
    return g_threads_counted;
}

// ---- POSITIVO ---------------------------------------------------------------

void test_shared_module_uses_the_same_pool(TestResult* r)
{
    Module m;
    FnAlloc alloc; FnFree release_item; FnModule module; FnDuplicate duplicate;
    MemPoolStats before, after;
    char of_module[300] = { 0 }, first[300] = { 0 };
    unsigned long long allocated, didRelease;

    t_start(r);
    SKIP_SE_XPLATBASE_STATIC(r);

    m = open_item(MOD_SHARED);
    T_ASSERT(r, m != 0, "could not load %s", MOD_SHARED);

    alloc     = (FnAlloc)symbol(m, "mod_alloc");
    release_item    = (FnFree)symbol(m, "mod_free");
    module    = (FnModule)symbol(m, "mod_module");
    duplicate = (FnDuplicate)symbol(m, "mod_duplicate");
    if (!alloc || !release_item || !module || !duplicate) { close_item(m); T_ASSERT(r, 0, "missing exports in %s", MOD_SHARED); }

    // 1) o modulo tem de enxergar a MESMA instancia
    module(of_module, (int)sizeof(of_module));
    if (duplicate(first, (int)sizeof(first))) { close_item(m); T_ASSERT(r, 0, "the module reported a duplicate (first in %s)", first); }
    if (strcmp(of_module, xplat_instance_module()) != 0)
    {
        char my[300]; snprintf(my, sizeof(my), "%s", xplat_instance_module());
        close_item(m);
        T_ASSERT(r, 0, "different modules: host '%s', module '%s'", my, of_module);
    }

    // 2) o que ele aloca tem de aparecer na conta do host
    memop_get_stats(&before);
    alloc(16, 4096);
    memop_get_stats(&after);
    allocated = after.alloc_count - before.alloc_count;

    memop_get_stats(&before);
    release_item(16);
    memop_get_stats(&after);
    didRelease = after.free_count - before.free_count;

    close_item(m);

    T_ASSERT(r, allocated >= 16, "the module allocations were not counted by the host (delta %llu)", allocated);
    T_ASSERT(r, didRelease >= 16, "the module frees were not counted by the host (delta %llu)", didRelease);
}

void test_shared_module_same_threads(TestResult* r)
{
    Module m;
    FnThreadRaises raises; FnThreadDown down;
    int before, with_thread, after, ok;

    t_start(r);
    SKIP_SE_XPLATBASE_STATIC(r);

    m = open_item(MOD_SHARED);
    T_ASSERT(r, m != 0, "could not load %s", MOD_SHARED);

    raises  = (FnThreadRaises)symbol(m, "mod_thread_up");
    down = (FnThreadDown)symbol(m, "mod_thread_down");
    if (!raises || !down) { close_item(m); T_ASSERT(r, 0, "missing thread exports"); }

    // A thread fica VIVA enquanto contamos: a versao anterior deste teste encerrava antes
    // de contar, o numero voltava ao mesmo e nao provava nada.
    before = count_threads();
    ok = raises();
    with_thread = count_threads();
    down();
    after = count_threads();

    close_item(m);

    T_ASSERT(r, ok, "the module could not create the thread");
    T_ASSERT(r, with_thread > before,
             "a thread created in the module did not show up in the host registry (%d -> %d)", before, with_thread);
    T_ASSERT(r, after <= before + 1, "the module thread did not leave the registry (%d -> %d)", before, after);
}

// ---- pool de tarefas --------------------------------------------------------
// Memoria era metade da pergunta; esta e a outra. A tarefa e do HOST, quem submete e o
// MODULO: se o pool fosse outro, ou nao rodaria, ou rodaria em thread que o host desconhece.

#define MAX_IDS 64

/* Nao ha "id de thread" na API; o registro guarda o handle nativo (Thread.Thr). Entao a
   comparacao e feita no termo de cada sistema. */
#ifdef _WIN32
  typedef DWORD IdNative;
  static IdNative id_current(void)                   { return GetCurrentThreadId(); }
  static int     id_of_registry(const Thread* t, IdNative id) { return GetThreadId(t->Thr) == id; }
#else
  typedef pthread_t IdNative;
  static IdNative id_current(void)                   { return pthread_self(); }
  static int     id_of_registry(const Thread* t, IdNative id) { return pthread_equal(t->Thr, id) != 0; }
#endif

static volatile long g_executed;
static IdNative      g_ids[MAX_IDS];
static xmutex_t      g_mtx_ids;
static int           g_mtx_ready;

static void task_of_host(void* arg)
{
    (void)arg;
    thread_mutex_lock(&g_mtx_ids);
    if (g_executed < MAX_IDS) g_ids[g_executed] = id_current();
    g_executed++;
    thread_mutex_unlock(&g_mtx_ids);
}

static IdNative g_searched;
static int      g_found;
static void search(const Thread* t, void* ctx)
{
    (void)ctx;
    if (t && id_of_registry(t, g_searched)) g_found = 1;
}

void test_module_uses_the_same_task_pool(TestResult* r)
{
    Module m;
    FnSubmits submits; FnPoolDims dims;
    int w_host = 0, c_host = 0, w_mod = -1, c_mod = -1, accepted, i, unknown = 0;
    const int COUNT = 32;

    t_start(r);
    SKIP_SE_XPLATBASE_STATIC(r);

    m = open_item(MOD_SHARED);
    T_ASSERT(r, m != 0, "could not load %s", MOD_SHARED);

    submits = (FnSubmits)symbol(m, "mod_submit");
    dims    = (FnPoolDims)symbol(m, "mod_pool_dims");
    if (!submits || !dims) { close_item(m); T_ASSERT(r, 0, "missing pool exports"); }

    if (!g_mtx_ready) { thread_mutex_init(&g_mtx_ids); g_mtx_ready = 1; }
    g_executed = 0;

    pool_dims(&w_host, &c_host);
    dims(&w_mod, &c_mod);

    accepted = submits(task_of_host, 0, COUNT);
    pool_wait_idle();

    // as threads que executaram tem de estar no registro do HOST
    for (i = 0; i < (int)g_executed && i < MAX_IDS; i++)
    {
        g_searched = g_ids[i]; g_found = 0;
        thread_enum(search, 0);
        if (!g_found) unknown++;
    }

    close_item(m);

    T_ASSERT(r, w_mod == w_host && c_mod == c_host,
             "the module sees another pool (host %d/%d, module %d/%d)", w_host, c_host, w_mod, c_mod);
    T_ASSERT(r, accepted == COUNT, "the pool refused tasks submitted by the module (%d of %d)", accepted, COUNT);
    T_ASSERT(r, (int)g_executed == COUNT,
             "tasks submitted by the module did not run (%d of %d)", (int)g_executed, COUNT);
    T_ASSERT(r, unknown == 0,
             "%d task(s) ran on a thread outside the host registry", unknown);
}

// ---- NEGATIVO ---------------------------------------------------------------

void test_duplicate_is_reported(TestResult* r)
{
    Module m;
    FnDuplicate verify;
    char first[300] = { 0 };
    int dup;

    t_start(r);

    // O xplatbase se inicializa na CARGA do modulo, entao a politica precisa estar definida
    // ANTES: sem isto, a copia duplicada abortaria o processo (o padrao em Debug).
    environment("XPLATBASE_DUPLICATE_FATAL", "0");

    m = open_item(MOD_DUPLICATE);
    T_ASSERT(r, m != 0, "could not load %s", MOD_DUPLICATE);

    verify = (FnDuplicate)symbol(m, "dup_verify");
    if (!verify) { close_item(m); T_ASSERT(r, 0, "export 'dup_verify' missing"); }

    dup = verify(first, (int)sizeof(first));
    close_item(m);

    T_ASSERT(r, dup == 1,
             "the SECOND instance went unnoticed (the module reported coming from '%s')", first);
    T_ASSERT(r, first[0] != '\0', "the report did not say where the first instance came from");
}

// Only the SECOND copy learns about the duplicate from xplat_instance_check; the host, which is the
// first, sees it in the list. That is where the server's warning in the log comes from (appserver_memory.h).
void test_host_sees_the_second_instance(TestResult* r)
{
    XplatInstanceInfo all[16];
    char text[200], self[200], json[4096];
    Module m;
    int before, after, i, mine = 0, his = -1;

    t_start(r);
    environment("XPLATBASE_DUPLICATE_FATAL", "0");

    before = xplat_instance_list(all, 16);
    T_ASSERT(r, before >= 1, "empty list");
    for (i = 0; i < before && i < 16; i++) mine += all[i].Identity == xplat_instance_id();
    T_ASSERT(r, mine == 1, "this copy is %d times in the list of %d", mine, before);

    app_memory_instances(self, sizeof(self));
    T_ASSERT(r, strstr(self, "+0x") && strstr(self, "(0x"), "address not readable: '%s'", self);

    m = open_item(MOD_DUPLICATE);
    T_ASSERT(r, m != 0, "could not load %s", MOD_DUPLICATE);
    after = xplat_instance_list(all, 16);
    for (i = 0; i < after && i < 16; i++) if (strstr(all[i].Module, "mod_duplicate")) his = i;
    if (his >= 0) xplat_instance_text(&all[his], text, (int)sizeof(text));
    app_memory_instances_json(json, sizeof(json));
    close_item(m);

    T_ASSERT(r, his > 0 && after >= 2, "the host does not see the second one: %d instance(s)", after);
    T_ASSERT(r, strstr(text, "mod_duplicate") && strstr(text, "+0x"), "the second one: '%s'", text);
    T_ASSERT(r, all[his].Identity != xplat_instance_id(), "the two have the same address");
    T_ASSERT(r, strstr(json, "\"count\":") && strstr(json, "mod_duplicate"), "json: %.300s", json);
    T_ASSERT(r, app_memory_instances_json(json, 60) == 0 && !json[0], "what does not fit has to come back empty");

    // loaded again at the same place, it does not count twice
    for (i = 0; i < 3; i++) { m = open_item(MOD_DUPLICATE); if (m) close_item(m); }
    T_ASSERT(r, xplat_instance_list(0, 0) <= 16, "the list grew past its limit");
}

// ---- ciclo -------------------------------------------------------------------
// Carregar e descarregar repetidamente e o que expoe acumulo: thread que nao morre,
// handle que nao fecha, memoria que nao volta. Foi assim que apareceram, nesta preparacao,
// o travamento do executor de testes e a morte no FreeLibrary.

static unsigned handles_of_process(void)
{
#ifdef _WIN32
    DWORD n = 0;
    return GetProcessHandleCount(GetCurrentProcess(), &n) ? (unsigned)n : 0u;
#else
    return 0u;   /* no Linux a contagem equivalente nao e necessaria para este teste */
#endif
}

void test_load_unload_cycle(TestResult* r)
{
    const int CYCLES = 50;
    MemPoolStats before, after;
    long long live_before, live_after;
    int threads_before, threads_after, i;
    unsigned handles_before, handles_after;

    t_start(r);

    /* uma carga antes de medir: a primeira traz custo unico (cache do carregador) */
    { Module m = open_item(MOD_SHARED); if (m) close_item(m); }

    memop_get_stats(&before);
    live_before   = (long long)before.alloc_count - (long long)before.free_count;
    threads_before = count_threads();
    handles_before = handles_of_process();

    for (i = 0; i < CYCLES; i++)
    {
        Module m = open_item(MOD_SHARED);
        FnAlloc alloc; FnFree release_item;
        if (!m) T_ASSERT(r, 0, "failed to load the module in cycle %d", i);
        alloc  = (FnAlloc)symbol(m, "mod_alloc");
        release_item = (FnFree)symbol(m, "mod_free");
        if (alloc && release_item) { alloc(8, 2048); release_item(8); }
        close_item(m);
    }

    memop_get_stats(&after);
    live_after   = (long long)after.alloc_count - (long long)after.free_count;
    threads_after = count_threads();
    handles_after = handles_of_process();

    T_ASSERT(r, threads_after <= threads_before + 1,
             "threads grew over %d cycles: %d -> %d", CYCLES, threads_before, threads_after);
    T_ASSERT(r, live_after <= live_before + 16,
             "live memory grew over %d cycles: %lld -> %lld", CYCLES, live_before, live_after);
    if (handles_before > 0)
        T_ASSERT(r, handles_after <= handles_before + 8,
                 "handles grew over %d cycles: %u -> %u", CYCLES, handles_before, handles_after);
}
