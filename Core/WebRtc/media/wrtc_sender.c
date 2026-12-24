//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): envio de um fluxo RTP. Ver o .h.

#include "media/wrtc_sender.h"
#include "media/wrtc_stats.h"
#include "media/wrtc_sync.h"
#include "rtp/wrtc_rtp.h"
#include "base/wrtc_time.h"
#include "crypto/wrtc_crypto.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcSender");

#define MAX_PACKET 1600

typedef struct Hist
{
    uint8_t* buf;
    size_t   cap, n;
    uint16_t seq;
    int      has;
    uint64_t sent_us, resent_us;
} Hist;

struct WrtcSender
{
    WrtcSenderConfig     c;
    WrtcPacketizer     emp;
    uint16_t            seq, seq_rtx;
    uint64_t            ntp_zero;
    Hist*               hist;
    size_t              n_hist;            /* potencia de 2 */
    int                 first;          /* audio: marcador no primeiro pacote */
    int                 request_key, has_fir;
    uint16_t            key_seq;         /* SEQ do proximo pacote quando a ultima chave foi pedida */
    uint8_t             last_fir;
    uint32_t            rtt_us;
    uint8_t             loss;
    WrtcSenderCounters ct;
    uint64_t            retransmission_cut_us;   /* pacotes mandados antes disto nao sao reenviados */
};

WrtcSender* wrtc_sender_create(const WrtcSenderConfig* c, uint64_t now_us)
{
    if (!c || !c->ssrc) return NULL;
    WrtcSender* e = (WrtcSender*)wrtc_alloc_zero(sizeof *e);
    if (!e) return NULL;
    wrtc_counter_add(&g_alive);
    e->c = *c;
    if (!e->c.clock_rate) e->c.clock_rate = wrtc_format_clock(c->format);
    if (!e->c.payload_max) e->c.payload_max = 1100;
    if (!e->c.history_ms) e->c.history_ms = 1000;
    size_t h = c->history_packets ? c->history_packets : 1024;
    e->n_hist = 1;
    while (e->n_hist < h) e->n_hist <<= 1;
    e->hist = (Hist*)wrtc_alloc_zero(sizeof(Hist) * e->n_hist);
    if (!e->hist) { wrtc_sender_destroy(e); return NULL; }
    if (!c->seq_ts_fixed)
    {
        e->c.seq_initial = (uint16_t)(wrtc_random_u32() & 0x7FFF);   /* RFC 3550: inicio aleatorio */
        e->c.ts_initial = wrtc_random_u32();
    }
    e->seq = e->c.seq_initial;
    e->key_seq = e->seq;
    e->seq_rtx = (uint16_t)(wrtc_random_u32() & 0x7FFF);
    e->ntp_zero = c->ntp_zero ? c->ntp_zero : wrtc_ntp_now() - wrtc_us_to_ntp((int64_t)now_us);
    e->first = 1;
    wrtc_packetizer_init(&e->emp, c->format, e->c.payload_max);
    return e;
}

void wrtc_sender_destroy(WrtcSender* e)
{
    if (!e) return;
    if (e->hist)
    {
        for (size_t i = 0; i < e->n_hist; i++) if (e->hist[i].buf) wrtc_free(e->hist[i].buf);
        wrtc_free(e->hist);
    }
    wrtc_free(e);
    wrtc_counter_remove(&g_alive);
}

uint64_t wrtc_sender_ntp(const WrtcSender* e, uint64_t now_us) { return e->ntp_zero + wrtc_us_to_ntp((int64_t)now_us); }
uint32_t wrtc_sender_ts(const WrtcSender* e, uint64_t capture_us) { return e->c.ts_initial + wrtc_us_to_ticks(capture_us, e->c.clock_rate); }
uint32_t wrtc_sender_rtt_us(const WrtcSender* e) { return e ? e->rtt_us : 0; }
void     wrtc_sender_cut_retransmission(WrtcSender* e, uint64_t now_us) { if (e) e->retransmission_cut_us = now_us; }
uint8_t  wrtc_sender_loss(const WrtcSender* e) { return e ? e->loss : 0; }
uint16_t wrtc_sender_seq(const WrtcSender* e) { return e ? e->seq : 0; }
const WrtcSenderCounters* wrtc_sender_counters(const WrtcSender* e) { return e ? &e->ct : NULL; }

static void store(WrtcSender* e, uint16_t seq, const uint8_t* p, size_t n, uint64_t now)
{
    Hist* h = &e->hist[seq & (e->n_hist - 1)];
    if (h->cap < n)
    {
        size_t cap = (n + 255) & ~(size_t)255;
        uint8_t* b = (uint8_t*)wrtc_alloc(cap);
        if (!b) { h->has = 0; return; }
        if (h->buf) wrtc_free(h->buf);
        h->buf = b;
        h->cap = cap;
    }
    memcpy(h->buf, p, n);
    h->n = n;
    h->seq = seq;
    h->has = 1;
    h->sent_us = now;
    h->resent_us = 0;
}

int wrtc_sender_frame(WrtcSender* e, WrtcPacer* r, const uint8_t* q, size_t n, int input, uint64_t capture_us, uint64_t now_us)
{
    uint8_t payload[MAX_PACKET], packet[MAX_PACKET];
    if (!e || !r) return WRTC_ERROR_ARGUMENT;
    int error = wrtc_packetizer_frame(&e->emp, q, n, input);
    if (error != WRTC_OK) return error;
    int video = wrtc_format_video(e->c.format), fragment = wrtc_format_fragment(e->c.format);
    int cls = video ? WRTC_PACER_VIDEO : e->c.format == WRTC_FMT_OBJECT ? WRTC_PACER_OBJECT : WRTC_PACER_AUDIO;
    uint32_t ts = wrtc_sender_ts(e, capture_us);
    int last = 0, k = 0;
    while (!last)
    {
        int m = wrtc_packetizer_next(&e->emp, payload, sizeof payload, &last);
        if (m <= 0) return m < 0 ? m : WRTC_ERROR;
        WrtcRtp p;
        memset(&p, 0, sizeof p);
        p.pt = e->c.pt;
        p.seq = e->seq;
        p.ts = ts;
        p.ssrc = e->c.ssrc;
        p.marker = (uint8_t)(fragment ? last : e->first);
        static const uint8_t zero2[2] = { 0, 0 };
        if (e->c.ext_mid && e->c.mid[0]) wrtc_rtp_put_ext(&p, e->c.ext_mid, e->c.mid, (uint8_t)strlen(e->c.mid));
        if (e->c.ext_twcc) wrtc_rtp_put_ext(&p, e->c.ext_twcc, zero2, 2);   /* SEQ de transporte: na saida (wrtc_control) */
        p.payload = payload;
        p.n_payload = (size_t)m;
        int t = wrtc_rtp_write(&p, packet, sizeof packet);
        if (t <= 0) return t < 0 ? t : WRTC_ERROR;
        store(e, e->seq, packet, (size_t)t, now_us);
        int pr = wrtc_pacer_put(r, packet, (size_t)t, cls, now_us);
        e->seq++;
        e->first = 0;
        if (pr != WRTC_OK) continue;                          /* fila cheia: conta como perdido na rede */
        e->ct.packets++;
        e->ct.octets += m;
        k++;
    }
    e->ct.frames++;
    return k;
}

/* RFC 4588: o pacote do historico pelo RTX: mesmo cabecalho (ts, marcador, extensoes), SSRC/PT/SEQ
 * do RTX, OSN + carga. Devolve o tamanho ou erro (nao avanca o SEQ do RTX). */
static int build_rtx(const WrtcSender* e, const Hist* h, uint8_t* packet, size_t cap)
{
    uint8_t payload[MAX_PACKET];
    WrtcRtp p;
    if (wrtc_rtp_read(&p, h->buf, h->n) != WRTC_OK || p.n_payload + 2 > sizeof payload) return WRTC_ERROR_FORMAT;
    payload[0] = (uint8_t)(p.seq >> 8);
    payload[1] = (uint8_t)p.seq;
    memcpy(payload + 2, p.payload, p.n_payload);
    p.pt = e->c.pt_rtx;
    p.ssrc = e->c.ssrc_rtx;
    p.seq = e->seq_rtx;
    p.payload = payload;
    p.n_payload += 2;
    p.n_padding = 0;
    p.padding = NULL;
    int m = wrtc_rtp_write(&p, packet, cap);
    return m > 0 ? m : WRTC_ERROR;
}

int wrtc_sender_probe(WrtcSender* e, uint8_t* output, size_t cap)
{
    if (!e || !output) return WRTC_ERROR_ARGUMENT;
    if (!e->c.ssrc_rtx) return WRTC_ERROR_SUPPORT;
    const Hist* best = NULL;
    for (uint16_t k = 1; k <= 16; k++)
    {
        const Hist* h = &e->hist[(uint16_t)(e->seq - k) & (e->n_hist - 1)];
        if (h->has && h->seq == (uint16_t)(e->seq - k) && (!best || h->n > best->n)) best = h;
    }
    if (!best) return 0;
    int m = build_rtx(e, best, output, cap);
    if (m <= 0) return m;
    e->seq_rtx++;
    e->ct.probes++;
    return m;
}

int wrtc_sender_nack(WrtcSender* e, WrtcPacer* r, const uint16_t* seqs, int n, uint64_t now_us)
{
    uint8_t packet[MAX_PACKET];
    int k = 0;
    if (!e || !r || (!seqs && n)) return WRTC_ERROR_ARGUMENT;
    for (int i = 0; i < n; i++)
    {
        e->ct.nacks++;
        Hist* h = &e->hist[seqs[i] & (e->n_hist - 1)];
        int stale = h->has && now_us - h->sent_us > (uint64_t)e->c.history_ms * 1000u;
        int early = h->has && h->resent_us && now_us - h->resent_us < (uint64_t)e->rtt_us * 3 / 4;
        int cut = h->has && h->sent_us < e->retransmission_cut_us;
        if (!h->has || h->seq != seqs[i] || stale || early || cut)
        {
            e->ct.resends_denied++;
            /* ja mandado, ja fora do historico e depois do ultimo pedido de chave: so a chave resolve */
            int vanished = (!h->has || h->seq != seqs[i] || stale) && !cut;
            if (vanished && (int16_t)(seqs[i] - e->seq) < 0 && (int16_t)(seqs[i] - e->key_seq) >= 0)
            {
                e->request_key = 1;
                e->key_seq = e->seq;
                e->ct.keyframes_by_nack++;
            }
            continue;
        }
        const uint8_t* leave = h->buf;
        size_t t = h->n;
        if (e->c.ssrc_rtx)
        {
            int m = build_rtx(e, h, packet, sizeof packet);
            if (m <= 0) { e->ct.resends_denied++; continue; }
            leave = packet;
            t = (size_t)m;
        }
        if (wrtc_pacer_put(r, leave, t, WRTC_PACER_RETRANSMISSION, now_us) != WRTC_OK) { e->ct.resends_denied++; continue; }
        if (e->c.ssrc_rtx) e->seq_rtx++;
        h->resent_us = now_us;
        e->ct.resends++;
        k++;
    }
    return k;
}

void wrtc_sender_pli(WrtcSender* e) { if (e) { e->request_key = 1; e->key_seq = e->seq; e->ct.plis++; } }

void wrtc_sender_fir(WrtcSender* e, uint8_t seq_command)
{
    if (!e || (e->has_fir && e->last_fir == seq_command)) return;   /* o mesmo comando repetido */
    e->has_fir = 1;
    e->last_fir = seq_command;
    e->request_key = 1;
    e->key_seq = e->seq;
    e->ct.firs++;
}

int wrtc_sender_request_keyframe(WrtcSender* e)
{
    if (!e || !e->request_key) return 0;
    e->request_key = 0;
    return 1;
}

void wrtc_sender_rr(WrtcSender* e, const WrtcRtcpBlock* b, uint64_t now_us)
{
    if (!e || !b || b->ssrc != e->c.ssrc) return;
    e->ct.rrs++;
    e->loss = b->fraction;
    if (!b->lsr) return;                                      /* o outro lado ainda nao recebeu SR */
    uint32_t now = (uint32_t)(wrtc_sender_ntp(e, now_us) >> 16);
    uint32_t rtt = now - b->lsr - b->dlsr;                  /* em 1/65536 s */
    if ((int32_t)rtt < 0) return;
    e->rtt_us = (uint32_t)(((uint64_t)rtt * 1000000u + 32768u) >> 16);
}

int wrtc_sender_sr(WrtcSender* e, uint64_t now_us, WrtcRtcpWriter* w, const WrtcRtcpBlock* blocks, int n)
{
    if (!e || !w) return WRTC_ERROR_ARGUMENT;
    wrtc_rtcp_put_sr(w, e->c.ssrc, wrtc_sender_ntp(e, now_us), wrtc_sender_ts(e, now_us),
                     (uint32_t)e->ct.packets, (uint32_t)e->ct.octets, blocks, n);
    if (e->c.cname[0]) wrtc_rtcp_put_cname(w, e->c.ssrc, e->c.cname);
    return w->error ? WRTC_ERROR_SHORT : WRTC_OK;
}
