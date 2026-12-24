//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  CAMADA 3 (aplicacao): topicos (publica/assina, com estado retido) e jobs (trabalho longo,
//  um por chave, que publica no topico de mesmo nome).
//
//  O problema que resolvem: um processamento de video durava minutos DENTRO do handler, que
//  segurava a thread e a conexao escrevendo SSE no socket. Se o navegador recarregava, o
//  fluxo se perdia (o job continuava, ninguem mais via), e cada acompanhante custava uma
//  thread. Agora:
//
//    - o job roda na pista longa e so PUBLICA ("start", "progress", "done"...);
//    - quem quer acompanhar ASSINA: a rota e curta, retorna na hora, e a conexao fica aberta
//      no reator sem thread nenhuma;
//    - quem assina recebe primeiro o RETIDO: tudo o que acumula (start, track-done, done,
//      error) na ordem, e o ultimo valor de cada slot que substitui (progresso por pista).
//      Recarregar a pagina no meio do job mostra o estado atual e segue dali;
//    - fim do job: o topico encerra, os fluxos fecham; o retido fica RETENTION_MS para quem
//      chegar atrasado (ex.: reconectou logo depois do "done").

#include "../include/appserver.h"
#include "server_type.h"
#include "http/http_channel.h"
#include "http/http_connection.h"
#include "atomics.h"
#include "memory_pool.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
  static long long now_ms(void) { return (long long)GetTickCount64(); }
#else
  #include <time.h>
  static long long now_ms(void)
  {
      struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
      return (long long)t.tv_sec * 1000LL + t.tv_nsec / 1000000;
  }
#endif

#define RETENTION_MS (5 * 60 * 1000)

typedef struct Item { char* Slot; char* Text; struct Item* Next; } Item;

typedef struct Topic
{
    char*          Name;
    Item          *Accumulated, *AccumulatedTail;   // em ordem de publicacao
    Item*          Replaceable;            // um por slot
    AppChannel**     Subscribers;
    int            SubscriberCount, SubscriberCap;
    bool           Ended;
    long long      EndedAt;
    bool           JobRunning;
    struct Topic* Next;
}
Topic;

struct AppJob
{
    AppServerInfo* Srv;
    char*          Key;
    AppJobFn       Fn;
    void*          Arg;
    void         (*Release)(void*);
};

// ---- memoria (memory_pool do xplatbase: liberar de outra thread e suportado) -----------------

static char* copy_str(const char* s) { if (!s) return 0; size_t n = strlen(s) + 1; char* d = (char*)memop_alloc_raw(n); if (d) memcpy(d, s, n); return d; }

static void items_free(Item* i) { while (i) { Item* p = i->Next; memop_free_raw(i->Slot); memop_free_raw(i->Text); memop_free_raw(i); i = p; } }

static void clear_retained(Topic* t)
{
    items_free(t->Accumulated); items_free(t->Replaceable);
    t->Accumulated = t->AccumulatedTail = t->Replaceable = 0;
}

// ---- registro (sob TopicsLock) ---------------------------------------------------------------

static void close_subscribers(Topic* t)
{
    for (int i = 0; i < t->SubscriberCount; i++) app_channel_close(t->Subscribers[i]);
    t->SubscriberCount = 0;
}

// Tira topicos encerrados ha mais de RETENTION_MS, sem ninguem.
static void purge_topics(AppServerInfo* s)
{
    long long now = now_ms();
    Topic** pp = (Topic**)&s->Topics;
    while (*pp)
    {
        Topic* t = *pp;
        if (t->Ended && !t->JobRunning && t->SubscriberCount == 0 && now - t->EndedAt > RETENTION_MS)
        {
            *pp = t->Next;
            clear_retained(t); memop_free_raw(t->Subscribers); memop_free_raw(t->Name); memop_free_raw(t);
            continue;
        }
        pp = &t->Next;
    }
}

static Topic* find_topic(AppServerInfo* s, const char* name, bool create_new)
{
    for (Topic* t = (Topic*)s->Topics; t; t = t->Next) if (!strcmp(t->Name, name)) return t;
    if (!create_new) return 0;
    purge_topics(s);
    Topic* t = (Topic*)memop_calloc_raw(1, sizeof(Topic));
    if (!t) return 0;
    t->Name = copy_str(name);
    t->Next = (Topic*)s->Topics;
    s->Topics = t;
    return t;
}

// Tira da lista os assinantes cuja conexao caiu (o envio falhou ou a conexao fechou).
static void trim_topic(Topic* t)
{
    int j = 0;
    for (int i = 0; i < t->SubscriberCount; i++)
    {
        if (app_channel_active(t->Subscribers[i])) t->Subscribers[j++] = t->Subscribers[i];
        else app_channel_close(t->Subscribers[i]);
    }
    t->SubscriberCount = j;
}

static bool send_item(AppChannel* k, const Item* it) { return app_channel_event(k, 0, it->Text); }

// ---- entrega -------------------------------------------------------------------------------
// O evento vem formatado uma vez; para cada assinante e um net_send: um send() que nao
// bloqueia (o que o socket nao aceitar vai para a fila daquele cliente, que o reator escoa).
//
// A mesma regra do reator: quem publica entrega ele mesmo ate Config.SseTurnUs. Poucos
// assinantes cabem nisso e nenhuma thread acorda (bateria). Passou do tempo: o custo medido
// por envio diz quantos assinantes cabem numa pista (limitado por SseMaxPerLane), o resto e
// dividido em pistas e vai ao pool -- e quem publica continua pegando pistas tambem.
//
// So retorna com TODAS as pistas entregues, ainda sob TopicsLock: o proximo evento do topico
// nao comeca antes deste acabar (a ordem por assinante se mantem), nenhum canal e fechado no
// meio de um envio, e nao se forma fila de eventos: com muitos assinantes, quem publica espera
// a entrega (pressao para tras), nao empilha.
//
// Tarefa que so roda depois que as pistas acabaram nao toca em canal nem no evento: pega
// nada e solta a referencia. Por isso a Entrega vive no heap, contada.

#define SSE_HELPERS_MAX 8   // tarefas por evento, alem de quem publica

#ifdef _WIN32
  static long long now_us(void)
  {
      static LARGE_INTEGER f; LARGE_INTEGER c;
      if (!f.QuadPart) QueryPerformanceFrequency(&f);
      QueryPerformanceCounter(&c);
      return (long long)(c.QuadPart / f.QuadPart) * 1000000LL + (long long)((c.QuadPart % f.QuadPart) * 1000000LL / f.QuadPart);
  }
  static void yield_thread(void) { SwitchToThread(); }
#else
  #include <sched.h>
  static long long now_us(void)
  {
      struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
      return (long long)t.tv_sec * 1000000LL + t.tv_nsec / 1000;
  }
  static void yield_thread(void) { sched_yield(); }
#endif

typedef struct Delivery
{
    xmutex_t    Lock;
    AppChannel**  Subscribers;        // valido enquanto quem publica nao retorna (segura TopicsLock)
    int         N, K;       // assinantes; tamanho da pista
    int         Next;       // primeiro assinante ainda sem pista
    int         InProgress;    // pistas sendo entregues agora
    int         Refs;       // quem publica + tarefas que ainda nao sairam
    const byte* D;
    int         Size;
}
Delivery;

static bool take_lane(Delivery* e, int* start, int* end)
{
    thread_mutex_lock_inline(&e->Lock);
    bool ok = e->Next < e->N;
    if (ok) { *start = e->Next; *end = e->Next + e->K < e->N ? e->Next + e->K : e->N; e->Next = *end; e->InProgress++; }
    thread_mutex_unlock_inline(&e->Lock);
    return ok;
}

static void deliver_lanes(Delivery* e)
{
    int start, end;
    while (take_lane(e, &start, &end))
    {
        for (int i = start; i < end; i++) http_channel_send_ready(e->Subscribers[i], e->D, e->Size);
        thread_mutex_lock_inline(&e->Lock);
        e->InProgress--;
        thread_mutex_unlock_inline(&e->Lock);
    }
}

static void release_delivery(Delivery* e)
{
    thread_mutex_lock_inline(&e->Lock);
    int r = --e->Refs;
    thread_mutex_unlock_inline(&e->Lock);
    if (r == 0) { thread_mutex_destroy_inline(&e->Lock); memop_free_raw(e); }
}

static void lane_task(void* arg) { Delivery* e = (Delivery*)arg; deliver_lanes(e); release_delivery(e); }

static void deliver(AppServerInfo* s, AppChannel** subscribers, int n, const byte* d, int data_len)
{
    int budget = s->Config.SseTurnUs;
    long long t0 = now_us();
    int i = 0;
    while (i < n)
    {
        http_channel_send_ready(subscribers[i++], d, data_len);
        if (budget > 0 && now_us() - t0 >= budget) break;
    }
    if (i >= n) return;

    // assinantes por pista: os que cabem no mesmo orcamento, pelo custo medido ate aqui
    long long elapsed_us = now_us() - t0;
    int k = elapsed_us > 0 ? (int)((long long)budget * i / elapsed_us) : i;
    int max = s->Config.SseMaxPerLane;
    if (max > 0 && k > max) k = max;
    if (k < 1) k = 1;
    int remaining = n - i;
    int helpers = (remaining + k - 1) / k - 1;   // quem publica tambem pega uma pista
    if (helpers > SSE_HELPERS_MAX) helpers = SSE_HELPERS_MAX;
    Delivery* e = helpers > 0 ? (Delivery*)memop_calloc_raw(1, sizeof(Delivery)) : 0;
    if (!e)
    {
        for (; i < n; i++) http_channel_send_ready(subscribers[i], d, data_len);
        return;
    }
    thread_mutex_init_inline(&e->Lock);
    e->Subscribers = subscribers + i; e->N = remaining; e->K = k; e->D = d; e->Size = data_len;
    e->Refs = 1 + helpers;
    ThreadPool* p = s->Config.Pool;
    int sent_lanes = 0;
    for (int a = 0; a < helpers; a++)
        if (p ? pool_submit_relative(p, lane_task, e) : pool_submit(lane_task, e)) sent_lanes++;
    if (sent_lanes < helpers)
    {
        thread_mutex_lock_inline(&e->Lock);
        e->Refs -= helpers - sent_lanes;
        thread_mutex_unlock_inline(&e->Lock);
    }
    atomic_add_inline(&s->SseLanes, sent_lanes);

    deliver_lanes(e);
    // as pistas que outras threads pegaram ainda podem estar enviando: espera (sao curtas,
    // no maximo um orcamento cada)
    for (int turn = 0;; turn++)
    {
        thread_mutex_lock_inline(&e->Lock);
        bool done = e->InProgress == 0;
        thread_mutex_unlock_inline(&e->Lock);
        if (done) break;
        if (turn < 64) xcpu_pause(); else yield_thread();
    }
    release_delivery(e);
}

// ---- API ------------------------------------------------------------------------------------

void app_publish(AppServerInfo* s, const char* topic_name, const char* slot, const char* data)
{
    if (!s || !topic_name || !data) return;
    thread_mutex_lock_inline(&s->TopicsLock);
    Topic* t = find_topic(s, topic_name, true);
    if (t && !t->Ended)
    {
        // retem
        Item* it = 0;
        if (slot)
        {
            for (it = t->Replaceable; it; it = it->Next) if (!strcmp(it->Slot, slot)) break;
            if (it) { memop_free_raw(it->Text); it->Text = copy_str(data); }
            else { it = (Item*)memop_calloc_raw(1, sizeof(Item)); if (it) { it->Slot = copy_str(slot); it->Text = copy_str(data); it->Next = t->Replaceable; t->Replaceable = it; } }
        }
        else
        {
            it = (Item*)memop_calloc_raw(1, sizeof(Item));
            if (it) { it->Text = copy_str(data); if (t->AccumulatedTail) t->AccumulatedTail->Next = it; else t->Accumulated = it; t->AccumulatedTail = it; }
        }
        // entrega: o evento e formatado UMA vez e o mesmo buffer vai a todos (net_send nao
        // bloqueia: o que o socket de um cliente lento nao aceitar fica na fila dele)
        if (t->SubscriberCount > 0)
        {
            ResourceBuffer ev; resource_buffer_init(&ev);
            http_channel_format(&ev, 0, data);
            deliver(s, t->Subscribers, t->SubscriberCount, ev.Data, ev.Length);
            resource_buffer_release(&ev, true);
            trim_topic(t);
        }
    }
    thread_mutex_unlock_inline(&s->TopicsLock);
}

bool app_subscribe(Message* request, const char* topic_name)
{
    if (!request || !request->Client || !topic_name) return false;
    AppServerInfo* s = request->Client->Server;
    AppChannel* k = app_channel_sse(request);
    if (!k) return false;
    http_channel_detach(request);   // o topico guarda o canal: o handler pode retornar

    thread_mutex_lock_inline(&s->TopicsLock);
    Topic* t = find_topic(s, topic_name, true);
    if (!t) { thread_mutex_unlock_inline(&s->TopicsLock); app_channel_close(k); return false; }
    // estado retido: o que acumula, em ordem, depois o ultimo de cada slot
    for (Item* it = t->Accumulated; it; it = it->Next) send_item(k, it);
    for (Item* it = t->Replaceable; it; it = it->Next) send_item(k, it);
    if (t->Ended)
    {
        thread_mutex_unlock_inline(&s->TopicsLock);
        app_channel_close(k);   // ja acabou: quem chegou atrasado recebe o retido e o fim
        return true;
    }
    if (t->SubscriberCount == t->SubscriberCap)
    {
        int cap = t->SubscriberCap ? t->SubscriberCap * 2 : 8;
        AppChannel** n = (AppChannel**)memop_realloc_raw(t->Subscribers, (size_t)cap * sizeof(AppChannel*));
        if (!n) { thread_mutex_unlock_inline(&s->TopicsLock); app_channel_close(k); return false; }
        t->Subscribers = n; t->SubscriberCap = cap;
    }
    t->Subscribers[t->SubscriberCount++] = k;
    thread_mutex_unlock_inline(&s->TopicsLock);
    return true;
}

void app_topic_close(AppServerInfo* s, const char* topic_name)
{
    thread_mutex_lock_inline(&s->TopicsLock);
    Topic* t = find_topic(s, topic_name, false);
    if (t && !t->Ended)
    {
        t->Ended = true;
        t->EndedAt = now_ms();
        close_subscribers(t);
    }
    thread_mutex_unlock_inline(&s->TopicsLock);
}

int app_topic_subscribers(AppServerInfo* s, const char* topic_name)
{
    thread_mutex_lock_inline(&s->TopicsLock);
    Topic* t = find_topic(s, topic_name, false);
    if (t) trim_topic(t);
    int n = t ? t->SubscriberCount : 0;
    thread_mutex_unlock_inline(&s->TopicsLock);
    return n;
}

int app_topic_lanes(AppServerInfo* s) { return s ? atomic_get_inline(&s->SseLanes) : 0; }

// ---- jobs -----------------------------------------------------------------------------------

const char* app_job_key(AppJob* job) { return job ? job->Key : 0; }

void app_job_publish(AppJob* job, const char* slot, const char* data)
{
    if (job) app_publish(job->Srv, job->Key, slot, data);
}

bool app_job_running(AppServerInfo* s, const char* key)
{
    thread_mutex_lock_inline(&s->TopicsLock);
    Topic* t = find_topic(s, key, false);
    bool r = t && t->JobRunning;
    thread_mutex_unlock_inline(&s->TopicsLock);
    return r;
}

static void job_run(void* arg)
{
    AppJob* j = (AppJob*)arg;
    AppServerInfo* s = j->Srv;
    // job e trabalho pesado (video): com o servidor em economia, o pool fica em performance
    // enquanto ele roda (contado: varios jobs ao mesmo tempo nao se atropelam)
    bool perf = s->Config.JobsInPerformance;
    if (perf) app_performance_profile_begin(s);
    j->Fn(j, j->Arg);
    if (perf) app_performance_profile_end(s);

    thread_mutex_lock_inline(&s->TopicsLock);
    Topic* t = find_topic(s, j->Key, false);
    if (t) t->JobRunning = false;
    thread_mutex_unlock_inline(&s->TopicsLock);
    app_topic_close(s, j->Key);

    if (j->Release) j->Release(j->Arg);
    memop_free_raw(j->Key);
    memop_free_raw(j);
}

bool app_job_start(AppServerInfo* s, const char* key, AppJobFn fn, void* arg, void (*release_arg)(void*))
{
    if (!s || !key || !fn || atomic_get_inline(&s->ShuttingDown)) { if (release_arg) release_arg(arg); return false; }
    thread_mutex_lock_inline(&s->TopicsLock);
    Topic* t = find_topic(s, key, true);
    if (!t || t->JobRunning)
    {
        thread_mutex_unlock_inline(&s->TopicsLock);
        if (release_arg) release_arg(arg);
        return false;   // um por chave: quem pediu de novo so assina o que ja esta rodando
    }
    // rodada nova: o retido da anterior sai (quem ja assinava continua, agora vendo esta)
    clear_retained(t);
    t->Ended = false;
    t->JobRunning = true;
    thread_mutex_unlock_inline(&s->TopicsLock);

    AppJob* j = (AppJob*)memop_calloc_raw(1, sizeof(AppJob));
    j->Srv = s; j->Key = copy_str(key); j->Fn = fn; j->Arg = arg; j->Release = release_arg;
    if (!http_long_lane(s, job_run, j)) job_run(j);
    return true;
}

// Only after the long queue has drained and the reactor has stopped: no publisher or
// subscriber can race these lists. Channels still retain closed network connections.
void app_topics_release(AppServerInfo* s)
{
    Topic* t = (Topic*)s->Topics;
    s->Topics = 0;
    while (t)
    {
        Topic* next = t->Next;
        close_subscribers(t); clear_retained(t);
        memop_free_raw(t->Subscribers); memop_free_raw(t->Name); memop_free_raw(t);
        t = next;
    }
}
