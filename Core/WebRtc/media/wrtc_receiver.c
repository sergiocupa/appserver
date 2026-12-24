//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): recepcao de um fluxo RTP. Ver o .h.

#include "media/wrtc_receiver.h"
#include "rtp/wrtc_rtp.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcReceiver");

#define EMPTY     UINT64_MAX
#define MAX_PAYLOAD 1500
#define MAX_NACK  256

typedef struct Slot
{
    uint64_t seq;                 /* SEQ estendido nesta vaga; VAZIA = livre */
    uint8_t  missing;               /* esperado e ainda nao chegou */
    uint8_t  no_nack;            /* perda grande: nao pede, desiste na hora */
    uint8_t  attempts;
    uint8_t  marker;
    uint32_t ts;
    uint8_t* buf;
    uint16_t n;
    uint64_t seen_us, last_nack_us;
} Slot;

struct WrtcReceiver
{
    WrtcReceiverConfig     c;
    WrtcDepacketizer*    d;
    WrtcStatistic        est;
    WrtcSync          sinc;
    Slot*                  v;
    uint64_t               mask;
    int                    has, delivered;
    uint64_t               next, largest;       /* proximo a entregar; maior que chegou */
    size_t                 n_missing;
    uint8_t**              free_list;            /* buffers de carga para reuso */
    size_t                 n_free, n_buffers;
    uint32_t               rtt_us;
    int                    request_key, has_request;
    uint64_t               last_request_us;
    uint8_t                fir_seq;
    WrtcReceiverCounters ct;
};

WrtcReceiver* wrtc_receiver_create(const WrtcReceiverConfig* c)
{
    if (!c || !c->ssrc) return NULL;
    WrtcReceiver* r = (WrtcReceiver*)wrtc_alloc_zero(sizeof *r);
    if (!r) return NULL;
    wrtc_counter_add(&g_alive);
    r->c = *c;
    if (!r->c.clock_rate) r->c.clock_rate = wrtc_format_clock(c->format);
    if (!r->c.key_interval_ms) r->c.key_interval_ms = 200;
    size_t cap = 1;
    while (cap < (c->capacity ? c->capacity : 1024)) cap <<= 1;
    r->c.capacity = cap;
    r->mask = cap - 1;
    r->rtt_us = 100000;
    r->v = (Slot*)wrtc_alloc_zero(sizeof(Slot) * cap);
    r->free_list = (uint8_t**)wrtc_alloc_zero(sizeof(uint8_t*) * cap);
    r->d = wrtc_depacketizer_create(c->format, c->limit_frame);
    if (!r->v || !r->free_list || !r->d) { wrtc_receiver_destroy(r); return NULL; }
    for (size_t i = 0; i < cap; i++) r->v[i].seq = EMPTY;
    wrtc_stats_init(&r->est, c->ssrc, r->c.clock_rate);
    wrtc_sync_init(&r->sinc, r->c.clock_rate);
    return r;
}

void wrtc_receiver_destroy(WrtcReceiver* r)
{
    if (!r) return;
    if (r->v) for (size_t i = 0; i <= r->mask; i++) if (r->v[i].buf) wrtc_free(r->v[i].buf);
    if (r->free_list)
    {
        for (size_t i = 0; i < r->n_free; i++) wrtc_free(r->free_list[i]);
        wrtc_free(r->free_list);
    }
    if (r->v) wrtc_free(r->v);
    wrtc_depacketizer_destroy(r->d);
    wrtc_free(r);
    wrtc_counter_remove(&g_alive);
}

const WrtcReceiverCounters* wrtc_receiver_counters(const WrtcReceiver* r) { return r ? &r->ct : NULL; }
const WrtcDepacketizerCounters* wrtc_receiver_frames(const WrtcReceiver* r) { return r ? wrtc_depacketizer_counters(r->d) : NULL; }
const WrtcStatistic* wrtc_receiver_statistic(const WrtcReceiver* r) { return r ? &r->est : NULL; }
void wrtc_receiver_rtt(WrtcReceiver* r, uint32_t rtt_us) { if (r && rtt_us) r->rtt_us = rtt_us; }

static void release(WrtcReceiver* r, Slot* s)
{
    if (s->buf)
    {
        if (r->n_free <= r->mask) r->free_list[r->n_free++] = s->buf;
        else wrtc_free(s->buf);
        s->buf = NULL;
    }
    if (s->missing && r->n_missing) r->n_missing--;
    s->missing = 0;
    s->seq = EMPTY;
}

static uint64_t wait_us(const WrtcReceiver* r)
{
    uint64_t reorder = (uint64_t)r->c.wait_reorder_ms * 1000u;
    if (r->c.wait_max_ms) return (uint64_t)r->c.wait_max_ms * 1000u;
    if (!r->c.nack) return reorder > 50000 ? reorder : 50000;
    uint64_t e = 4u * (uint64_t)r->rtt_us + reorder;
    if (e < 200000) e = 200000;
    if (e > 1000000) e = 1000000;
    return e;
}

static uint64_t give_up_em(const WrtcReceiver* r, const Slot* s) { return s->no_nack ? s->seen_us : s->seen_us + wait_us(r); }

static uint64_t next_nack(const WrtcReceiver* r, const Slot* s)
{
    if (s->attempts == 0) return s->seen_us + (uint64_t)r->c.wait_reorder_ms * 1000u;
    uint64_t interval = (uint64_t)r->rtt_us + r->rtt_us / 4;   /* o reenvio ainda passa pelo ritmo de la */
    if (interval < 10000) interval = 10000;
    return s->last_nack_us + interval;
}

static int can_nack(const WrtcReceiver* r, const Slot* s) { return r->c.nack && !s->no_nack && s->attempts < WRTC_NACK_MAX_ATTEMPTS; }

/* Desiste de tudo antes de 'novo_prox' (a janela andou alem da capacidade). */
static void anda_window(WrtcReceiver* r, uint64_t new_next)
{
    for (uint64_t e = r->next; e < new_next && e <= r->largest; e++)
    {
        Slot* s = &r->v[e & r->mask];
        if (s->seq != e) continue;
        if (s->missing) r->ct.given_up++;
        release(r, s);
    }
    r->next = new_next;
    if (r->largest < new_next - 1) r->largest = new_next - 1;
    r->request_key = 1;
}

int wrtc_receiver_rtp(WrtcReceiver* r, const uint8_t* p, size_t n, uint64_t now_us)
{
    WrtcRtp x;
    if (!r || !p) return WRTC_ERROR_ARGUMENT;
    if (wrtc_rtp_read(&x, p, n) != WRTC_OK) { r->ct.malformed++; return WRTC_ERROR_FORMAT; }
    const uint8_t* payload = x.payload;
    size_t nc = x.n_payload;
    uint16_t seq = x.seq;
    int media = x.ssrc == r->c.ssrc && x.pt == r->c.pt;
    if (media) r->ct.packets++;
    else if (r->c.ssrc_rtx && x.ssrc == r->c.ssrc_rtx && x.pt == r->c.pt_rtx)
    {
        r->ct.rtx++;
        if (nc < 2) { r->ct.probes++; return 0; }            /* so padding: sonda de banda */
        seq = (uint16_t)((payload[0] << 8) | payload[1]);
        payload += 2;
        nc -= 2;
    }
    else { r->ct.out_of_window++; return 0; }
    if (nc > MAX_PAYLOAD) { r->ct.malformed++; return WRTC_ERROR_FORMAT; }

    uint64_t ext = r->has ? (uint64_t)((int64_t)r->largest + (int16_t)(uint16_t)(seq - (uint16_t)r->largest)) : (((uint64_t)1 << 32) | seq);
    if (!r->has) { r->has = 1; r->next = ext; r->largest = ext - 1; }
    Slot* s = &r->v[ext & r->mask];
    int nacked = s->seq == ext && s->missing && s->attempts > 0;
    if (media) wrtc_stats_packet(&r->est, x.seq, x.ts, now_us, nacked || ext < r->next || (s->seq == ext && !s->missing));
    if (ext < r->next && !r->delivered && r->next - ext < 64)
    {
        /* comeco do fluxo fora de ordem: a janela recua (nada foi entregue ainda) */
        for (uint64_t e = ext + 1; e < r->next; e++)
        {
            Slot* f = &r->v[e & r->mask];
            if (f->seq != EMPTY) release(r, f);
            f->seq = e;
            f->missing = 1;
            f->no_nack = 0;
            f->attempts = 0;
            f->seen_us = now_us;
            f->last_nack_us = 0;
            r->n_missing++;
        }
        r->next = ext;
    }
    if (ext < r->next) { r->ct.late_count++; return 0; }      /* ja entregue ou dado por perdido */
    if (s->seq == ext && !s->missing) { r->ct.repeated++; return 0; }

    if (ext >= r->next + r->mask + 1) anda_window(r, ext - r->mask);
    if (ext > r->largest)
    {
        uint64_t gap = ext - r->largest - 1;
        if (gap)
        {
            int large = r->c.nack && r->n_missing + gap > (r->mask + 1) / 2;
            if (large) { r->ct.requests_large++; r->request_key = 1; }
            for (uint64_t e = r->largest + 1; e < ext; e++)
            {
                Slot* f = &r->v[e & r->mask];
                if (f->seq != EMPTY) release(r, f);
                f->seq = e;
                f->missing = 1;
                f->no_nack = (uint8_t)large;               /* sem NACK negociado: so espera a reordenacao */
                f->attempts = 0;
                f->seen_us = now_us;
                f->last_nack_us = 0;
                r->n_missing++;
            }
        }
        r->largest = ext;
    }
    s = &r->v[ext & r->mask];
    if (s->seq == ext && s->missing)
    {
        if (s->attempts) r->ct.recovered++;
        r->n_missing--;
        s->missing = 0;
    }
    else if (s->seq != EMPTY && s->seq != ext) release(r, s);
    if (!s->buf && nc)
    {
        s->buf = r->n_free ? r->free_list[--r->n_free] : (uint8_t*)wrtc_alloc(MAX_PAYLOAD);
        if (!s->buf) { s->seq = ext; s->missing = 1; s->no_nack = 1; r->n_missing++; return WRTC_ERROR_MEMORY; }
    }
    if (nc) memcpy(s->buf, payload, nc);
    s->seq = ext;
    s->missing = 0;
    s->n = (uint16_t)nc;
    s->ts = x.ts;
    s->marker = x.marker;
    return 1;
}

int wrtc_receiver_frame(WrtcReceiver* r, uint64_t now_us, WrtcFrame* q)
{
    if (!r || !q) return WRTC_ERROR_ARGUMENT;
    while (r->has && r->next <= r->largest)
    {
        Slot* s = &r->v[r->next & r->mask];
        if (s->seq == r->next && !s->missing)
        {
            int res = wrtc_depacketizer_put(r->d, (uint16_t)r->next, s->ts, s->marker, s->buf, s->n, q);
            r->delivered = 1;
            release(r, s);
            r->next++;
            if (wrtc_depacketizer_request_keyframe(r->d)) r->request_key = 1;
            if (res == 1) return 1;
            continue;
        }
        if (s->seq == r->next && s->missing)
        {
            if (now_us < give_up_em(r, s)) return 0;
            r->ct.given_up++;
            release(r, s);
        }
        r->next++;
    }
    return 0;
}

uint64_t wrtc_receiver_deadline(const WrtcReceiver* r, uint64_t now_us)
{
    if (!r) return UINT64_MAX;
    uint64_t p = UINT64_MAX;
    if (r->request_key && (r->c.pli || r->c.fir))
    {
        uint64_t t = r->has_request ? r->last_request_us + (uint64_t)r->c.key_interval_ms * 1000u : now_us;
        if (t < p) p = t;
    }
    if (!r->has || r->next > r->largest) return p;
    const Slot* s = &r->v[r->next & r->mask];
    if (s->seq == r->next && !s->missing) return now_us;      /* ha o que entregar */
    if (s->seq == r->next && s->missing && give_up_em(r, s) < p) p = give_up_em(r, s);
    if (r->n_missing && r->c.nack)
        for (uint64_t e = r->next; e <= r->largest; e++)
        {
            const Slot* f = &r->v[e & r->mask];
            if (f->seq == e && f->missing && can_nack(r, f) && next_nack(r, f) < p) p = next_nack(r, f);
        }
    return p < now_us ? now_us : p;
}

int wrtc_receiver_rtcp(WrtcReceiver* r, uint64_t now_us, WrtcRtcpWriter* w)
{
    uint16_t seqs[MAX_NACK];
    int packets = 0, k = 0;
    if (!r || !w) return WRTC_ERROR_ARGUMENT;
    /* um NACK por chamada, com o que cabe no espaco livre (12 de cabecalho, ate 4 por SEQ, e 12
     * guardados para o PLI); o que nao coube fica devido e o prazo chama de novo */
    size_t avail = w->cap > w->n ? w->cap - w->n : 0;
    int max = avail >= 28 ? (int)((avail - 24) / 4) : 0;
    if (max > MAX_NACK) max = MAX_NACK;
    if (r->c.nack && r->n_missing && r->has && max > 0)
    {
        for (uint64_t e = r->next; e <= r->largest && k < max; e++)
        {
            Slot* s = &r->v[e & r->mask];
            if (s->seq != e || !s->missing || !can_nack(r, s) || now_us < next_nack(r, s)) continue;
            seqs[k++] = (uint16_t)e;
            s->attempts++;
            s->last_nack_us = now_us;
            r->ct.nacks++;
        }
        if (k)
        {
            wrtc_rtcp_put_nack(w, r->c.local_ssrc, r->c.ssrc, seqs, k);
            r->ct.packets_nack++;
            packets++;
        }
    }
    if (r->request_key && (r->c.pli || r->c.fir)
        && (!r->has_request || now_us >= r->last_request_us + (uint64_t)r->c.key_interval_ms * 1000u))
    {
        if (r->c.pli) { wrtc_rtcp_put_pli(w, r->c.local_ssrc, r->c.ssrc); r->ct.plis++; }
        else
        {
            WrtcRtcpFir f;
            f.ssrc = r->c.ssrc;
            f.seq = r->fir_seq++;                             /* um numero por pedido novo (RFC 5104) */
            wrtc_rtcp_put_fir(w, r->c.local_ssrc, &f, 1);
            r->ct.firs++;
        }
        r->request_key = 0;
        r->has_request = 1;
        r->last_request_us = now_us;
        packets++;
    }
    return w->error ? WRTC_ERROR_SHORT : packets;
}

int wrtc_receiver_request_keyframe(WrtcReceiver* r)
{
    if (!r || !(r->c.pli || r->c.fir)) return 0;
    r->request_key = 1;
    return 1;
}

void wrtc_receiver_block(WrtcReceiver* r, uint64_t now_us, WrtcRtcpBlock* b)
{
    if (r && b) wrtc_stats_block(&r->est, now_us, b);
}

void wrtc_receiver_sr(WrtcReceiver* r, uint64_t ntp, uint32_t rtp_ts, uint64_t now_us)
{
    if (!r) return;
    wrtc_stats_sr(&r->est, ntp, now_us);
    wrtc_sync_sr(&r->sinc, ntp, rtp_ts);
}

int wrtc_receiver_instant(const WrtcReceiver* r, uint32_t ts, int64_t* ntp_us)
{
    return r ? wrtc_sync_instant(&r->sinc, ts, ntp_us) : 0;
}
