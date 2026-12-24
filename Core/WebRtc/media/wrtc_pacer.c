//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): ritmo de envio. Ver o .h.

#include "media/wrtc_pacer.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcPacer");

typedef struct No
{
    uint8_t* buf;
    size_t   cap, n;
    uint64_t input;
    int      next;
} No;

struct WrtcPacer
{
    uint32_t rate_bps, factor_x10, queue_max_ms;
    int      radio, limited;                 /* modo radio: a fonte passa da taxa, a media fica em 1,0 x */
    double   average_debt;                    /* o balde que esvazia a 1,0 x a taxa */
    double   input_bps, window_bytes;       /* o que entra no ritmo: media movel e a janela de 500 ms */
    double   average_rate;                      /* a taxa na mesma media movel (a fonte segue a taxa com atraso) */
    uint64_t window_ini;
    size_t   max;
    No*      nos;
    int      n_nos, cap_nos, avail;
    int      head[WRTC_PACER_CLASSES], tail[WRTC_PACER_CLASSES];
    size_t   queue_bytes;
    double   debt;              /* bytes no balde */
    uint64_t last;
    int      has_last;
    WrtcPacerCounters ct;
};

WrtcPacer* wrtc_pacer_create(const WrtcPacerConfig* c)
{
    WrtcPacer* r = (WrtcPacer*)wrtc_alloc_zero(sizeof *r);
    if (!r) return NULL;
    wrtc_counter_add(&g_alive);
    r->rate_bps = c ? c->rate_bps : 0;
    r->factor_x10 = c && c->factor_x10 ? c->factor_x10 : 25;
    r->queue_max_ms = c && c->queue_max_ms ? c->queue_max_ms : 2000;
    r->radio = c ? c->radio : 0;
    r->average_rate = (double)r->rate_bps;
    r->max = c && c->max_packets ? c->max_packets : 4096;
    r->avail = -1;
    for (int i = 0; i < WRTC_PACER_CLASSES; i++) r->head[i] = r->tail[i] = -1;
    return r;
}

void wrtc_pacer_destroy(WrtcPacer* r)
{
    if (!r) return;
    for (int i = 0; i < r->n_nos; i++) if (r->nos[i].buf) wrtc_free(r->nos[i].buf);
    if (r->nos) wrtc_free(r->nos);
    wrtc_free(r);
    wrtc_counter_remove(&g_alive);
}

void wrtc_pacer_rate(WrtcPacer* r, uint32_t rate_bps) { if (r) r->rate_bps = rate_bps; }
size_t wrtc_pacer_queue_bytes(const WrtcPacer* r) { return r ? r->queue_bytes : 0; }
const WrtcPacerCounters* wrtc_pacer_counters(const WrtcPacer* r) { return r ? &r->ct : NULL; }

static int take_no(WrtcPacer* r)
{
    if (r->avail >= 0)
    {
        int i = r->avail;
        r->avail = r->nos[i].next;
        return i;
    }
    if (r->n_nos == r->cap_nos)
    {
        if ((size_t)r->cap_nos >= r->max) return -1;
        int fresh = r->cap_nos ? r->cap_nos * 2 : 64;
        if ((size_t)fresh > r->max) fresh = (int)r->max;
        No* v = (No*)wrtc_alloc_zero(sizeof(No) * (size_t)fresh);
        if (!v) return -1;
        if (r->nos) { memcpy(v, r->nos, sizeof(No) * (size_t)r->n_nos); wrtc_free(r->nos); }
        r->nos = v;
        r->cap_nos = fresh;
    }
    return r->n_nos++;
}

int wrtc_pacer_put(WrtcPacer* r, const uint8_t* p, size_t n, int cls, uint64_t now_us)
{
    if (!r || !p || !n || cls < 0 || cls >= WRTC_PACER_CLASSES) return WRTC_ERROR_ARGUMENT;
    int i = take_no(r);
    if (i < 0) { r->ct.dropped++; return WRTC_ERROR_SUPPORT; }
    No* x = &r->nos[i];
    if (x->cap < n)
    {
        size_t cap = (n + 255) & ~(size_t)255;
        uint8_t* b = (uint8_t*)wrtc_alloc(cap);
        if (!b) { x->next = r->avail; r->avail = i; return WRTC_ERROR_MEMORY; }
        if (x->buf) wrtc_free(x->buf);
        x->buf = b;
        x->cap = cap;
    }
    memcpy(x->buf, p, n);
    x->n = n;
    x->input = now_us;
    if (r->radio)
    {
        /* taxa de entrada: janelas de 500 ms, media movel de ~3 s; liga o limite acima de 1,5 x a
         * taxa e solta abaixo de 1,2 x. A taxa entra na mesma media: quando ela cai de repente
         * (queda, banda estreita), a media da entrada ainda traz a taxa antiga; comparada com a
         * taxa de agora, a fonte que se adapta pareceria passar dela por ~3 s, e o limite com a
         * fila envelhecendo descartaria o video bem na hora em que ele precisa do quadro-chave */
        if (!r->window_ini) r->window_ini = now_us;
        r->window_bytes += (double)n;
        if (now_us >= r->window_ini + 500000u)
        {
            double bps = r->window_bytes * 8e6 / (double)(now_us - r->window_ini);
            r->input_bps = r->input_bps ? r->input_bps * 0.85 + bps * 0.15 : bps;
            r->average_rate = r->average_rate ? r->average_rate * 0.85 + (double)r->rate_bps * 0.15 : (double)r->rate_bps;
            r->window_bytes = 0;
            r->window_ini = now_us;
            if (r->rate_bps && r->input_bps > 1.5 * r->average_rate) r->limited = 1;
            else if (!r->rate_bps || r->input_bps < 1.2 * r->average_rate) r->limited = 0;
            r->ct.limited = r->limited;
            r->ct.input_bps = (uint32_t)r->input_bps;
        }
    }
    x->next = -1;
    if (r->tail[cls] >= 0) r->nos[r->tail[cls]].next = i;
    else r->head[cls] = i;
    r->tail[cls] = i;
    r->queue_bytes += n;
    r->ct.entered++;
    return WRTC_OK;
}

/* Taxa do balde em bits/s: alvo x fator, ou o que for preciso para a fila nao passar do maximo. */
static double rate(const WrtcPacer* r, uint64_t now, int* accelerated)
{
    double t = (double)r->rate_bps * r->factor_x10 / 10.0;
    *accelerated = 0;
    if (r->radio)
    {
        return t;                                             /* sem aceleracao; a media fica pelo outro balde */
    }
    uint64_t stale = UINT64_MAX;
    for (int c = 1; c < WRTC_PACER_CLASSES; c++)
        if (r->head[c] >= 0 && r->nos[r->head[c]].input < stale) stale = r->nos[r->head[c]].input;
    if (stale != UINT64_MAX && r->queue_bytes)
    {
        uint64_t age = now > stale ? now - stale : 0, max = (uint64_t)r->queue_max_ms * 1000u;
        uint64_t remains = max > age + 1000 ? max - age : 1000;
        double needed = (double)r->queue_bytes * 8e6 / (double)remains;
        if (needed > t) { t = needed; *accelerated = 1; }
    }
    return t;
}

/* Modo radio: bytes acima da media que podem sair de uma vez (500 ms na taxa: o quadro-chave e a
 * rajada de reenvios depois de uma queda curta). */
static double burst_radio(const WrtcPacer* r) { return (double)r->rate_bps * 0.5 / 8.0; }

static void drain(WrtcPacer* r, uint64_t now)
{
    int a;
    if (r->has_last && now > r->last)
    {
        /* credito de ate 5 ms na taxa do balde (12/11): sem ele, cada despertar de quem chama
         * soltava um pacote so (a divida nao ficava negativa), e a vazao ficava presa a quantas
         * vezes por segundo a thread acorda (~1 por ms: ~700 a 1000 pacotes/s, 6 a 9 Mbit/s),
         * qualquer que fosse a taxa; um arquivo de 9 Mbit/s fazia 1,5 s de fila. Com o credito,
         * sai num despertar o que o tempo passado permite; a rajada nao passa de 5 ms na taxa. */
        double t = rate(r, now, &a);
        r->debt -= (double)(now - r->last) * t / 8e6;
        double credit = t * 0.005 / 8.0;
        if (r->debt < -credit) r->debt = -credit;
        r->average_debt -= (double)(now - r->last) * (double)r->rate_bps / 8e6;
        if (r->average_debt < 0) r->average_debt = 0;
    }
    if (!r->has_last || now > r->last) r->last = now;
    r->has_last = 1;
}

static int choose(const WrtcPacer* r, int can_wait)
{
    if (r->head[WRTC_PACER_AUDIO] >= 0) return WRTC_PACER_AUDIO;
    if (!can_wait)
        for (int c = 1; c < WRTC_PACER_CLASSES; c++) if (r->head[c] >= 0) return c;
    return -1;
}

int wrtc_pacer_drop(WrtcPacer* r, int cls)
{
    if (!r || cls < 0 || cls >= WRTC_PACER_CLASSES) return WRTC_ERROR_ARGUMENT;
    int k = 0;
    while (r->head[cls] >= 0)
    {
        int i = r->head[cls];
        No* x = &r->nos[i];
        r->head[cls] = x->next;
        x->next = r->avail;
        r->avail = i;
        r->queue_bytes -= x->n;
        r->ct.dropped++;
        r->ct.dropped_by_class[cls]++;
        k++;
    }
    r->tail[cls] = -1;
    return k;
}

/* Modo radio: tira da frente de cada classe (menos o audio) o que ja esperou demais. */
static void drop_old(WrtcPacer* r, uint64_t now)
{
    uint64_t max = (uint64_t)r->queue_max_ms * 1000u;
    for (int c = 1; c < WRTC_PACER_CLASSES; c++)
        while (r->head[c] >= 0 && now > r->nos[r->head[c]].input + max)
        {
            int i = r->head[c];
            No* x = &r->nos[i];
            r->head[c] = x->next;
            if (r->head[c] < 0) r->tail[c] = -1;
            x->next = r->avail;
            r->avail = i;
            r->queue_bytes -= x->n;
            r->ct.dropped++;
            r->ct.dropped_by_class[c]++;
        }
}

int wrtc_pacer_next(WrtcPacer* r, uint64_t now_us, uint8_t* buf, size_t cap, int* cls)
{
    if (!r || !buf) return WRTC_ERROR_ARGUMENT;
    drain(r, now_us);
    if (r->radio && r->rate_bps) drop_old(r, now_us);
    int unpaced = r->rate_bps == 0;
    int c = choose(r, !unpaced && (r->debt > 0.5 || (r->limited && r->average_debt > burst_radio(r))));
    if (c < 0) return 0;
    int i = r->head[c];
    No* x = &r->nos[i];
    if (x->n > cap) return WRTC_ERROR_SHORT;
    int accelerated = 0;
    if (!unpaced) { rate(r, now_us, &accelerated); if (accelerated && c != WRTC_PACER_AUDIO) r->ct.accelerations++; }
    memcpy(buf, x->buf, x->n);
    int n = (int)x->n;
    r->head[c] = x->next;
    if (r->head[c] < 0) r->tail[c] = -1;
    x->next = r->avail;
    r->avail = i;
    r->queue_bytes -= x->n;
    if (!unpaced)
    {
        r->debt += (double)x->n;
        r->average_debt += (double)x->n;
        /* sem o limite, o balde da media nao acumula divida alem da rajada (ao ligar, nao trava) */
        if (!r->limited && r->average_debt > burst_radio(r)) r->average_debt = burst_radio(r);
    }
    uint64_t wait_obj = now_us > x->input ? now_us - x->input : 0;
    if (wait_obj > r->ct.largest_wait_us) r->ct.largest_wait_us = wait_obj;
    r->ct.left++;
    r->ct.bytes += n;
    if (cls) *cls = c;
    return n;
}

uint64_t wrtc_pacer_deadline(const WrtcPacer* r, uint64_t now_us)
{
    if (!r || !r->queue_bytes) return UINT64_MAX;
    if (r->rate_bps == 0 || r->head[WRTC_PACER_AUDIO] >= 0) return now_us;
    int a;
    double t = rate(r, now_us, &a);
    double d = r->debt;
    if (r->has_last && now_us > r->last) d -= (double)(now_us - r->last) * t / 8e6;
    uint64_t pz = d <= 0.5 ? now_us : now_us + (uint64_t)(d * 8e6 / t) + 1;
    if (r->limited)
    {
        /* o balde da media: espera ele baixar ate a rajada permitida */
        double m = r->average_debt;
        if (r->has_last && now_us > r->last) m -= (double)(now_us - r->last) * (double)r->rate_bps / 8e6;
        double surplus = m - burst_radio(r);
        if (surplus > 0)
        {
            uint64_t pm = now_us + (uint64_t)(surplus * 8e6 / (double)r->rate_bps) + 1;
            if (pm > pz) pz = pm;
        }
        /* o mais velho da fila ainda vai ser descartado: acorda para isso tambem */
    }
    return pz;
}
