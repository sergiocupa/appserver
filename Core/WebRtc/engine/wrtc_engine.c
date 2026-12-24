//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 4 (motor): o motor (thread de rede, tarefas no pool, eventos). Ver o .h e o
//  wrtc_engine_peer.h.
//
//  Thread de rede, a cada volta:
//      comandos da fila (registra/remove/troca/prazo/para) -> temporizadores vencidos -> marca
//      que vai dormir, confere a fila de comandos de novo (cerca seq_cst entre as duas coisas) ->
//      poll nos sockets das sessoes + o socket de despertar, ate o proximo prazo -> le o que esta
//      pronto para buffers livres e os poe na fila de cada sessao, acordando a tarefa dela.
//  Quem poe comando na fila (aplicacao ou tarefa) faz o inverso: poe, cerca, e se a thread de
//  rede estava dormindo manda um byte ao socket de despertar. O poll so espera sockets, por isso
//  o despertar e um socket UDP em loopback (e nao o thread_wait).

#include "engine/wrtc_engine_peer.h"
#include "base/wrtc_timer.h"
#include "base/wrtc_time.h"
#include "base/wrtc_log.h"
#include "thread_pool.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcEngine");
static WrtcCounter g_network = WRTC_COUNTER("WrtcEngine net");   /* a thread de rede viva (nasce antes de criar, morre no fim dela) */

enum { CMD_REGISTER = 1, CMD_REMOVE, CMD_CHANGE_SOCKS, CMD_DEADLINE, CMD_STOP };
typedef struct Command { int type; WrtcEnginePeer* p; } Command;
typedef struct EvQueue { WrtcEnginePeer* p; void* ev; } EvQueue;

#define CMD_CAP        65536
#define READS_PER_LOOP 32                 /* leituras de um socket por volta (o resto espera a proxima) */

enum { SL_UDP = 0, SL_TCP, SL_LISTEN, SL_WAKE };

typedef struct Slot
{
    uint8_t          type;
    uint8_t          end;                 /* TCP que acabou nesta volta: sai da lista */
    int              base;                /* indice do socket na sessao */
    void*            sock;                /* WrtcUdp* ou WrtcTcp* */
    WrtcEnginePeer*  owner;
} Slot;

struct WrtcEngine
{
    WrtcEngineConfig      c;
    Thread*              thr;
    xatomic_int64        thr_id;
    xatomic_int          stop;
    WrtcUdp*             waker;
    WrtcAddress         wake_end;
    xatomic_int          network_sleeping;
    RingQueue            cmds;
    void*                cmds_buf;
    RingQueue            free_list;
    void*                free_buf;
    WrtcDatagrama*       dgs;
    int                  n_dgs;
    RingQueue            events;
    void*                events_buf;
    xatomic_int          app_waiting, wake_flag;
    xatomic_int          pool_tasks;     /* tasks submitted and not finished: each one still holds its session */
    xwait_t              app_wait;
    xmutex_t             lock;           /* a lista de sessoes */
    WrtcEnginePeer*      list;
    /* so a thread de rede */
    WrtcTimers*  temp;
    Slot*                sl;
    intptr_t*            sl_fd;
    uint8_t*             sl_ready;
    int                  sl_n, sl_cap;
    xatomic_int64        ct_datagrams, ct_no_buffer, ct_queue_full, ct_tasks, ct_events, ct_wraps;
};

static int power(int n, int minimum)
{
    int p = 1;
    if (n < minimum) n = minimum;
    while (p < n && p < (1 << 28)) p <<= 1;
    return p;
}

/* ------------------------------------------------------------------ ponta */

int wrtc_engine_peer_init(WrtcEnginePeer* p, WrtcEngine* m, const WrtcEngineOps* ops)
{
    if (!p || !m || !ops) return WRTC_ERROR_ARGUMENT;
    p->m = m;
    p->ops = ops;
    atomic_set_inline(&p->ref, 1);                            /* a da aplicacao */
    atomic_set64_inline(&p->deadline, INT64_MAX);
    ring_queue_init(&p->input, WRTC_INPUT_CAP);
    p->input_buf = wrtc_alloc(sizeof(WrtcDatagrama*) * WRTC_INPUT_CAP);
    return p->input.capacity && p->input_buf ? WRTC_OK : WRTC_ERROR_MEMORY;
}

void wrtc_engine_peer_finish(WrtcEnginePeer* p)
{
    if (!p) return;
    ring_queue_destroy(&p->input);
    if (p->input_buf) wrtc_free(p->input_buf);
    p->input_buf = NULL;
}

/* ------------------------------------------------------------------ referencias */

void wrtc_engine_take(WrtcEnginePeer* p) { atomic_add_inline(&p->ref, 1); }

void wrtc_engine_release(WrtcEnginePeer* p)
{
    /* CAS acq_rel: o que cada um fez antes de soltar acontece antes da liberacao (o atomic_sub do
     * xplatbase e relaxed, e uma cerca solta o ThreadSanitizer nao enxerga) */
    int v = atomic_get_inline(&p->ref);
    while (!atomic_cas_inline(&p->ref, &v, v - 1)) {}
    if (v == 1) p->ops->release(p);
}

/* ------------------------------------------------------------------ comandos */

static void wake_network(WrtcEngine* m)
{
    thread_fence_inline();
    if (atomic_get_inline(&m->network_sleeping))
    {
        uint8_t b = 1;
        wrtc_udp_send(m->waker, &b, 1, &m->wake_end);
    }
}

static void command(WrtcEngine* m, int type, WrtcEnginePeer* p)
{
    Command c = { type, p };
    if (p) wrtc_engine_take(p);                                /* o comando segura a sessao */
    while (!ring_queue_push_mp_(&m->cmds, m->cmds_buf, &c, (int)sizeof c)) thread_yield_inline();
    wake_network(m);
}

/* Dorme ate *flag (ou a tarefa acabar, se flag for NULL). */
static void wait_ate(WrtcEnginePeer* p, xatomic_uint32* flag, long long slice_us)
{
    for (;;)
    {
        if (flag ? atomic_u32_get_inline(flag) != 0 : !atomic_get_inline(&p->requests)) break;
        thread_wait_prepare_inline(&p->wait_obj);
        atomic_u32_set_inline(&p->waiting, 1);
        thread_fence_inline();
        if (flag ? atomic_u32_get_inline(flag) != 0 : !atomic_get_inline(&p->requests)) break;
        thread_wait_sleep_for_inline(&p->wait_obj, slice_us);
    }
    atomic_u32_set_inline(&p->waiting, 0);
}

int wrtc_engine_register(WrtcEngine* m, WrtcEnginePeer* p)
{
    if (!m || !p) return WRTC_ERROR_ARGUMENT;
    thread_mutex_lock_inline(&m->lock);
    p->next_list = m->list;
    m->list = p;
    thread_mutex_unlock_inline(&m->lock);
    wrtc_engine_take(p);                                       /* referencia do registro (solta no REMOVE) */
    command(m, CMD_REGISTER, p);
    return WRTC_OK;
}

void wrtc_engine_remove(WrtcEngine* m, WrtcEnginePeer* p)
{
    thread_mutex_lock_inline(&m->lock);
    for (WrtcEnginePeer** q = &m->list; *q; q = &(*q)->next_list)
        if (*q == p) { *q = p->next_list; break; }
    thread_mutex_unlock_inline(&m->lock);
    command(m, CMD_REMOVE, p);
    wait_ate(p, &p->removed, 20000);                       /* a thread de rede solta os sockets e o temporizador */
}

void wrtc_engine_change_sockets(WrtcEngine* m, WrtcEnginePeer* p, WrtcUdp* const* udp, int n_udp,
                              WrtcTcp* const* tcp, const uint8_t* listener, int n_tcp)
{
    if (!m || !p || n_udp < 0 || n_udp > WRTC_ENGINE_MAX_UDP || n_tcp < 0 || n_tcp > WRTC_ENGINE_MAX_TCP) return;
    for (int i = 0; i < n_udp; i++) p->new_socks[i] = udp[i];
    p->n_new_socks = n_udp;
    for (int i = 0; i < n_tcp; i++) { p->new_tcp[i] = tcp[i]; p->new_listen[i] = listener ? listener[i] : 0; }
    p->n_new_tcp = n_tcp;
    atomic_u32_set_inline(&p->swapped_socks, 0);
    command(m, CMD_CHANGE_SOCKS, p);
    wait_ate(p, &p->swapped_socks, 20000);
}

void wrtc_engine_deadline(WrtcEnginePeer* p, uint64_t deadline_us)
{
    atomic_set64_inline(&p->deadline, deadline_us >= (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)deadline_us);
    thread_fence_inline();
    int expected = 0;
    if (atomic_cas_inline(&p->deadline_pending, &expected, 1)) command(p->m, CMD_DEADLINE, p);
}

/* ------------------------------------------------------------------ tarefas no pool */

/* Soma com ordem acq_rel e devolve o valor de antes. O add/sub do xplatbase no Linux e relaxed:
 * com ele, a tarefa seguinte da mesma sessao (outra thread do pool) podia nao ver o que a
 * anterior escreveu, se a sessao nao tivesse trava propria. Assim a passagem de uma tarefa para
 * a outra ja e sincronizada pelo motor (achado do ThreadSanitizer na sessao falsa da 6.2). */
static int sum_ordered(xatomic_int* a, int d)
{
    int v = atomic_get_inline(a);
    while (!atomic_cas_inline(a, &v, v + d)) {}
    return v;
}

static void task(void* arg)
{
    WrtcEnginePeer* p = (WrtcEnginePeer*)arg;
    WrtcEngine* m = p->m;
    for (;;)
    {
        int before = atomic_get_inline(&p->requests);
        p->ops->task(p);
        if (sum_ordered(&p->requests, -before) == before) break;    /* nada chegou durante a volta */
    }
    thread_fence_inline();
    if (atomic_u32_get_inline(&p->waiting)) thread_wait_wake_inline(&p->wait_obj);   /* quem fecha espera a tarefa acabar */
    wrtc_engine_release(p);
    sum_ordered(&m->pool_tasks, -1);                          /* last access: wrtc_engine_destroy may free m now */
}

void wrtc_engine_schedule(WrtcEnginePeer* p)
{
    if (sum_ordered(&p->requests, 1) != 0) return;          /* ja agendada ou rodando: ela repete */
    wrtc_engine_take(p);
    atomic_add64_inline(&p->m->ct_tasks, 1);
    sum_ordered(&p->m->pool_tasks, 1);
    if (!pool_submit(task, p)) task(p);                   /* pool parado (fim do processo): roda aqui */
}

void wrtc_engine_wait_task(WrtcEnginePeer* p)
{
    wait_ate(p, NULL, 2000);
}

/* ------------------------------------------------------------------ datagramas e eventos */

void wrtc_engine_give_back(WrtcEngine* m, WrtcDatagrama* d)
{
    while (!ring_queue_push_mp_(&m->free_list, m->free_buf, &d, (int)sizeof d)) thread_yield_inline();
}

void wrtc_engine_drain(WrtcEnginePeer* p)
{
    WrtcDatagrama* d;
    while (ring_queue_pop_mc_(&p->input, p->input_buf, &d, (int)sizeof d))
    {
        if (d->type == WRTC_DG_TCP_NEW)
        {
            WrtcTcp* t;
            memcpy(&t, d->d, sizeof t);
            wrtc_tcp_close(t);                                /* conexao aceita que ninguem vai usar */
        }
        wrtc_engine_give_back(p->m, d);
    }
}

int wrtc_engine_event(WrtcEnginePeer* p, void* event)
{
    WrtcEngine* m = p->m;
    EvQueue e = { p, event };
    wrtc_engine_take(p);
    if (!ring_queue_push_mp_(&m->events, m->events_buf, &e, (int)sizeof e))
    {
        wrtc_engine_release(p);
        return 0;
    }
    thread_fence_inline();
    if (atomic_get_inline(&m->app_waiting)) thread_wait_wake_inline(&m->app_wait);
    return 1;
}

int wrtc_engine_events(WrtcEngine* m, int wait_ms)
{
    if (!m) return WRTC_ERROR_ARGUMENT;
    int n = 0;
    uint64_t limit = wait_ms > 0 ? wrtc_now_us() + (uint64_t)wait_ms * 1000u : 0;
    for (;;)
    {
        EvQueue e;
        while (ring_queue_pop_mc_(&m->events, m->events_buf, &e, (int)sizeof e))
        {
            if (e.p->ops->alive(e.p)) e.p->ops->deliver(e.p, e.ev);
            e.p->ops->drop(e.p, e.ev);
            wrtc_engine_release(e.p);
            n++;
            atomic_add64_inline(&m->ct_events, 1);
        }
        if (n || wait_ms == 0) return n;
        int um = 1;
        if (atomic_cas_inline(&m->wake_flag, &um, 0)) return n;
        uint64_t now = wrtc_now_us();
        if (wait_ms > 0 && now >= limit) return n;
        long long rest = wait_ms < 0 ? 100000 : (long long)(limit - now);
        thread_wait_prepare_inline(&m->app_wait);
        atomic_set_inline(&m->app_waiting, 1);
        thread_fence_inline();
        if (ring_queue_empty(&m->events) && !atomic_get_inline(&m->wake_flag)) thread_wait_sleep_for_inline(&m->app_wait, rest);
        atomic_set_inline(&m->app_waiting, 0);
    }
}

void wrtc_engine_wake(WrtcEngine* m)
{
    if (!m) return;
    atomic_set_inline(&m->wake_flag, 1);
    thread_fence_inline();
    thread_wait_wake_inline(&m->app_wait);
}

int wrtc_engine_counters(WrtcEngine* m, WrtcEngineCounters* s)
{
    if (!m || !s) return WRTC_ERROR_ARGUMENT;
    memset(s, 0, sizeof *s);
    s->datagrams = atomic_get64_inline(&m->ct_datagrams);
    s->no_buffer = atomic_get64_inline(&m->ct_no_buffer);
    s->queue_full = atomic_get64_inline(&m->ct_queue_full);
    s->tasks = atomic_get64_inline(&m->ct_tasks);
    s->events = atomic_get64_inline(&m->ct_events);
    s->wraps = atomic_get64_inline(&m->ct_wraps);
    s->buffers = m->n_dgs;
    s->buffers_free = ring_queue_count(&m->free_list);
    return WRTC_OK;
}
uint64_t wrtc_engine_thread(const WrtcEngine* m) { return m ? (uint64_t)atomic_get64_inline((xatomic_int64*)&m->thr_id) : 0; }

/* ------------------------------------------------------------------ thread de rede */

static int sl_put(WrtcEngine* m, uint8_t type, void* sock, intptr_t fd, WrtcEnginePeer* owner, int base)
{
    if (m->sl_n + 1 >= m->sl_cap)                             /* sempre uma vaga a mais: o socket de despertar */
    {
        int cap = m->sl_cap ? m->sl_cap * 2 : 16;
        Slot* a = (Slot*)wrtc_alloc(sizeof(Slot) * (size_t)cap);
        intptr_t* b = (intptr_t*)wrtc_alloc(sizeof(intptr_t) * (size_t)cap);
        uint8_t* c = (uint8_t*)wrtc_alloc((size_t)cap);
        if (!a || !b || !c) { if (a) wrtc_free(a); if (b) wrtc_free(b); if (c) wrtc_free(c); return WRTC_ERROR_MEMORY; }
        if (m->sl_n)
        {
            memcpy(a, m->sl, sizeof(Slot) * (size_t)m->sl_n);
            memcpy(b, m->sl_fd, sizeof(intptr_t) * (size_t)m->sl_n);
        }
        if (m->sl) { wrtc_free(m->sl); wrtc_free(m->sl_fd); wrtc_free(m->sl_ready); }
        m->sl = a; m->sl_fd = b; m->sl_ready = c;
        m->sl_cap = cap;
    }
    Slot* v = &m->sl[m->sl_n];
    v->type = type;
    v->end = 0;
    v->base = base;
    v->sock = sock;
    v->owner = owner;
    m->sl_fd[m->sl_n] = fd;
    m->sl_n++;
    return WRTC_OK;
}

static void sl_compact(WrtcEngine* m, WrtcEnginePeer* owner)
{
    int k = 0;
    for (int i = 0; i < m->sl_n; i++)
        if (m->sl[i].owner != owner && !m->sl[i].end) { m->sl[k] = m->sl[i]; m->sl_fd[k] = m->sl_fd[i]; k++; }
    m->sl_n = k;
}

static void sl_put_peer(WrtcEngine* m, WrtcEnginePeer* p, WrtcUdp* const* udp, int n_udp, WrtcTcp* const* tcp, const uint8_t* listener, int n_tcp)
{
    for (int i = 0; i < n_udp; i++) sl_put(m, SL_UDP, udp[i], wrtc_udp_descriptor(udp[i]), p, i);
    for (int i = 0; i < n_tcp; i++) sl_put(m, listener[i] ? SL_LISTEN : SL_TCP, tcp[i], wrtc_tcp_descriptor(tcp[i]), p, i);
}

static void fire(void* ctx, uint64_t now)
{
    WrtcEnginePeer* p = (WrtcEnginePeer*)ctx;
    (void)now;
    p->timer = 0;
    wrtc_engine_schedule(p);
    wrtc_engine_release(p);                                      /* a referencia do temporizador */
}

static void disarm(WrtcEngine* m, WrtcEnginePeer* p)
{
    if (p->timer && wrtc_timer_cancel(m->temp, p->timer)) wrtc_engine_release(p);
    p->timer = 0;
}

static void process_commands(WrtcEngine* m)
{
    Command c;
    while (ring_queue_pop_mc_(&m->cmds, m->cmds_buf, &c, (int)sizeof c))
    {
        WrtcEnginePeer* p = c.p;
        switch (c.type)
        {
            case CMD_REGISTER:
                sl_put_peer(m, p, p->socks, p->n_socks, p->tcp, p->tcp_listen, p->n_tcp);
                p->registered = 1;
                break;
            case CMD_REMOVE:
                if (p->registered)
                {
                    sl_compact(m, p);
                    disarm(m, p);
                    p->registered = 0;
                    wrtc_engine_release(p);                      /* a referencia do registro */
                }
                atomic_u32_set_inline(&p->removed, 1);
                thread_fence_inline();
                if (atomic_u32_get_inline(&p->waiting)) thread_wait_wake_inline(&p->wait_obj);
                break;
            case CMD_CHANGE_SOCKS:
                if (p->registered)
                {
                    sl_compact(m, p);
                    sl_put_peer(m, p, p->new_socks, p->n_new_socks, p->new_tcp, p->new_listen, p->n_new_tcp);
                }
                atomic_u32_set_inline(&p->swapped_socks, 1);
                thread_fence_inline();
                if (atomic_u32_get_inline(&p->waiting)) thread_wait_wake_inline(&p->wait_obj);
                break;
            case CMD_DEADLINE:
            {
                atomic_set_inline(&p->deadline_pending, 0);
                thread_fence_inline();
                int64_t t = atomic_get64_inline(&p->deadline);
                if (p->registered)
                {
                    disarm(m, p);
                    if (t != INT64_MAX)
                    {
                        wrtc_engine_take(p);                   /* o temporizador segura a sessao */
                        p->timer = wrtc_timer_schedule(m->temp, (uint64_t)t, fire, p);
                        if (!p->timer) wrtc_engine_release(p);
                    }
                }
                break;
            }
            case CMD_STOP: atomic_set_inline(&m->stop, 1); break;
            default: break;
        }
        if (p) wrtc_engine_release(p);                           /* a referencia do comando */
    }
}

static WrtcDatagrama* take_buffer(WrtcEngine* m)
{
    WrtcDatagrama* d;
    return ring_queue_pop_mc_(&m->free_list, m->free_buf, &d, (int)sizeof d) ? d : NULL;
}

static int deliver_input(WrtcEnginePeer* p, WrtcDatagrama* d)
{
    if (!ring_queue_push_mp_(&p->input, p->input_buf, &d, (int)sizeof d)) return 0;
    wrtc_engine_schedule(p);
    return 1;
}

static void le_udp(WrtcEngine* m, Slot* v)
{
    WrtcEnginePeer* p = v->owner;
    WrtcUdp* u = (WrtcUdp*)v->sock;
    for (int k = 0; k < READS_PER_LOOP; k++)
    {
        WrtcDatagrama* d = take_buffer(m);
        if (!d)
        {
            uint8_t garbage[WRTC_DG_MAX];
            WrtcAddress o;
            if (wrtc_udp_receive(u, garbage, sizeof garbage, &o, 0) <= 0) return;
            if (atomic_add64_inline(&m->ct_no_buffer, 1) % 1000 == 0)   /* como uma placa de rede sem descritor livre */
                wrtc_log(WRTC_LOG_WARNING, "engine", "no free datagram buffer (%d in use): datagrams dropped", m->n_dgs);
            continue;
        }
        int n = wrtc_udp_receive(u, d->d, sizeof d->d, &d->origin, 0);
        if (n <= 0) { wrtc_engine_give_back(m, d); if (n == 0) return; continue; }
        d->type = WRTC_DG_UDP;
        d->n = (uint16_t)n;
        d->base = v->base;
        atomic_add64_inline(&m->ct_datagrams, 1);
        if (!deliver_input(p, d))
        {
            wrtc_engine_give_back(m, d);
            if (atomic_add64_inline(&m->ct_queue_full, 1) % 1000 == 0) wrtc_log(WRTC_LOG_WARNING, "engine", "%p: the session cannot keep up: datagrams dropped", (void*)p);
            continue;
        }
    }
}

/* TCP: um byte perdido corromperia o fluxo, entao nada e descartado. Sem buffer livre ou com a
 * entrada da sessao cheia, o resto fica no socket para a proxima volta (a tarefa ja foi acordada
 * e esvazia a entrada). */
static void le_tcp(WrtcEngine* m, Slot* v)
{
    WrtcEnginePeer* p = v->owner;
    WrtcTcp* t = (WrtcTcp*)v->sock;
    for (int k = 0; k < READS_PER_LOOP; k++)
    {
        if (ring_queue_count(&p->input) >= WRTC_INPUT_CAP - 1) return;
        WrtcDatagrama* d = take_buffer(m);
        if (!d) return;
        int n = wrtc_tcp_receive(t, d->d, sizeof d->d);
        if (n == 0) { wrtc_engine_give_back(m, d); return; }
        d->base = v->base;
        memset(&d->origin, 0, sizeof d->origin);
        if (n < 0)
        {
            d->type = WRTC_DG_TCP_END;                        /* fim ou erro: a sessao decide; o motor para de esperar */
            d->n = 0;
            v->end = 1;
            if (!deliver_input(p, d)) wrtc_engine_give_back(m, d);
            return;
        }
        d->type = WRTC_DG_TCP;
        d->n = (uint16_t)n;
        atomic_add64_inline(&m->ct_datagrams, 1);
        if (!deliver_input(p, d)) { wrtc_engine_give_back(m, d); return; }   /* nao acontece: conferido acima */
    }
}

static void accepts(WrtcEngine* m, Slot* v)
{
    WrtcEnginePeer* p = v->owner;
    for (int k = 0; k < READS_PER_LOOP; k++)
    {
        WrtcAddress origin;
        int error = 0;
        WrtcTcp* t = wrtc_tcp_accept((WrtcTcp*)v->sock, &origin, &error);
        if (!t) return;
        WrtcDatagrama* d = take_buffer(m);
        if (!d) { wrtc_tcp_close(t); atomic_add64_inline(&m->ct_no_buffer, 1); continue; }
        d->type = WRTC_DG_TCP_NEW;
        d->base = v->base;
        d->origin = origin;
        d->n = (uint16_t)sizeof t;
        memcpy(d->d, &t, sizeof t);
        if (!deliver_input(p, d)) { wrtc_tcp_close(t); wrtc_engine_give_back(m, d); atomic_add64_inline(&m->ct_queue_full, 1); }
    }
}

#ifdef XPLATBASE_WIN
static DWORD WINAPI network(void* arg)
#else
static void* network(void* arg)
#endif
{
    WrtcEngine* m = (WrtcEngine*)arg;
    atomic_set64_inline(&m->thr_id, (int64_t)wrtc_thread_id());
    uint8_t garbage[64];
    while (!atomic_get_inline(&m->stop))
    {
        atomic_add64_inline(&m->ct_wraps, 1);
        process_commands(m);
        if (atomic_get_inline(&m->stop)) break;
        uint64_t now = wrtc_now_us();
        wrtc_timers_trigger(m->temp, now);
        uint64_t deadline = wrtc_timers_next(m->temp);
        int wait_obj = -1;
        if (deadline != UINT64_MAX)
        {
            uint64_t missing = deadline > now ? deadline - now : 0;
            wait_obj = (int)((missing + 999) / 1000);             /* arredonda para cima: nunca acorda antes */
        }
        if (wait_obj < 0 || wait_obj > 1000) wait_obj = 1000;       /* volta ao menos a cada segundo */
        atomic_set_inline(&m->network_sleeping, 1);
        thread_fence_inline();
        if (!ring_queue_empty(&m->cmds)) wait_obj = 0;          /* chegou comando entre a leitura e o sono */
        m->sl_fd[m->sl_n] = wrtc_udp_descriptor(m->waker);   /* o de despertar vai por ultimo (sl tem folga) */
        int r = wrtc_network_wait(m->sl_fd, m->sl_n + 1, wait_obj, m->sl_ready);
        atomic_set_inline(&m->network_sleeping, 0);
        if (r <= 0) continue;
        if (m->sl_ready[m->sl_n])
        {
            WrtcAddress o;
            while (wrtc_udp_receive(m->waker, garbage, sizeof garbage, &o, 0) > 0) {}
        }
        int n = m->sl_n, end = 0;
        for (int i = 0; i < n; i++)
        {
            if (!m->sl_ready[i]) continue;
            Slot* v = &m->sl[i];
            if (v->type == SL_UDP) le_udp(m, v);
            else if (v->type == SL_TCP) { le_tcp(m, v); end |= v->end; }
            else if (v->type == SL_LISTEN) accepts(m, v);
        }
        if (end) sl_compact(m, NULL);                        /* tira so os TCP que acabaram */
    }
    wrtc_counter_remove(&g_network);
#ifdef XPLATBASE_WIN
    return 0;
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ criacao */

WrtcEngine* wrtc_engine_create(const WrtcEngineConfig* cfg)
{
    WrtcEngine* m = (WrtcEngine*)wrtc_alloc_zero(sizeof *m);
    if (!m) return NULL;
    wrtc_counter_add(&g_alive);
    if (cfg) m->c = *cfg;
    m->c.capacity_events = power(m->c.capacity_events ? m->c.capacity_events : 8192, 16);
    m->n_dgs = m->c.buffers > 0 ? m->c.buffers : 4096;
    thread_mutex_init_inline(&m->lock);
    thread_wait_init(1);
    int cap_free = power(m->n_dgs, 16);
    ring_queue_init(&m->cmds, CMD_CAP);
    ring_queue_init(&m->free_list, cap_free);
    ring_queue_init(&m->events, m->c.capacity_events);
    m->cmds_buf = wrtc_alloc(sizeof(Command) * CMD_CAP);
    m->free_buf = wrtc_alloc(sizeof(WrtcDatagrama*) * (size_t)cap_free);
    m->events_buf = wrtc_alloc(sizeof(EvQueue) * (size_t)m->c.capacity_events);
    m->dgs = (WrtcDatagrama*)wrtc_alloc(sizeof(WrtcDatagrama) * (size_t)m->n_dgs);
    m->temp = wrtc_timers_create();
    WrtcAddress lo;
    wrtc_address_loopback(&lo, 4, 0);
    int error = 0;
    m->waker = wrtc_udp_open(&lo, &error);
    if (!m->cmds.capacity || !m->free_list.capacity || !m->events.capacity || !m->cmds_buf || !m->free_buf || !m->events_buf || !m->dgs
        || !m->temp || !m->waker || wrtc_udp_local(m->waker, &m->wake_end) != WRTC_OK
        || sl_put(m, SL_WAKE, m->waker, wrtc_udp_descriptor(m->waker), NULL, -1) != WRTC_OK)
    {
        wrtc_engine_destroy(m);
        return NULL;
    }
    m->sl_n = 0;                                              /* a vaga fica reservada para o de despertar */
    for (int i = 0; i < m->n_dgs; i++) { WrtcDatagrama* d = &m->dgs[i]; ring_queue_push_mp_(&m->free_list, m->free_buf, &d, (int)sizeof d); }
    int status = 0;
    wrtc_counter_add(&g_network);
    m->thr = thread_create(network, m, &status);
    if (!m->thr) { wrtc_counter_remove(&g_network); wrtc_engine_destroy(m); return NULL; }
    return m;
}

void wrtc_engine_destroy(WrtcEngine* m)
{
    if (!m) return;
    /* as sessoes que sobraram */
    for (;;)
    {
        thread_mutex_lock_inline(&m->lock);
        WrtcEnginePeer* p = m->list;
        thread_mutex_unlock_inline(&m->lock);
        if (!p) break;
        p->ops->do_close(p);
    }
    if (m->thr)
    {
        command(m, CMD_STOP, NULL);
        thread_join(&m->thr);
    }
    /* a close only waits for the session's work (requests == 0); its task may still be about to
     * drop its reference. Nothing new is scheduled here: wait until every task is over */
    while (sum_ordered(&m->pool_tasks, 0)) wrtc_sleep_ms(1);
    if (m->events.capacity)
    {
        EvQueue e;
        while (ring_queue_pop_mc_(&m->events, m->events_buf, &e, (int)sizeof e))
        {
            e.p->ops->drop(e.p, e.ev);
            wrtc_engine_release(e.p);
        }
    }
    ring_queue_destroy(&m->cmds);
    ring_queue_destroy(&m->free_list);
    ring_queue_destroy(&m->events);
    if (m->cmds_buf) wrtc_free(m->cmds_buf);
    if (m->free_buf) wrtc_free(m->free_buf);
    if (m->events_buf) wrtc_free(m->events_buf);
    if (m->dgs) wrtc_free(m->dgs);
    if (m->sl) { wrtc_free(m->sl); wrtc_free(m->sl_fd); wrtc_free(m->sl_ready); }
    wrtc_timers_destroy(m->temp);
    wrtc_udp_close(m->waker);
    thread_mutex_destroy_inline(&m->lock);
    thread_wait_shutdown();
    wrtc_free(m);
    wrtc_counter_remove(&g_alive);
}
