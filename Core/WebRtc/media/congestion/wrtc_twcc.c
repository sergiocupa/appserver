//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): feedback TWCC do lado que recebe. Ver o .h.

#include "media/congestion/wrtc_twcc.h"
#include "rtp/wrtc_rtp.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcTwccReceiver");

#define HIST        8192u
#define EMPTY       UINT64_MAX
#define TICK_US     250
#define BASE_US     64000                                     /* 256 ticks */
#define WRAP_US    ((int64_t)BASE_US << 24)                  /* o tempo de referencia tem 24 bits */

typedef struct Arrival { uint64_t seq; uint64_t arrival_us; } Arrival;

struct WrtcTwccReceiver
{
    WrtcTwccReceiverConfig     c;
    Arrival                    h[HIST];
    int                        has, ssrc_auto;
    uint64_t                   largest, window;
    uint8_t                    fb;
    uint64_t                   next_us;
    WrtcTwccReceiverCounters ct;
};

WrtcTwccReceiver* wrtc_twcc_receiver_create(const WrtcTwccReceiverConfig* c)
{
    WrtcTwccReceiver* r = (WrtcTwccReceiver*)wrtc_alloc_zero(sizeof *r);
    if (!r) return NULL;
    wrtc_counter_add(&g_alive);
    if (c) r->c = *c;
    if (!r->c.interval_ms) r->c.interval_ms = 100;
    if (r->c.max_per_packet <= 0) r->c.max_per_packet = 400;
    r->fb = r->c.fb_initial;
    r->ssrc_auto = r->c.ssrc_media == 0;
    for (unsigned i = 0; i < HIST; i++) r->h[i].seq = EMPTY;
    return r;
}

void wrtc_twcc_receiver_destroy(WrtcTwccReceiver* r)
{
    if (!r) return;
    wrtc_free(r);
    wrtc_counter_remove(&g_alive);
}

const WrtcTwccReceiverCounters* wrtc_twcc_receiver_counters(const WrtcTwccReceiver* r) { return r ? &r->ct : NULL; }

int wrtc_twcc_delta(int64_t de_us, int64_t ate_us, int16_t* delta)
{
    /* TransportFeedback::AddReceivedPacket: resto da volta, arredonda meio tick, divide truncando */
    int64_t d = (ate_us - de_us) % WRAP_US;
    if (d > WRAP_US / 2) { d -= WRAP_US; d -= TICK_US / 2; }
    else d += TICK_US / 2;
    d /= TICK_US;
    if (d < -32768 || d > 32767) return 0;
    *delta = (int16_t)d;
    return 1;
}

void wrtc_twcc_receiver_arrival(WrtcTwccReceiver* r, uint16_t seq, uint64_t arrival_us)
{
    if (!r) return;
    uint64_t e = r->has ? (uint64_t)((int64_t)r->largest + (int16_t)(uint16_t)(seq - (uint16_t)r->largest)) : (((uint64_t)1 << 32) | seq);
    if (!r->has) { r->has = 1; r->largest = e; r->window = e; r->next_us = arrival_us + (uint64_t)r->c.interval_ms * 1000u; }
    if (e + HIST / 2 < r->largest) { r->ct.old++; return; }   /* velho demais */
    Arrival* x = &r->h[e & (HIST - 1)];
    if (x->seq == e) { r->ct.repeated++; return; }
    x->seq = e;
    x->arrival_us = arrival_us;
    r->ct.arrivals++;
    if (e > r->largest) r->largest = e;
    if (e < r->window) { r->window = e; r->ct.window_backed_off++; }      /* chegou depois do feedback: informa de novo */
    if (r->largest >= r->window + HIST) r->window = r->largest - HIST + 1;
}

int wrtc_twcc_receiver_packet(WrtcTwccReceiver* r, const uint8_t* p, size_t n, uint8_t ext_id, uint64_t arrival_us)
{
    WrtcRtp x;
    uint32_t v;
    if (!r || !p) return WRTC_ERROR_ARGUMENT;
    if (wrtc_rtp_read(&x, p, n) != WRTC_OK) return WRTC_ERROR_FORMAT;
    if (!ext_id || wrtc_rtp_ext_value(&x, ext_id, &v) != WRTC_OK) return 0;
    const WrtcRtpExt* e = wrtc_rtp_ext(&x, ext_id);
    if (!e || e->n != 2) return 0;
    if (r->ssrc_auto) r->c.ssrc_media = x.ssrc;
    wrtc_twcc_receiver_arrival(r, (uint16_t)v, arrival_us);
    return 1;
}

uint64_t wrtc_twcc_receiver_deadline(const WrtcTwccReceiver* r, uint64_t now_us)
{
    if (!r || !r->has || r->window > r->largest) return UINT64_MAX;
    return r->next_us > now_us ? r->next_us : now_us;
}

static const Arrival* arrived(const WrtcTwccReceiver* r, uint64_t e)
{
    const Arrival* x = &r->h[e & (HIST - 1)];
    return x->seq == e ? x : NULL;
}

int wrtc_twcc_receiver_rtcp(WrtcTwccReceiver* r, uint64_t now_us, WrtcRtcpWriter* w, int force)
{
    WrtcTwccPacket v[1024];
    int packets = 0;
    if (!r || !w) return WRTC_ERROR_ARGUMENT;
    if (!r->has || r->window > r->largest || (!force && now_us < r->next_us)) return 0;
    int max = r->c.max_per_packet < 1024 ? r->c.max_per_packet : 1024;
    while (r->window <= r->largest)
    {
        /* referencia: o primeiro recebido da janela */
        uint64_t e = r->window;
        while (e <= r->largest && !arrived(r, e)) e++;
        if (e > r->largest) { r->window = r->largest + 1; break; }
        int64_t first = (int64_t)arrived(r, e)->arrival_us;
        int64_t ref = (first % WRAP_US) / BASE_US;
        int64_t last = ref * BASE_US;
        int n = 0, end = -1;
        for (e = r->window; e <= r->largest && n < max; e++)
        {
            const Arrival* x = arrived(r, e);
            if (!x) { v[n].seq = (uint16_t)e; v[n].symbol = 0; v[n].delta = 0; n++; continue; }
            int16_t d;
            if (!wrtc_twcc_delta(last, (int64_t)(x->arrival_us % (uint64_t)WRAP_US), &d)) break;   /* abre outro feedback */
            v[n].seq = (uint16_t)e;
            v[n].symbol = (uint8_t)(d >= 0 && d <= 255 ? 1 : 2);
            v[n].delta = d;
            last += (int64_t)d * TICK_US;
            end = n++;
        }
        if (end < 0)
        {
            /* a janela comeca com mais perdidos do que cabem num feedback (depois de um corte): eles
             * saem assim mesmo, so perdidos (como o libwebrtc informa a perda). Antes, o laco parava
             * aqui sem andar a janela e o feedback sumia ate passarem HIST pacotes. */
            if (n < max) break;
            end = n - 1;
        }
        WrtcTwcc cab;
        cab.ssrc = r->c.local_ssrc;
        cab.ssrc_media = r->c.ssrc_media;
        cab.base_seq = (uint16_t)r->window;
        cab.n_status = (uint16_t)(end + 1);
        cab.ref_time = (int32_t)ref;
        cab.fb_count = r->fb;
        size_t before = w->n;
        wrtc_rtcp_put_twcc(w, &cab, v, end + 1);
        if (w->error) { w->n = before; w->error = 0; break; }     /* nao coube: fica para a proxima */
        r->fb++;
        r->window += (uint64_t)(end + 1);
        r->ct.feedbacks++;
        packets++;
    }
    r->next_us = now_us + (uint64_t)r->c.interval_ms * 1000u;
    return packets;
}
