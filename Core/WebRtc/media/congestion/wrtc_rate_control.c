//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): controle de congestionamento do que nos enviamos. Ver o .h.
//
//  Os nomes dos passos seguem o libwebrtc (InterArrival, TrendlineEstimator, OveruseDetector,
//  AimdRateControl, SendSideBandwidthEstimation), com as mesmas constantes.

#include "media/congestion/wrtc_rate_control.h"
#include "rtp/wrtc_rtp.h"
#include <math.h>
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcControl");

#define HIST            8192u
#define EMPTY           UINT64_MAX
#define MAX_STATES     4096
#define WINDOW          20            /* grupos na reta */
#define GROUP_US        5000          /* envio dentro de 5 ms = mesmo grupo */
#define BURST_US       5000
#define BURST_MAX_US   100000
#define SMOOTH         0.9
#define GAIN           4.0
#define THRESHOLD_INITIAL  12.5
#define K_SOBE          0.0087
#define K_GO_DOWN         0.039
#define MAX_ADAPT_MS   15.0
#define OVERUSE_MS        10.0
#define BETA            0.85
#define REC_MAX         2048
#define REC_WINDOW_US   500000

enum { HOLD = 0, GROW = 1, DECREASE = 2 };

typedef struct Sent { uint64_t seq, send_us; uint32_t tam, seq_lost, probe; uint8_t reported, received, lost; } Sent;
typedef struct Group { int has; int64_t first_send, send_time, first_arrival, arrival; } Group;
typedef struct Info { int64_t send_time, arrival; uint32_t tam; } Info;

struct WrtcControl
{
    WrtcControlConfig c;
    Sent*           h;
    WrtcTwccPacket*    v;
    Info*              info;
    uint64_t           next;
    int                has_ref;
    uint32_t           ref24;
    int64_t            ref_ext;
    /* grupos de rajada */
    Group              current, previous;
    /* reta da variacao de atraso */
    int                n_deltas, has_first, n_h, i_h;
    double             accumulated, smoothed, trend, hx[WINDOW], hy[WINDOW];
    int64_t            first_ms;
    /* detector */
    double             threshold, overuse_time, tend_ant;
    int                overuse_count, has_threshold;
    int64_t            last_threshold_ms;
    WrtcSignal          sig;
    /* taxa pelo atraso */
    int                state, has_crash, has_cap;
    double             rate_delay, cap_mean, cap_var;
    uint64_t           last_update_us, last_crash_us;
    /* recebida pelo outro lado */
    int64_t            rc_t[REC_MAX];
    uint32_t           rc_tam[REC_MAX];
    int                rc_ini, rc_n;
    double             received_rate;
    /* perda */
    long               expected_count, lost_count;
    long               consecutive;                  /* apagao: perdidos seguidos ainda fora da janela */
    uint32_t           id_consecutive;
    uint64_t           consecutive_ini_us, consecutive_end_us;
    int                has_last_loss, has_crash_loss;
    double             rate_loss;
    uint64_t           last_loss_us, last_crash_loss_us;
    /* sondagem depois de uma queda grande */
    double             peak, target_probe;
    uint64_t           peak_us, probe_since_us, next_probe_us, wait_probe_us, probe_open_us, rose_us, blocking_us;
    int                has_peak, probing, has_rose, failures_rise;
    uint32_t           id_probe, probe_open;            /* a aberta: 0 = nenhuma */
    int                probe_n, probe_reported, probe_received;
    int64_t            probe_first, probe_last;      /* chegadas, no relogio do outro lado */
    double             probe_bytes, probe_tam_first;
    /* REMB, RTT, taxa final */
    int                has_remb, has_twcc;
    double             remb, rate;
    uint32_t           rtt_us;
    WrtcControlCounters ct;
};

static double limita(const WrtcControl* c, double t)
{
    if (t < c->c.rate_min) t = c->c.rate_min;
    if (t > c->c.rate_max) t = c->c.rate_max;
    return t;
}

static void compute_rate(WrtcControl* c)
{
    double t = c->has_twcc || !c->has_remb ? c->rate_delay : c->remb;
    if (c->rate_loss < t) t = c->rate_loss;
    if (c->has_remb && c->remb < t) t = c->remb;
    c->rate = limita(c, t);
}

WrtcControl* wrtc_control_create(const WrtcControlConfig* cfg)
{
    WrtcControl* c = (WrtcControl*)wrtc_alloc_zero(sizeof *c);
    if (!c) return NULL;
    wrtc_counter_add(&g_alive);
    if (cfg) c->c = *cfg;
    if (!c->c.rate_initial) c->c.rate_initial = 1000000;
    if (!c->c.rate_min) c->c.rate_min = 50000;
    if (!c->c.rate_max) c->c.rate_max = 10000000;
    c->h = (Sent*)wrtc_alloc(sizeof(Sent) * HIST);
    c->v = (WrtcTwccPacket*)wrtc_alloc(sizeof(WrtcTwccPacket) * MAX_STATES);
    c->info = (Info*)wrtc_alloc(sizeof(Info) * MAX_STATES);
    if (!c->h || !c->v || !c->info) { wrtc_control_destroy(c); return NULL; }
    for (unsigned i = 0; i < HIST; i++) { c->h[i].seq = EMPTY; c->h[i].reported = c->h[i].received = 0; }
    c->threshold = THRESHOLD_INITIAL;
    c->overuse_time = -1;
    c->rate_delay = limita(c, c->c.rate_initial);
    c->rate_loss = c->c.rate_max;
    c->rtt_us = 100000;
    compute_rate(c);
    return c;
}

void wrtc_control_destroy(WrtcControl* c)
{
    if (!c) return;
    if (c->h) wrtc_free(c->h);
    if (c->v) wrtc_free(c->v);
    if (c->info) wrtc_free(c->info);
    wrtc_free(c);
    wrtc_counter_remove(&g_alive);
}

uint32_t  wrtc_control_rate(const WrtcControl* c) { return c ? (uint32_t)c->rate : 0; }
uint32_t  wrtc_control_received(const WrtcControl* c) { return c ? (uint32_t)c->received_rate : 0; }
WrtcSignal wrtc_control_signal(const WrtcControl* c) { return c ? c->sig : WRTC_SIGNAL_NORMAL; }
double    wrtc_control_threshold(const WrtcControl* c) { return c ? c->threshold : 0; }
const WrtcControlCounters* wrtc_control_counters(const WrtcControl* c) { return c ? &c->ct : NULL; }
void      wrtc_control_rtt(WrtcControl* c, uint32_t rtt_us) { if (c && rtt_us) c->rtt_us = rtt_us; }

static int mark(WrtcControl* c, uint8_t* p, size_t n, uint64_t now_us, uint32_t probe)
{
    WrtcRtp x;
    if (!c || !p) return WRTC_ERROR_ARGUMENT;
    if (wrtc_rtp_read(&x, p, n) != WRTC_OK) return WRTC_ERROR_FORMAT;
    const WrtcRtpExt* e = c->c.ext_twcc ? wrtc_rtp_ext(&x, c->c.ext_twcc) : NULL;
    if (!e || e->n != 2) { c->ct.no_extension++; return WRTC_ERROR_SUPPORT; }
    uint8_t* d = p + (e->data - p);                          /* a extensao fica dentro do proprio pacote */
    uint16_t s = (uint16_t)c->next;
    d[0] = (uint8_t)(s >> 8);
    d[1] = (uint8_t)s;
    Sent* h = &c->h[c->next & (HIST - 1)];
    h->seq = c->next;
    h->send_us = now_us;
    h->tam = (uint32_t)n;
    h->probe = probe;
    h->reported = h->received = h->lost = 0;
    c->next++;
    c->ct.sent++;
    return s;
}

int wrtc_control_send(WrtcControl* c, uint8_t* p, size_t n, uint64_t now_us) { return c ? mark(c, p, n, now_us, 0) : WRTC_ERROR_ARGUMENT; }

int wrtc_control_send_probe(WrtcControl* c, uint8_t* p, size_t n, uint64_t now_us)
{
    if (!c || !c->probe_open) return WRTC_ERROR_STATE;
    int s = mark(c, p, n, now_us, c->probe_open);
    if (s >= 0) c->probe_n++;
    return s;
}

/* ------------------------------------------------------------------ atraso */

static double slope(const WrtcControl* c, int* ok)
{
    double mx = 0, my = 0, sxx = 0, sxy = 0;
    for (int i = 0; i < c->n_h; i++) { mx += c->hx[i]; my += c->hy[i]; }
    mx /= c->n_h;
    my /= c->n_h;
    for (int i = 0; i < c->n_h; i++) { sxx += (c->hx[i] - mx) * (c->hx[i] - mx); sxy += (c->hx[i] - mx) * (c->hy[i] - my); }
    *ok = sxx > 0;
    return *ok ? sxy / sxx : 0;
}

/* OveruseDetector: tendencia ampliada contra o limiar adaptativo */
static void detect(WrtcControl* c, double ds_ms, int64_t now_ms)
{
    if (c->n_deltas < 2) { c->sig = WRTC_SIGNAL_NORMAL; return; }
    double t = (c->n_deltas < 60 ? c->n_deltas : 60) * c->trend * GAIN;
    if (t > c->threshold)
    {
        if (c->overuse_time < 0) c->overuse_time = ds_ms / 2;
        else c->overuse_time += ds_ms;
        c->overuse_count++;
        if (c->overuse_time > OVERUSE_MS && c->overuse_count > 1 && c->trend >= c->tend_ant)
        {
            c->overuse_time = 0;
            c->overuse_count = 0;
            c->sig = WRTC_SIGNAL_OVERLOAD;
            c->ct.overloads++;
        }
    }
    else if (t < -c->threshold) { c->overuse_time = -1; c->overuse_count = 0; c->sig = WRTC_SIGNAL_DRAINING; }
    else { c->overuse_time = -1; c->overuse_count = 0; c->sig = WRTC_SIGNAL_NORMAL; }
    c->tend_ant = c->trend;
    /* limiar: sobe devagar quando a tendencia passa dele, desce mais rapido quando fica abaixo;
     * pico muito acima nao ensina nada (rajada isolada) */
    if (!c->has_threshold) { c->has_threshold = 1; c->last_threshold_ms = now_ms; }
    if (fabs(t) <= c->threshold + MAX_ADAPT_MS)
    {
        double k = fabs(t) < c->threshold ? K_GO_DOWN : K_SOBE;
        double dt = (double)(now_ms - c->last_threshold_ms);
        if (dt > 100) dt = 100;
        if (dt < 0) dt = 0;
        c->threshold += k * (fabs(t) - c->threshold) * dt;
        if (c->threshold < 6) c->threshold = 6;
        if (c->threshold > 600) c->threshold = 600;
    }
    c->last_threshold_ms = now_ms;
}

/* TrendlineEstimator */
static void trend(WrtcControl* c, double dc_ms, double ds_ms, int64_t arrival_ms)
{
    if (c->n_deltas < 1000) c->n_deltas++;
    if (!c->has_first) { c->has_first = 1; c->first_ms = arrival_ms; }
    c->accumulated += dc_ms - ds_ms;
    c->smoothed = SMOOTH * c->smoothed + (1 - SMOOTH) * c->accumulated;
    int i = c->n_h < WINDOW ? c->n_h++ : c->i_h;
    if (c->n_h == WINDOW && i == c->i_h) c->i_h = (c->i_h + 1) % WINDOW;
    c->hx[i] = (double)(arrival_ms - c->first_ms);
    c->hy[i] = c->smoothed;
    if (c->n_h == WINDOW)
    {
        int ok;
        double s = slope(c, &ok);
        if (ok) c->trend = s;
    }
    detect(c, ds_ms, arrival_ms);
}

/* InterArrival: pacotes enviados dentro de 5 ms (ou chegando em rajada) formam um grupo */
static void group(WrtcControl* c, int64_t send_time, int64_t arrival)
{
    Group* g = &c->current;
    if (!g->has) { g->has = 1; g->first_send = g->send_time = send_time; g->first_arrival = g->arrival = arrival; return; }
    if (send_time < g->first_send) return;                    /* fora de ordem */
    int64_t dc = arrival - g->arrival, ds = send_time - g->send_time;
    int burst = ds == 0 || (dc - ds < 0 && dc <= BURST_US && arrival - g->first_arrival < BURST_MAX_US);
    if (!burst && send_time - g->first_send > GROUP_US)
    {
        if (c->previous.has)
        {
            int64_t s = g->send_time - c->previous.send_time, a = g->arrival - c->previous.arrival;
            if (a >= 0) trend(c, (double)a / 1000.0, (double)s / 1000.0, arrival / 1000);
        }
        c->previous = *g;
        g->first_send = g->send_time = send_time;
        g->first_arrival = g->arrival = arrival;
        return;
    }
    if (send_time > g->send_time) g->send_time = send_time;
    g->arrival = arrival;
}

/* ------------------------------------------------------------------ recebida */

static void received_put(WrtcControl* c, int64_t arrival, uint32_t tam)
{
    int i = (c->rc_ini + c->rc_n) % REC_MAX;
    if (c->rc_n == REC_MAX) c->rc_ini = (c->rc_ini + 1) % REC_MAX;
    else c->rc_n++;
    c->rc_t[i] = arrival;
    c->rc_tam[i] = tam;
}

static void received_compute(WrtcControl* c)
{
    if (c->rc_n < 2) return;
    /* bytes dos ultimos 500 ms de chegada; o mais antigo marca o comeco e nao conta */
    int64_t end = c->rc_t[(c->rc_ini + c->rc_n - 1) % REC_MAX], ini = end;
    double bytes = 0, first = 0;
    for (int k = 0; k < c->rc_n; k++)
    {
        int i = (c->rc_ini + c->rc_n - 1 - k) % REC_MAX;
        if (end - c->rc_t[i] > REC_WINDOW_US) break;
        bytes += c->rc_tam[i];
        first = c->rc_tam[i];
        ini = c->rc_t[i];
    }
    if (end - ini >= 50000) c->received_rate = (bytes - first) * 8e6 / (double)(end - ini);
}

/* ------------------------------------------------------------------ AIMD */

static void aimd(WrtcControl* c, uint64_t now)
{
    double rec = c->received_rate;
    switch (c->sig)
    {
        case WRTC_SIGNAL_NORMAL:     if (c->state == HOLD) { c->state = GROW; c->last_update_us = now; } break;
        case WRTC_SIGNAL_OVERLOAD: c->state = DECREASE; break;
        case WRTC_SIGNAL_DRAINING: c->state = HOLD; break;
    }
    if (c->state == GROW)
    {
        double deviation = sqrt(c->cap_var);
        if (deviation < 0.1 * c->cap_mean) deviation = 0.1 * c->cap_mean;
        if (c->has_cap && c->rate_delay > c->cap_mean + 3 * deviation) c->has_cap = 0;   /* a capacidade cresceu */
        double dt = (double)(now - c->last_update_us) / 1e6;
        if (dt > 1) dt = 1;
        if (dt < 0) dt = 0;
        double inc;
        if (c->has_cap)
        {
            /* perto da capacidade ja vista: um pacote a cada (RTT + 100 ms) */
            double response = 0.1 + c->rtt_us / 1e6, bits_frame = c->rate_delay / 30.0;
            double packets = ceil(bits_frame / (1200.0 * 8.0));
            if (packets < 1) packets = 1;
            inc = bits_frame / packets / response;
            if (inc < 4000) inc = 4000;
            inc *= dt;
        }
        else inc = c->rate_delay * (pow(1.08, dt) - 1.0);
        if (inc < 1000 * dt) inc = 1000 * dt;
        double is_new = c->rate_delay + inc;
        if (rec > 0)
        {
            double lim = 1.5 * rec + 10000;                   /* nao sobe o que o trafego nao confirma */
            if (is_new > lim) is_new = lim > c->rate_delay ? lim : c->rate_delay;
        }
        c->rate_delay = is_new;
        c->last_update_us = now;
    }
    else if (c->state == DECREASE)
    {
        uint64_t interval = c->rtt_us < 10000 ? 10000 : c->rtt_us > 200000 ? 200000 : c->rtt_us;
        if (!c->has_crash || now - c->last_crash_us >= interval || (rec > 0 && c->rate_delay > 2 * rec))
        {
            double is_new = BETA * (rec > 0 ? rec : c->rate_delay);
            if (is_new > c->rate_delay) is_new = c->rate_delay;
            if (rec > 0)
            {
                double deviation = sqrt(c->cap_var);
                if (deviation < 0.1 * c->cap_mean) deviation = 0.1 * c->cap_mean;
                if (!c->has_cap || rec < c->cap_mean - 3 * deviation) { c->cap_mean = rec; c->cap_var = 0; c->has_cap = 1; }
                else
                {
                    c->cap_var = 0.95 * c->cap_var + 0.05 * (rec - c->cap_mean) * (rec - c->cap_mean);
                    c->cap_mean = 0.95 * c->cap_mean + 0.05 * rec;
                }
            }
            c->rate_delay = is_new;
            c->last_crash_us = now;
            c->has_crash = 1;
            c->ct.drops_delay++;
        }
        c->state = HOLD;
        c->last_update_us = now;
    }
    c->rate_delay = limita(c, c->rate_delay);
}

/* ------------------------------------------------------------------ perda */

static void loss_sample(WrtcControl* c, double fr, uint64_t now)
{
    double dt = c->has_last_loss ? (double)(now - c->last_loss_us) / 1e6 : 0;
    if (dt > 1) dt = 1;
    c->has_last_loss = 1;
    c->last_loss_us = now;
    if (fr <= 0.02)
    {
        c->rate_loss = c->rate_loss * pow(1.08, dt) + 1000;
        if (c->rate_loss > c->c.rate_max) c->rate_loss = c->c.rate_max;
    }
    else if (fr > 0.10)
    {
        uint64_t interval = 300000u + c->rtt_us;
        if (!c->has_crash_loss || now - c->last_crash_loss_us >= interval)
        {
            c->rate_loss = c->rate * (1 - 0.5 * fr);
            c->last_crash_loss_us = now;
            c->has_crash_loss = 1;
            c->ct.drops_loss++;
        }
    }
}

/* ------------------------------------------------------------------ sondagem */

/* Queda grande: a taxa abaixo de 2/3 da maior dos ultimos 5 s. */
static void follow_crash(WrtcControl* c, uint64_t now)
{
    if (!c->has_peak || c->rate >= c->peak || now - c->peak_us > 5000000u) { c->peak = c->rate; c->peak_us = now; c->has_peak = 1; }
    if (c->probing || c->rate >= c->peak * 2.0 / 3.0) return;
    c->ct.drops_large++;
    /* caiu ate 10 s depois de uma sonda que subiu: ela pode ter visto mais do que havia (caminho
     * dividido), ou a queda veio de outra coisa (perda do radio); espera 5 s, e o dobro a cada vez
     * seguida, ate 60 s. Uma subida que dura 10 s zera a conta */
    if (c->has_rose && now - c->rose_us < 10000000u)
    {
        uint64_t b = 5000000u << (c->failures_rise < 4 ? c->failures_rise : 4);
        c->blocking_us = now + (b > 60000000u ? 60000000u : b);
        c->failures_rise++;
    }
    else if (c->has_rose) c->failures_rise = 0;
    c->has_rose = 0;
    if (now < c->blocking_us) return;
    c->probing = 1;
    c->target_probe = c->peak * 0.85;
    c->probe_since_us = now;
    c->wait_probe_us = 1000000u;
    c->next_probe_us = now + c->wait_probe_us;
}

/* A sonda aberta acabou (todos informados, ou 1 s): a capacidade pelo espaco entre as chegadas. */
static void close_probe(WrtcControl* c, uint64_t now)
{
    c->probe_open = 0;
    if (c->probe_received < 3) { c->ct.probes_without_result++; return; }
    int64_t dt = c->probe_last - c->probe_first;
    if (dt < 250) dt = 250;                                   /* todas no mesmo tique de 250 us do TWCC */
    double bps = (c->probe_bytes - c->probe_tam_first) * 8e6 / (double)dt;
    c->ct.last_probe_bps = bps > 4e9 ? 4000000000u : (uint32_t)bps;
    double is_new = 0.9 * bps;
    if (is_new > c->target_probe) is_new = c->target_probe;
    /* a sonda so diz se o caminho voltou: a capacidade parcial (ainda o gargalo da queda) nao sobe
     * a taxa; subir ate ela poria a fonte em cima do gargalo, com a fila cheia (no perfil banda da
     * 6.8, o video entregue caiu de 96% para 80%) */
    if (is_new < 0.5 * c->target_probe || is_new <= 1.2 * c->rate) return;
    if (is_new > c->rate_delay) c->rate_delay = is_new;
    if (is_new > c->rate_loss) c->rate_loss = is_new;
    c->rate_delay = limita(c, c->rate_delay);
    c->has_cap = 0;                                           /* a capacidade ja vista nao vale mais */
    c->last_update_us = now;
    compute_rate(c);
    c->ct.probes_rose++;
    c->has_rose = 1;
    c->rose_us = now;
    c->peak = c->rate;
    c->peak_us = now;
    if (c->rate >= 0.9 * c->target_probe) c->probing = 0;
}

uint32_t wrtc_control_probe(WrtcControl* c, uint64_t now_us)
{
    if (!c) return 0;
    if (c->probe_open && now_us - c->probe_open_us > 1000000u) close_probe(c, now_us);
    follow_crash(c, now_us);
    if (!c->probing || c->probe_open) return 0;
    if (c->rate >= 0.9 * c->target_probe || now_us - c->probe_since_us > 60000000u) { c->probing = 0; return 0; }
    if (now_us < c->next_probe_us) return 0;
    c->probe_open = ++c->id_probe ? c->id_probe : ++c->id_probe;
    c->probe_open_us = now_us;
    c->probe_n = c->probe_reported = c->probe_received = 0;
    c->probe_bytes = c->probe_tam_first = 0;
    c->wait_probe_us = c->wait_probe_us * 2 > 4000000u ? 4000000u : c->wait_probe_us * 2;
    c->next_probe_us = now_us + c->wait_probe_us;
    c->ct.probes++;
    return (uint32_t)c->target_probe;
}

/* Pacote da sonda no feedback: so as chegadas contam. */
static void probe_arrived(WrtcControl* c, Sent* h, int received, int64_t t)
{
    if (h->probe != c->probe_open) return;
    if (!h->reported) { h->reported = 1; c->probe_reported++; }
    if (!received || h->received) return;
    h->received = 1;
    if (!c->probe_received || t < c->probe_first) { c->probe_first = t; c->probe_tam_first = h->tam; }
    if (!c->probe_received || t > c->probe_last) c->probe_last = t;
    c->probe_bytes += h->tam;
    c->probe_received++;
}

/* ------------------------------------------------------------------ feedback */

/* Apagao: a sequencia de perdidos seguidos terminou (chegou um recebido). */
static void close_consecutive(WrtcControl* c)
{
    if (!c->consecutive) return;
    if (c->consecutive >= 10 && c->consecutive_end_us - c->consecutive_ini_us >= (uint64_t)c->c.ignore_blackout_ms * 1000u)
    {
        c->ct.blackouts++;
        c->ct.lost_blackout += c->consecutive;
    }
    else
    {
        c->expected_count += c->consecutive;
        c->lost_count += c->consecutive;
    }
    c->consecutive = 0;
    c->id_consecutive++;
}

int wrtc_control_twcc(WrtcControl* c, const WrtcRtcpPacket* p, uint64_t now_us)
{
    WrtcTwcc cab;
    if (!c || !p) return WRTC_ERROR_ARGUMENT;
    int n = wrtc_rtcp_twcc(p, &cab, c->v, MAX_STATES);
    if (n < 0) { c->ct.mal_formed++; return n; }
    c->ct.feedbacks++;
    c->has_twcc = 1;
    uint32_t r24 = (uint32_t)cab.ref_time & 0xFFFFFF;
    if (!c->has_ref) { c->has_ref = 1; c->ref_ext = r24; }
    else c->ref_ext += (int32_t)((r24 - c->ref24) << 8) >> 8;
    c->ref24 = r24;
    int64_t t = c->ref_ext * 64000;
    uint64_t last = c->next ? c->next - 1 : 0;
    uint64_t base = (uint64_t)((int64_t)last + (int16_t)(uint16_t)(cab.base_seq - (uint16_t)last));
    int k = 0;
    for (int i = 0; i < n; i++)
    {
        uint64_t s = base + (uint64_t)i;
        if (c->v[i].symbol) t += (int64_t)c->v[i].delta * 250;
        Sent* h = &c->h[s & (HIST - 1)];
        if (h->seq != s || s >= c->next) { c->ct.unknown++; continue; }
        if (h->probe) { if (c->probe_open) probe_arrived(c, h, c->v[i].symbol != 0, t); continue; }
        if (!h->reported)
        {
            h->reported = 1;
            c->ct.reported_count++;
            if (!c->v[i].symbol)
            {
                h->lost = 1;
                c->ct.lost_count++;
                if (c->c.ignore_blackout_ms)
                {
                    /* fica de fora ate a sequencia terminar */
                    if (!c->consecutive) c->consecutive_ini_us = h->send_us;
                    c->consecutive_end_us = h->send_us;
                    c->consecutive++;
                    h->seq_lost = c->id_consecutive;
                }
                else { c->expected_count++; c->lost_count++; }
            }
            else
            {
                close_consecutive(c);
                c->expected_count++;
            }
        }
        if (c->v[i].symbol && !h->received)
        {
            /* informado perdido e depois recebido: so estava atrasado (reordenado) */
            if (h->lost)
            {
                h->lost = 0;
                if (c->consecutive && h->seq_lost == c->id_consecutive) { c->consecutive--; c->expected_count++; }
                else if (c->lost_count) c->lost_count--;
                c->ct.lost_count--;
                c->ct.late_count++;
            }
            h->received = 1;
            c->info[k].send_time = (int64_t)h->send_us;
            c->info[k].arrival = t;
            c->info[k].tam = h->tam;
            k++;
        }
    }
    /* em ordem de chegada (insercao: o feedback ja vem quase em ordem) */
    for (int i = 1; i < k; i++)
    {
        Info x = c->info[i];
        int j = i - 1;
        while (j >= 0 && c->info[j].arrival > x.arrival) { c->info[j + 1] = c->info[j]; j--; }
        c->info[j + 1] = x;
    }
    for (int i = 0; i < k; i++)
    {
        received_put(c, c->info[i].arrival, c->info[i].tam);
        group(c, c->info[i].send_time, c->info[i].arrival);
    }
    received_compute(c);
    aimd(c, now_us);
    /* perda medida em janelas de pelo menos 1 s e 20 pacotes (como o libwebrtc): uma amostra curta
     * oscila demais, e o atrasado ainda pode chegar */
    if (c->expected_count >= 20 && (!c->has_last_loss || now_us - c->last_loss_us >= 1000000u))
    {
        loss_sample(c, (double)c->lost_count / (double)c->expected_count, now_us);
        c->expected_count = c->lost_count = 0;
    }
    compute_rate(c);
    if (c->probe_open && c->probe_n && c->probe_reported >= c->probe_n) close_probe(c, now_us);
    follow_crash(c, now_us);
    return k;
}

void wrtc_control_remb(WrtcControl* c, uint64_t bps, uint64_t now_us)
{
    (void)now_us;
    if (!c) return;
    c->has_remb = 1;
    c->remb = (double)bps;
    compute_rate(c);
}

void wrtc_control_rr(WrtcControl* c, uint8_t fraction, uint64_t now_us)
{
    if (!c || c->has_twcc) return;                            /* com TWCC, a perda vem dele */
    loss_sample(c, fraction / 256.0, now_us);
    compute_rate(c);
}
