//  Modulo auxiliar do teste POSITIVO: uma biblioteca carregada em tempo de execucao que
//  consome o xplatbase COMPARTILHADO. Se a instancia for mesmo unica, o que este modulo
//  aloca aparece na contabilidade lida pelo host, e a thread que ele cria aparece no
//  registro de threads do host.
//
//  E o cenario do plugin de codec, reduzido ao essencial.

#include "xplatbase.h"
#include "memory_pool.h"
#include "thread_handler.h"
#include "thread_pool.h"
#include "thread_wait.h"
#include <string.h>
#include <stdio.h>

#ifdef _WIN32
  #define EXPORT __declspec(dllexport)
#else
  #define EXPORT __attribute__((visibility("default")))
#endif

#define MAX_BLOCKS 64

static void*  g_blocks[MAX_BLOCKS];
static Thread* g_thread;
static xwait_t g_leave;              // sinal para a thread terminar
static volatile int g_shutdown;

EXPORT void mod_alloc(int nblocks, unsigned long long size)
{
    int i;
    for (i = 0; i < nblocks && i < MAX_BLOCKS; i++) g_blocks[i] = memop_alloc_raw((uint64)size);
}

EXPORT void mod_free(int nblocks)
{
    int i;
    for (i = 0; i < nblocks && i < MAX_BLOCKS; i++) { memop_free_raw(g_blocks[i]); g_blocks[i] = 0; }
}

EXPORT void mod_module(char* out, int tam)
{
    snprintf(out, (size_t)tam, "%s", xplat_instance_module());
}

EXPORT int mod_duplicate(char* first_item, int tam)
{
    XplatInstanceInfo first;
    int dup = xplat_instance_check(&first);
    if (dup && first_item) snprintf(first_item, (size_t)tam, "%s", first.Module);
    return dup;
}

// ---- thread que fica VIVA ---------------------------------------------------
// O teste anterior criava e encerrava a thread antes de contar, e o registro voltava ao
// mesmo numero -- nao provava nada. Aqui a thread espera o sinal, entao da para contar
// com ela viva.

static xthread_result_t body(void* arg)
{
    (void)arg;
    while (!g_shutdown)
    {
        thread_wait_prepare_inline(&g_leave);
        if (g_shutdown) break;
        thread_wait_sleep_for_inline(&g_leave, 20000);
    }
    return (xthread_result_t)0;
}

EXPORT int mod_thread_up(void)
{
    int st = 0;
    if (g_thread) return 1;
    g_shutdown = 0;
    memset((void*)&g_leave, 0, sizeof(g_leave));
    g_thread = thread_create(body, 0, &st);
    return g_thread != 0;
}

EXPORT void mod_thread_down(void)
{
    if (!g_thread) return;
    g_shutdown = 1;
    thread_wait_wake_inline(&g_leave);
    thread_join(&g_thread);
    g_thread = 0;
}

// ---- pool de TAREFAS --------------------------------------------------------
// A outra metade da pergunta: memoria E task. O host passa a propria funcao; se o pool for
// o mesmo, ela roda em um worker que o host conhece.

EXPORT int mod_submit(void (*fn)(void*), void* arg, int nthreads)
{
    int i, accepted = 0;
    for (i = 0; i < nthreads; i++) if (pool_submit((pool_task_fn)fn, arg)) accepted++;
    return accepted;
}

EXPORT void mod_pool_dims(int* workers, int* core)
{
    pool_dims(workers, core);
}
