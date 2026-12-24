//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Pista: ver lane.h.

#include "lane.h"
#include "xplatbase.h"   // thread_create (thread gerenciada: o memory_pool conhece) e xmutex_t
#include <stdlib.h>

#ifdef _WIN32
  typedef CONDITION_VARIABLE LaneCond;
  static void cond_init(LaneCond* c)              { InitializeConditionVariable(c); }
  static void cond_wait(LaneCond* c, xmutex_t* m) { SleepConditionVariableCS(c, m, INFINITE); }
  static void cond_wake(LaneCond* c)            { WakeConditionVariable(c); }
  static void cond_wake_all(LaneCond* c)             { WakeAllConditionVariable(c); }
  static void cond_destroy(LaneCond* c)            { (void)c; }
#else
  #include <pthread.h>
  typedef pthread_cond_t LaneCond;
  static void cond_init(LaneCond* c)              { pthread_cond_init(c, 0); }
  static void cond_wait(LaneCond* c, xmutex_t* m) { pthread_cond_wait(c, m); }
  static void cond_wake(LaneCond* c)            { pthread_cond_signal(c); }
  static void cond_wake_all(LaneCond* c)             { pthread_cond_broadcast(c); }
  static void cond_destroy(LaneCond* c)            { pthread_cond_destroy(c); }
#endif

typedef struct Work { void (*Fn)(void*); void* Arg; struct Work* Next; } Work;

struct Lane
{
    xmutex_t  Lock;
    LaneCond HasWork;          // ha trabalho na fila
    Work *Head, *Tail;
    int       Queued;
    int       Threads, Idle, Max;
    bool      Stop;
    Thread**  Workers;
};

static xthread_result_t lane_thread(void* arg)
{
    Lane* p = (Lane*)arg;
    thread_mutex_lock_inline(&p->Lock);
    for (;;)
    {
        while (!p->Head && !p->Stop)
        {
            p->Idle++;
            cond_wait(&p->HasWork, &p->Lock);   // dorme no sistema: zero CPU ate chegar trabalho
            p->Idle--;
        }
        if (!p->Head && p->Stop) break;
        Work* t = p->Head;
        p->Head = t->Next;
        if (!p->Head) p->Tail = 0;
        p->Queued--;
        thread_mutex_unlock_inline(&p->Lock);

        t->Fn(t->Arg);
        memop_free_raw(t);

        thread_mutex_lock_inline(&p->Lock);
    }
    thread_mutex_unlock_inline(&p->Lock);
    return (xthread_result_t)0;
}

Lane* lane_create(int max_threads)
{
    Lane* p = (Lane*)memop_calloc_raw(1, sizeof(Lane));
    if (!p) return 0;
    thread_mutex_init_inline(&p->Lock);
    cond_init(&p->HasWork);
    p->Max = max_threads > 0 ? max_threads : 1;
    p->Workers = (Thread**)memop_calloc_raw((uint64)p->Max, sizeof(Thread*));
    if (!p->Workers) { cond_destroy(&p->HasWork); thread_mutex_destroy_inline(&p->Lock); memop_free_raw(p); return 0; }
    return p;
}

bool lane_submit(Lane* p, void (*fn)(void*), void* arg)
{
    if (!p || !fn) return false;
    Work* t = (Work*)memop_alloc_raw(sizeof(Work));
    if (!t) return false;
    t->Fn = fn; t->Arg = arg; t->Next = 0;
    thread_mutex_lock_inline(&p->Lock);
    if (p->Stop) { thread_mutex_unlock_inline(&p->Lock); memop_free_raw(t); return false; }
    // Create under the queue lock: shutdown never observes an unrecorded worker handle.
    if (p->Idle == 0 && p->Threads < p->Max)
    {
        int st = 0;
        Thread* worker = thread_create(lane_thread, p, &st);
        if (worker) p->Workers[p->Threads++] = worker;
        else if (p->Threads == 0) { thread_mutex_unlock_inline(&p->Lock); memop_free_raw(t); return false; }
    }
    if (p->Tail) p->Tail->Next = t; else p->Head = t;
    p->Tail = t; p->Queued++;
    cond_wake(&p->HasWork);
    thread_mutex_unlock_inline(&p->Lock);
    return true;
}

void lane_destroy(Lane* p)
{
    if (!p) return;
    thread_mutex_lock_inline(&p->Lock);
    p->Stop = true;
    cond_wake_all(&p->HasWork);
    thread_mutex_unlock_inline(&p->Lock);
    for (int i = 0; i < p->Threads; i++) thread_join(&p->Workers[i]);
    memop_free_raw(p->Workers);
    cond_destroy(&p->HasWork);
    thread_mutex_destroy_inline(&p->Lock);
    memop_free_raw(p);
}

int lane_threads(Lane* p) { thread_mutex_lock_inline(&p->Lock); int n = p->Threads; thread_mutex_unlock_inline(&p->Lock); return n; }
int lane_queued(Lane* p) { thread_mutex_lock_inline(&p->Lock); int n = p->Queued; thread_mutex_unlock_inline(&p->Lock); return n; }
