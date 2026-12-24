//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Pista: ver pista.h.

#include "pista.h"
#include "xplatbase.h"   // thread_create (thread gerenciada: o memory_pool conhece) e xmutex_t
#include <stdlib.h>

#ifdef _WIN32
  typedef CONDITION_VARIABLE PistaCond;
  static void cond_init(PistaCond* c)              { InitializeConditionVariable(c); }
  static void cond_espera(PistaCond* c, xmutex_t* m) { SleepConditionVariableCS(c, m, INFINITE); }
  static void cond_acorda(PistaCond* c)            { WakeConditionVariable(c); }
  static void cond_todos(PistaCond* c)             { WakeAllConditionVariable(c); }
  static void cond_libera(PistaCond* c)            { (void)c; }
#else
  #include <pthread.h>
  typedef pthread_cond_t PistaCond;
  static void cond_init(PistaCond* c)              { pthread_cond_init(c, 0); }
  static void cond_espera(PistaCond* c, xmutex_t* m) { pthread_cond_wait(c, m); }
  static void cond_acorda(PistaCond* c)            { pthread_cond_signal(c); }
  static void cond_todos(PistaCond* c)             { pthread_cond_broadcast(c); }
  static void cond_libera(PistaCond* c)            { pthread_cond_destroy(c); }
#endif

typedef struct Trabalho { void (*Fn)(void*); void* Arg; struct Trabalho* Prox; } Trabalho;

struct Pista
{
    xmutex_t  Lock;
    PistaCond Tem;          // ha trabalho na fila
    Trabalho *Cab, *Cauda;
    int       NaFila;
    int       Threads, Livres, Max;
    bool      Parar;
    Thread**  Workers;
};

static xthread_result_t pista_thread(void* arg)
{
    Pista* p = (Pista*)arg;
    thread_mutex_lock_inline(&p->Lock);
    for (;;)
    {
        while (!p->Cab && !p->Parar)
        {
            p->Livres++;
            cond_espera(&p->Tem, &p->Lock);   // dorme no sistema: zero CPU ate chegar trabalho
            p->Livres--;
        }
        if (!p->Cab && p->Parar) break;
        Trabalho* t = p->Cab;
        p->Cab = t->Prox;
        if (!p->Cab) p->Cauda = 0;
        p->NaFila--;
        thread_mutex_unlock_inline(&p->Lock);

        t->Fn(t->Arg);
        memop_free_raw(t);

        thread_mutex_lock_inline(&p->Lock);
    }
    thread_mutex_unlock_inline(&p->Lock);
    return (xthread_result_t)0;
}

Pista* pista_criar(int max_threads)
{
    Pista* p = (Pista*)memop_calloc_raw(1, sizeof(Pista));
    if (!p) return 0;
    thread_mutex_init_inline(&p->Lock);
    cond_init(&p->Tem);
    p->Max = max_threads > 0 ? max_threads : 1;
    p->Workers = (Thread**)memop_calloc_raw((uint64)p->Max, sizeof(Thread*));
    if (!p->Workers) { cond_libera(&p->Tem); thread_mutex_destroy_inline(&p->Lock); memop_free_raw(p); return 0; }
    return p;
}

bool pista_submeter(Pista* p, void (*fn)(void*), void* arg)
{
    if (!p || !fn) return false;
    Trabalho* t = (Trabalho*)memop_alloc_raw(sizeof(Trabalho));
    if (!t) return false;
    t->Fn = fn; t->Arg = arg; t->Prox = 0;
    thread_mutex_lock_inline(&p->Lock);
    if (p->Parar) { thread_mutex_unlock_inline(&p->Lock); memop_free_raw(t); return false; }
    // Create under the queue lock: shutdown never observes an unrecorded worker handle.
    if (p->Livres == 0 && p->Threads < p->Max)
    {
        int st = 0;
        Thread* worker = thread_create(pista_thread, p, &st);
        if (worker) p->Workers[p->Threads++] = worker;
        else if (p->Threads == 0) { thread_mutex_unlock_inline(&p->Lock); memop_free_raw(t); return false; }
    }
    if (p->Cauda) p->Cauda->Prox = t; else p->Cab = t;
    p->Cauda = t; p->NaFila++;
    cond_acorda(&p->Tem);
    thread_mutex_unlock_inline(&p->Lock);
    return true;
}

void pista_destruir(Pista* p)
{
    if (!p) return;
    thread_mutex_lock_inline(&p->Lock);
    p->Parar = true;
    cond_todos(&p->Tem);
    thread_mutex_unlock_inline(&p->Lock);
    for (int i = 0; i < p->Threads; i++) thread_join(&p->Workers[i]);
    memop_free_raw(p->Workers);
    cond_libera(&p->Tem);
    thread_mutex_destroy_inline(&p->Lock);
    memop_free_raw(p);
}

int pista_threads(Pista* p) { thread_mutex_lock_inline(&p->Lock); int n = p->Threads; thread_mutex_unlock_inline(&p->Lock); return n; }
int pista_na_fila(Pista* p) { thread_mutex_lock_inline(&p->Lock); int n = p->NaFila; thread_mutex_unlock_inline(&p->Lock); return n; }
