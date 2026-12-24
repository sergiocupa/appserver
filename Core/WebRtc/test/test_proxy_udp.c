//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Proxy UDP controlavel para os testes de rede ruim e troca de rota (ver test_proxy_udp.h).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "test_proxy_udp.h"
#include "base/wrtc_time.h"
#include "atomics.h"
#include "thread_handler.h"
#include <string.h>

#define PROXY_CAP_QUEUE 4096
#define PROXY_MAX_DG   1600

typedef struct ProxyPacket
{
    uint64_t deliver_us;
    uint64_t seq;
    int      to_side;                   /* 0 ou 1 */
    uint16_t n;
    uint8_t  d[PROXY_MAX_DG];
} ProxyPacket;

struct ProxyUdp
{
    WrtcUdp*           sock[2];
    WrtcAddress       end[2];
    WrtcUdp*           waker;
    WrtcAddress       wake_end;
    Thread*            thr;
    xatomic_int        stop;
    xmutex_t           lock;
    WrtcAddress       par[2];
    ProxyUdpLink     netLink[2];
    ProxyUdpCounters ct[2];
    uint32_t           rng;
    uint64_t           seq;
    ProxyPacket*       queue;
    int                n_queue;
    /* 6.8: gargalo e Gilbert-Elliott por sentido; programa de passos */
    uint64_t           free_us[2];       /* quando o gargalo de cada sentido fica livre */
    int                bad[2];
    ProxyStep*        passos;
    int                n_passos, repeat, of_step;
    uint64_t           prog_ini_us;
};

static uint32_t draws(ProxyUdp* p)
{
    uint32_t x = p->rng;
    if (!x) x = 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    p->rng = x;
    return x;
}

static int before(const ProxyPacket* a, const ProxyPacket* b)
{
    return a->deliver_us < b->deliver_us || (a->deliver_us == b->deliver_us && a->seq < b->seq);
}

static void heap_put(ProxyUdp* p, int to_side, uint64_t deliver_us, const uint8_t* d, uint16_t n)
{
    if (p->n_queue >= PROXY_CAP_QUEUE)
    {
        p->ct[1 - to_side].no_space++;
        return;
    }
    int i = p->n_queue++;
    ProxyPacket item;
    item.deliver_us = deliver_us;
    item.seq = ++p->seq;
    item.to_side = to_side;
    item.n = n;
    memcpy(item.d, d, n);
    while (i > 0)
    {
        int parent = (i - 1) / 2;
        if (!before(&item, &p->queue[parent])) break;
        p->queue[i] = p->queue[parent];
        i = parent;
    }
    p->queue[i] = item;
}

static void heap_remove(ProxyUdp* p, ProxyPacket* out)
{
    *out = p->queue[0];
    p->n_queue--;
    if (!p->n_queue) return;
    ProxyPacket ult = p->queue[p->n_queue];
    int i = 0;
    for (;;)
    {
        int esq = 2 * i + 1, dir = esq + 1, smallest = esq;
        if (esq >= p->n_queue) break;
        if (dir < p->n_queue && before(&p->queue[dir], &p->queue[esq])) smallest = dir;
        if (!before(&p->queue[smallest], &ult)) break;
        p->queue[i] = p->queue[smallest];
        i = smallest;
    }
    p->queue[i] = ult;
}

/* Aplica o passo do programa que vale agora (chamado com p->trava tomada). Devolve o ms ate o
 * proximo passo, ou -1 sem programa. */
static int apply_program(ProxyUdp* p, uint64_t now)
{
    if (!p->n_passos) return -1;
    uint64_t dec = (now - p->prog_ini_us) / 1000u, sum = 0, total = 0;
    for (int i = 0; i < p->n_passos; i++) total += p->passos[i].length_ms;
    if (p->repeat && total) dec %= total;
    int i = 0;
    for (; i < p->n_passos; i++)
    {
        if (dec < sum + p->passos[i].length_ms) break;
        sum += p->passos[i].length_ms;
    }
    if (i == p->n_passos)
    {
        /* acabou: o ultimo passo fica */
        if (p->of_step != p->n_passos - 1) { p->netLink[0] = p->passos[p->n_passos - 1].ida; p->netLink[1] = p->passos[p->n_passos - 1].run_loop; }
        p->of_step = -1;
        p->n_passos = 0;
        return -1;
    }
    if (i != p->of_step)
    {
        p->of_step = i;
        p->netLink[0] = p->passos[i].ida;
        p->netLink[1] = p->passos[i].run_loop;
    }
    uint64_t missing = sum + p->passos[i].length_ms - dec;
    return missing > 1000u ? 1000 : (int)missing;
}

static void wakes(ProxyUdp* p)
{
    uint8_t b = 1;
    if (p->waker) wrtc_udp_send(p->waker, &b, 1, &p->wake_end);
}

/* Envia tudo o que ja venceu (chamado com p->trava tomada). */
static void deliver_expired(ProxyUdp* p, uint64_t now)
{
    ProxyPacket pkt;
    while (p->n_queue > 0 && p->queue[0].deliver_us <= now)
    {
        heap_remove(p, &pkt);
        int from = 1 - pkt.to_side;
        if (p->netLink[from].isBlocked) { p->ct[from].blockedList++; continue; }
        WrtcAddress dest = p->par[pkt.to_side];
        if (!dest.family) continue;
        if (wrtc_udp_send(p->sock[pkt.to_side], pkt.d, pkt.n, &dest) > 0) p->ct[from].deliveredCount++;
    }
}

static void receive_side(ProxyUdp* p, int of_side)
{
    uint8_t buf[PROXY_MAX_DG];
    WrtcAddress origin;
    for (int k = 0; k < 64; k++)
    {
        int n = wrtc_udp_receive(p->sock[of_side], buf, sizeof buf, &origin, 0);
        if (n <= 0) break;
        uint64_t now = wrtc_now_us();
        thread_mutex_lock_inline(&p->lock);
        p->par[of_side] = origin;
        ProxyUdpLink e = p->netLink[of_side];
        ProxyUdpCounters* ct = &p->ct[of_side];
        ct->received_count++;
        int burst = 0;
        if (!e.isBlocked && e.ge_p_ppm)
        {
            /* Gilbert-Elliott: troca de estado a cada pacote; no ruim, perde com ge_perda_pm */
            if (p->bad[of_side]) { if (draws(p) % 1000000u < e.ge_r_ppm) p->bad[of_side] = 0; }
            else if (draws(p) % 1000000u < e.ge_p_ppm) p->bad[of_side] = 1;
            burst = p->bad[of_side] && draws(p) % 1000u < (e.ge_loss_pm ? e.ge_loss_pm : 1000u);
        }
        int lost = !e.isBlocked && !burst && e.loss_pm > 0 && (draws(p) % 1000u) < e.loss_pm;
        uint64_t leave = now;
        int full = 0;
        if (!e.isBlocked && !burst && !lost && e.rate_bps)
        {
            /* gargalo: o pacote sai quando o enlace fica livre; se a espera passa da fila, descarta */
            uint64_t ini = p->free_us[of_side] > now ? p->free_us[of_side] : now;
            uint64_t queue = (uint64_t)(e.queue_ms ? e.queue_ms : 300u) * 1000u;
            if (ini - now > queue) full = 1;
            else leave = p->free_us[of_side] = ini + (uint64_t)n * 8000000u / e.rate_bps;
        }
        if (e.isBlocked) ct->blockedList++;
        else if (burst) ct->burst++;
        else if (lost) ct->lost_count++;
        else if (full) ct->queue_full++;
        else
        {
            uint64_t delay = e.delay_us + (leave - now);
            if (e.variation_us > 0) delay += draws(p) % (e.variation_us + 1u);
            if (e.reorder_pm > 0 && (draws(p) % 1000u) < e.reorder_pm)
            {
                delay += e.reorder_us ? e.reorder_us : 15000u;
                ct->reordered++;
            }
            int to = 1 - of_side;
            heap_put(p, to, now + delay, buf, (uint16_t)n);
            if (e.dup_pm > 0 && (draws(p) % 1000u) < e.dup_pm)
            {
                ct->duplicates++;
                heap_put(p, to, now + delay + 1000u, buf, (uint16_t)n);
            }
        }
        deliver_expired(p, wrtc_now_us());
        thread_mutex_unlock_inline(&p->lock);
    }
}

#ifdef XPLATBASE_WIN
static DWORD WINAPI loop_proxy(void* arg)
#else
static void* loop_proxy(void* arg)
#endif
{
    ProxyUdp* p = (ProxyUdp*)arg;
    WrtcUdp* list[3] = { p->sock[0], p->sock[1], p->waker };
    uint8_t ready[3], garbage[64];
    while (!atomic_get_inline(&p->stop))
    {
        uint64_t now = wrtc_now_us();
        int wait_ms = 50;
        thread_mutex_lock_inline(&p->lock);
        int prog = apply_program(p, now);
        if (prog >= 0 && prog < wait_ms) wait_ms = prog;
        deliver_expired(p, now);
        if (p->n_queue > 0)
        {
            uint64_t missing = p->queue[0].deliver_us > now ? p->queue[0].deliver_us - now : 0;
            int ms = (int)((missing + 999u) / 1000u);
            if (ms < wait_ms) wait_ms = ms;
        }
        thread_mutex_unlock_inline(&p->lock);

        int r = wrtc_udp_wait(list, 3, wait_ms, ready);
        if (r <= 0) continue;
        if (ready[2])
        {
            WrtcAddress o;
            while (wrtc_udp_receive(p->waker, garbage, sizeof garbage, &o, 0) > 0) {}
        }
        if (ready[0]) receive_side(p, 0);
        if (ready[1]) receive_side(p, 1);
    }
#ifdef XPLATBASE_WIN
    return 0;
#else
    return NULL;
#endif
}

ProxyUdp* proxy_udp_create(uint32_t seed)
{
    ProxyUdp* p = (ProxyUdp*)wrtc_alloc_zero(sizeof *p);
    if (!p) return NULL;
    p->rng = seed ? seed : 0x20261029u;
    thread_mutex_init_inline(&p->lock);
    p->queue = (ProxyPacket*)wrtc_alloc(sizeof(ProxyPacket) * PROXY_CAP_QUEUE);
    WrtcAddress lo;
    wrtc_address_loopback(&lo, 4, 0);
    int error = 0;
    p->sock[0] = wrtc_udp_open(&lo, &error);
    p->sock[1] = wrtc_udp_open(&lo, &error);
    p->waker = wrtc_udp_open(&lo, &error);
    if (!p->queue || !p->sock[0] || !p->sock[1] || !p->waker ||
        wrtc_udp_local(p->sock[0], &p->end[0]) != WRTC_OK ||
        wrtc_udp_local(p->sock[1], &p->end[1]) != WRTC_OK ||
        wrtc_udp_local(p->waker, &p->wake_end) != WRTC_OK)
    {
        proxy_udp_destroy(p);
        return NULL;
    }
    int status = 0;
    p->thr = thread_create(loop_proxy, p, &status);
    if (!p->thr) { proxy_udp_destroy(p); return NULL; }
    return p;
}

void proxy_udp_destroy(ProxyUdp* p)
{
    if (!p) return;
    if (p->thr)
    {
        atomic_set_inline(&p->stop, 1);
        wakes(p);
        thread_join(&p->thr);
    }
    wrtc_udp_close(p->sock[0]);
    wrtc_udp_close(p->sock[1]);
    wrtc_udp_close(p->waker);
    if (p->queue) wrtc_free(p->queue);
    if (p->passos) wrtc_free(p->passos);
    thread_mutex_destroy_inline(&p->lock);
    wrtc_free(p);
}

const WrtcAddress* proxy_udp_address(const ProxyUdp* p, int side)
{
    if (!p || (side != 0 && side != 1)) return NULL;
    return &p->end[side];
}

void proxy_udp_destination(ProxyUdp* p, int side, const WrtcAddress* real)
{
    if (!p || !real || (side != 0 && side != 1)) return;
    thread_mutex_lock_inline(&p->lock);
    p->par[side] = *real;
    thread_mutex_unlock_inline(&p->lock);
}

void proxy_udp_link(ProxyUdp* p, int of_side, const ProxyUdpLink* e)
{
    if (!p || !e || (of_side != 0 && of_side != 1)) return;
    thread_mutex_lock_inline(&p->lock);
    p->netLink[of_side] = *e;
    thread_mutex_unlock_inline(&p->lock);
    wakes(p);
}

void proxy_udp_both(ProxyUdp* p, const ProxyUdpLink* e)
{
    if (!p || !e) return;
    thread_mutex_lock_inline(&p->lock);
    p->netLink[0] = *e;
    p->netLink[1] = *e;
    thread_mutex_unlock_inline(&p->lock);
    wakes(p);
}

void proxy_udp_block(ProxyUdp* p, int isBlocked)
{
    if (!p) return;
    thread_mutex_lock_inline(&p->lock);
    p->netLink[0].isBlocked = isBlocked ? 1 : 0;
    p->netLink[1].isBlocked = isBlocked ? 1 : 0;
    thread_mutex_unlock_inline(&p->lock);
    wakes(p);
}

int proxy_udp_program(ProxyUdp* p, const ProxyStep* passos, int n, int repeat)
{
    if (!p || n < 0 || (n && !passos)) return WRTC_ERROR_ARGUMENT;
    ProxyStep* c = NULL;
    if (n)
    {
        c = (ProxyStep*)wrtc_alloc(sizeof(ProxyStep) * (size_t)n);
        if (!c) return WRTC_ERROR_MEMORY;
        memcpy(c, passos, sizeof(ProxyStep) * (size_t)n);
    }
    thread_mutex_lock_inline(&p->lock);
    if (p->passos) wrtc_free(p->passos);
    p->passos = c;
    p->n_passos = n;
    p->repeat = repeat;
    p->of_step = -1;
    p->prog_ini_us = wrtc_now_us();
    apply_program(p, p->prog_ini_us);
    thread_mutex_unlock_inline(&p->lock);
    wakes(p);
    return WRTC_OK;
}

int proxy_udp_step(ProxyUdp* p, uint32_t* ms)
{
    if (!p) return -1;
    thread_mutex_lock_inline(&p->lock);
    int i = p->n_passos ? p->of_step : -1;
    if (ms) *ms = (uint32_t)((wrtc_now_us() - p->prog_ini_us) / 1000u);
    thread_mutex_unlock_inline(&p->lock);
    return i;
}

void proxy_udp_counters(ProxyUdp* p, int of_side, ProxyUdpCounters* c)
{
    if (!p || !c || (of_side != 0 && of_side != 1)) return;
    thread_mutex_lock_inline(&p->lock);
    *c = p->ct[of_side];
    thread_mutex_unlock_inline(&p->lock);
}

void proxy_udp_clear_counters(ProxyUdp* p)
{
    if (!p) return;
    thread_mutex_lock_inline(&p->lock);
    memset(p->ct, 0, sizeof p->ct);
    thread_mutex_unlock_inline(&p->lock);
}
