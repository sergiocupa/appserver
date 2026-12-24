//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): instante de captura pelo SR. Ver o .h.

#include "media/wrtc_sync.h"
#include <string.h>

#define OFF_LINE_US 50000
#define BASE_MIN_US     500000            /* SRs mais juntos que isto nao dao a inclinacao */

int64_t wrtc_ntp_to_us(uint64_t ntp)
{
    uint64_t seg = ntp >> 32, fr = ntp & 0xFFFFFFFFu;
    return (int64_t)(seg * 1000000u + ((fr * 1000000u + 0x80000000u) >> 32));
}

uint64_t wrtc_us_to_ntp(int64_t us)
{
    uint64_t u = (uint64_t)us, seg = u / 1000000u, rest = u % 1000000u;
    return (seg << 32) | (((rest << 32) + 500000u) / 1000000u);
}

void wrtc_sync_init(WrtcSync* s, uint32_t clock_rate)
{
    memset(s, 0, sizeof *s);
    s->clock_rate = clock_rate ? clock_rate : 90000;
    s->slope = 1e6 / s->clock_rate;
}

/* Reta pelos minimos quadrados, com os dados centrados no SR mais recente. */
static void adjust(WrtcSync* s)
{
    int u = (s->next + WRTC_SYNC_MAX - 1) % WRTC_SYNC_MAX;
    s->ref_ntp = s->ntp_us[u];
    s->ref_rtp = s->rtp[u];
    s->slope = 1e6 / s->clock_rate;
    if (s->n < 2) return;
    /* dois SR colados (o primeiro de um fluxo e o seguinte logo depois): o arredondamento de 1 tique
     * no timestamp viraria uma inclinacao errada em ate 1% (no G.711, 125 us em poucos ms). A reta
     * so sai dos SR quando eles cobrem ao menos BASE_MIN_US; antes, vale o relogio nominal. */
    int64_t smallest = s->ntp_us[0], largest = s->ntp_us[0];
    for (int i = 1; i < s->n; i++) { if (s->ntp_us[i] < smallest) smallest = s->ntp_us[i]; if (s->ntp_us[i] > largest) largest = s->ntp_us[i]; }
    if (largest - smallest < BASE_MIN_US) return;
    double mx = 0, my = 0;
    for (int i = 0; i < s->n; i++) { mx += (double)(s->rtp[i] - s->ref_rtp); my += (double)(s->ntp_us[i] - s->ref_ntp); }
    mx /= s->n;
    my /= s->n;
    double sxx = 0, sxy = 0;
    for (int i = 0; i < s->n; i++)
    {
        double x = (double)(s->rtp[i] - s->ref_rtp) - mx, y = (double)(s->ntp_us[i] - s->ref_ntp) - my;
        sxx += x * x;
        sxy += x * y;
    }
    if (sxx <= 0) return;
    double b = sxy / sxx, nominal = 1e6 / s->clock_rate;
    if (b < nominal * 0.99 || b > nominal * 1.01) return;   /* absurdo: fica no nominal */
    s->slope = b;
    /* a reta passa pelo centro; a referencia passa a ser o ponto da reta no SR mais recente */
    s->ref_ntp += (int64_t)(my - b * mx + (my - b * mx >= 0 ? 0.5 : -0.5));
}

int wrtc_sync_sr(WrtcSync* s, uint64_t ntp, uint32_t rtp_ts)
{
    int64_t t = wrtc_ntp_to_us(ntp);
    int accepted = 1;
    int64_t r;
    if (s->n == 0) r = (int64_t)rtp_ts + ((int64_t)1 << 32);
    else
    {
        r = s->last_rtp + (int32_t)(rtp_ts - s->last_ts);
        int u = (s->next + WRTC_SYNC_MAX - 1) % WRTC_SYNC_MAX;
        int64_t predicted = s->ref_ntp + (int64_t)(s->slope * (double)(r - s->ref_rtp));
        int64_t error = t - predicted;
        if (t <= s->ntp_us[u] || r < s->rtp[u] || error > OFF_LINE_US || error < -OFF_LINE_US)
        {
            /* a fonte reiniciou: recomeca do zero com este SR */
            accepted = 0;
            s->n = 0;
            s->next = 0;
            s->restarts++;
            r = (int64_t)rtp_ts + ((int64_t)1 << 32);
        }
    }
    s->ntp_us[s->next] = t;
    s->rtp[s->next] = r;
    s->next = (s->next + 1) % WRTC_SYNC_MAX;
    if (s->n < WRTC_SYNC_MAX) s->n++;
    s->last_ts = rtp_ts;
    s->last_rtp = r;
    adjust(s);
    return accepted;
}

int wrtc_sync_instant(const WrtcSync* s, uint32_t ts, int64_t* ntp_us)
{
    if (!s || !s->n) return 0;
    int64_t r = s->last_rtp + (int32_t)(ts - s->last_ts);
    double d = s->slope * (double)(r - s->ref_rtp);
    if (ntp_us) *ntp_us = s->ref_ntp + (int64_t)(d + (d >= 0 ? 0.5 : -0.5));
    return 1;
}
