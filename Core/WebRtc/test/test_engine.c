//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Motor (etapa 6.2): o motor generico, com uma sessao falsa que nao e a conexao WebRTC.
//  Confere o que a sessao direta vai usar e a conexao nao usava: escuta TCP, conexao aceita
//  entregue a sessao, pedacos do fluxo na ordem, fim do fluxo uma vez, troca de sockets pela
//  tarefa, eventos opacos (entregues na thread de quem le, descartados quando a sessao fechou ou
//  o motor foi destruido) e o fechamento pelo motor de uma sessao esquecida aberta.

#include "cases.h"
#include "engine/wrtc_engine_peer.h"
#include "base/wrtc_time.h"
#include <string.h>
#include <stdlib.h>

#define STREAM_N (100 * 1024)

typedef struct Fake
{
    WrtcEnginePeer peer;                 /* primeiro: o motor so conhece isto */
    xatomic_uint32 alive;
    WrtcUdp*       udp;
    WrtcTcp*       listener;
    WrtcTcp*       accepted;
    xatomic_int    udp_rec, tcp_rec, fins, new_count;
    uint8_t        flow[STREAM_N];
    int            events_seq;
    uint64_t       thr_task;
} Fake;

/* contadores de quem o motor chamou (globais: a falsa ja foi liberada quando o teste confere) */
static xatomic_int g_delivered, g_dropped, g_released, g_closed, g_outside_of_order;
static xatomic_int64 g_thr_deliver;
static int g_expected;

static void clear(void)
{
    atomic_set_inline(&g_delivered, 0);
    atomic_set_inline(&g_dropped, 0);
    atomic_set_inline(&g_released, 0);
    atomic_set_inline(&g_closed, 0);
    atomic_set_inline(&g_outside_of_order, 0);
    atomic_set64_inline(&g_thr_deliver, 0);
    g_expected = 0;
}

static Fake* da(WrtcEnginePeer* p) { return (Fake*)p; }

static void post(Fake* f)
{
    int* ev = (int*)wrtc_alloc(sizeof(int));
    if (!ev) return;
    *ev = f->events_seq++;
    if (!wrtc_engine_event(&f->peer, ev)) wrtc_free(ev);
}

static void op_task(WrtcEnginePeer* p)
{
    Fake* f = da(p);
    WrtcDatagrama* d;
    f->thr_task = wrtc_thread_id();
    while (ring_queue_pop_mc_(&p->input, p->input_buf, &d, (int)sizeof d))
    {
        if (d->type == WRTC_DG_UDP)
        {
            atomic_add_inline(&f->udp_rec, 1);
            post(f);                                         /* um evento por datagrama, na ordem */
        }
        else if (d->type == WRTC_DG_TCP_NEW)
        {
            WrtcTcp* t;
            memcpy(&t, d->d, sizeof t);
            if (f->accepted) wrtc_tcp_close(t);
            else
            {
                f->accepted = t;
                WrtcTcp* tcps[2] = { f->listener, f->accepted };
                uint8_t esc[2] = { 1, 0 };
                wrtc_engine_change_sockets(p->m, p, &f->udp, 1, tcps, esc, 2);   /* da propria tarefa */
                atomic_add_inline(&f->new_count, 1);
            }
        }
        else if (d->type == WRTC_DG_TCP)
        {
            int ja = atomic_get_inline(&f->tcp_rec);
            if (ja + d->n <= STREAM_N) memcpy(f->flow + ja, d->d, d->n);
            atomic_set_inline(&f->tcp_rec, ja + d->n);       /* release: o fluxo antes */
        }
        else if (d->type == WRTC_DG_TCP_END)
        {
            atomic_add_inline(&f->fins, 1);
            if (f->accepted)
            {
                wrtc_engine_change_sockets(p->m, p, &f->udp, 1, &f->listener, (const uint8_t*)"\1", 1);
                wrtc_tcp_close(f->accepted);
                f->accepted = NULL;
            }
        }
        wrtc_engine_give_back(p->m, d);
    }
}

static void op_deliver(WrtcEnginePeer* p, void* ev)
{
    (void)p;
    atomic_set64_inline(&g_thr_deliver, (int64_t)wrtc_thread_id());
    if (*(int*)ev != g_expected) atomic_add_inline(&g_outside_of_order, 1);
    g_expected = *(int*)ev + 1;
    atomic_add_inline(&g_delivered, 1);
}

static void op_drop(WrtcEnginePeer* p, void* ev) { (void)p; wrtc_free(ev); atomic_add_inline(&g_dropped, 1); }
static int  op_alive(WrtcEnginePeer* p) { return (int)atomic_u32_get_inline(&da(p)->alive); }

static void op_free(WrtcEnginePeer* p)
{
    wrtc_engine_peer_finish(p);
    wrtc_free(p);
    atomic_add_inline(&g_released, 1);
}

static void close_fake(Fake* f)
{
    atomic_u32_set_inline(&f->alive, 0);
    wrtc_engine_remove(f->peer.m, &f->peer);
    wrtc_engine_wait_task(&f->peer);
    wrtc_engine_drain(&f->peer);
    if (f->accepted) wrtc_tcp_close(f->accepted);
    wrtc_tcp_close(f->listener);
    wrtc_udp_close(f->udp);
    wrtc_engine_release(&f->peer);                              /* a referencia da aplicacao */
}

static void op_close(WrtcEnginePeer* p) { atomic_add_inline(&g_closed, 1); close_fake(da(p)); }

static const WrtcEngineOps OPS = { op_task, op_deliver, op_drop, op_free, op_alive, op_close };

static Fake* create_fake(WrtcEngine* m, WrtcAddress* end_udp, WrtcAddress* end_tcp)
{
    WrtcAddress lo;
    int error = 0;
    Fake* f = (Fake*)wrtc_alloc_zero(sizeof *f);
    if (!f) return NULL;
    if (wrtc_engine_peer_init(&f->peer, m, &OPS) != WRTC_OK) { wrtc_engine_peer_finish(&f->peer); wrtc_free(f); return NULL; }
    wrtc_address_loopback(&lo, 4, 0);
    f->udp = wrtc_udp_open(&lo, &error);
    f->listener = wrtc_tcp_listen(&lo, 4, &error);
    if (!f->udp || !f->listener || wrtc_udp_local(f->udp, end_udp) != WRTC_OK || wrtc_tcp_local(f->listener, end_tcp) != WRTC_OK)
    {
        wrtc_udp_close(f->udp);
        wrtc_tcp_close(f->listener);
        wrtc_engine_peer_finish(&f->peer);
        wrtc_free(f);
        return NULL;
    }
    atomic_u32_set_inline(&f->alive, 1);
    f->peer.socks[0] = f->udp;
    f->peer.n_socks = 1;
    f->peer.tcp[0] = f->listener;
    f->peer.tcp_listen[0] = 1;
    f->peer.n_tcp = 1;
    wrtc_engine_register(m, &f->peer);
    return f;
}

void test_engine_session_fake_udp_e_tcp(TestResult* r)
{
    /* 10 datagramas viram 10 eventos na ordem, entregues na thread de quem chama
     * wrtc_engine_events; a conexao TCP aceita chega a sessao, que passa a esperar o socket dela
     * (troca feita dentro da tarefa); 100 KB do fluxo chegam inteiros e na ordem; o fim chega uma
     * vez; fechar libera tudo (o executor confere sockets, buffers e contadores) */
    WrtcAddress eu, et, lo;
    int error = 0;
    t_start(r);
    clear();
    WrtcEngine* m = wrtc_engine_create(NULL);
    T_ASSERT(r, m != NULL, "create the engine");
    Fake* f = create_fake(m, &eu, &et);
    T_ASSERT(r, f != NULL, "create the fake session");
    wrtc_address_loopback(&lo, 4, 0);
    WrtcUdp* u = wrtc_udp_open(&lo, &error);
    WrtcTcp* c = wrtc_tcp_connect(&et, 2000, &error);
    T_ASSERT(r, u && c, "UDP and TCP client");
    for (int i = 0; i < 10; i++) { char b[8]; int n = snprintf(b, sizeof b, "u%d", i); wrtc_udp_send(u, b, (size_t)n, &eu); }
    uint8_t* flow = (uint8_t*)malloc(STREAM_N);
    T_ASSERT(r, flow != NULL, "memory");
    for (int i = 0; i < STREAM_N; i++) flow[i] = (uint8_t)(i * 13 + (i >> 8));
    size_t env = 0;
    uint64_t deadline = wrtc_now_us() + 5000000u;
    while (env < STREAM_N && wrtc_now_us() < deadline)
    {
        int k = wrtc_tcp_send(c, flow + env, STREAM_N - env);
        if (k < 0) break;
        env += (size_t)k;
        if (!k) wrtc_sleep_ms(1);
    }
    while (atomic_get_inline(&f->tcp_rec) < STREAM_N && wrtc_now_us() < deadline) wrtc_engine_events(m, 10);
    wrtc_tcp_close(c);                                        /* fim do fluxo do lado do cliente */
    while ((atomic_get_inline(&f->fins) < 1 || atomic_get_inline(&g_delivered) < 10) && wrtc_now_us() < deadline) wrtc_engine_events(m, 10);
    int udp = atomic_get_inline(&f->udp_rec), tcp = atomic_get_inline(&f->tcp_rec), fins = atomic_get_inline(&f->fins), new_count = atomic_get_inline(&f->new_count);
    int equal = tcp == STREAM_N && memcmp(flow, f->flow, STREAM_N) == 0;
    free(flow);
    uint64_t thr_app = wrtc_thread_id();
    int na_app = (uint64_t)atomic_get64_inline(&g_thr_deliver) == thr_app;
    wrtc_sleep_ms(50);                                        /* um fim repetido teria chegado aqui */
    wrtc_engine_events(m, 0);
    int fins_after = atomic_get_inline(&f->fins);
    close_fake(f);
    wrtc_udp_close(u);
    wrtc_engine_destroy(m);
    T_ASSERT(r, udp == 10, "datagrams in the session: %d (expected 10)", udp);
    T_ASSERT(r, new_count == 1, "accepted connections delivered: %d (expected 1)", new_count);
    T_ASSERT(r, equal, "TCP stream: %d of %d bytes arrived identical and in order", tcp, STREAM_N);
    T_ASSERT(r, fins == 1 && fins_after == 1, "end of stream: %d (then %d), expected only 1", fins, fins_after);
    T_ASSERT(r, atomic_get_inline(&g_delivered) == 10 && atomic_get_inline(&g_outside_of_order) == 0,
             "events delivered %d (out of order %d), expected 10 in order", atomic_get_inline(&g_delivered), atomic_get_inline(&g_outside_of_order));
    T_ASSERT(r, na_app, "delivery should run on the thread that called wrtc_engine_events");
    T_ASSERT(r, atomic_get_inline(&g_dropped) == 10 && atomic_get_inline(&g_released) == 1,
             "discarded %d (expected 10, one per delivered event), released %d (expected 1)", atomic_get_inline(&g_dropped), atomic_get_inline(&g_released));
}

void test_engine_events_da_session_closed(TestResult* r)
{
    /* eventos na fila de uma sessao que fechou nao sao entregues, so descartados; o motor
     * destruido com uma sessao aberta fecha ela (ops->fecha) e descarta o que sobrou na fila */
    WrtcAddress eu, et;
    t_start(r);
    clear();
    WrtcEngine* m = wrtc_engine_create(NULL);
    T_ASSERT(r, m != NULL, "create the engine");
    Fake* a = create_fake(m, &eu, &et);
    T_ASSERT(r, a != NULL, "create the first session");
    for (int i = 0; i < 5; i++) post(a);
    atomic_u32_set_inline(&a->alive, 0);                       /* fechou do ponto de vista da aplicacao */
    wrtc_engine_events(m, 0);
    int delivered_a = atomic_get_inline(&g_delivered), dropped_a = atomic_get_inline(&g_dropped);
    close_fake(a);
    Fake* b = create_fake(m, &eu, &et);
    T_ASSERT(r, b != NULL, "create the second session");
    for (int i = 0; i < 3; i++) post(b);
    wrtc_engine_destroy(m);                                    /* b continua aberta: o motor fecha */
    T_ASSERT(r, delivered_a == 0 && dropped_a == 5, "closed session: delivered %d (expected 0), discarded %d (expected 5)", delivered_a, dropped_a);
    T_ASSERT(r, atomic_get_inline(&g_closed) == 1, "the engine should close the forgotten session (closed %d)", atomic_get_inline(&g_closed));
    T_ASSERT(r, atomic_get_inline(&g_dropped) == 8 && atomic_get_inline(&g_delivered) == 0,
             "discarded %d (expected 8), delivered %d (expected 0)", atomic_get_inline(&g_dropped), atomic_get_inline(&g_delivered));
    T_ASSERT(r, atomic_get_inline(&g_released) == 2, "released %d (expected 2)", atomic_get_inline(&g_released));
}
