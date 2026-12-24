//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (conexao): a conexao. Ver o .h.
//
//  Tudo o que muda o estado da conexao roda com a trava dela: as funcoes da API (na thread de
//  quem chama) e a volta da tarefa no pool (uma por vez). A volta:
//      eventos que a fila do motor recusou -> datagramas que chegaram (ICE; o que ele entrega como
//      dado vai pela separacao do RFC 7983 para o DTLS ou para o SRTP) -> ICE, DTLS, canal de
//      dados, quadros recebidos, feedback (NACK/PLI, TWCC), RTCP periodico, taxa -> saidas (ICE,
//      canal de dados pelo DTLS, DTLS, RTP pelo ritmo e pelo SRTP) -> proximo prazo para o motor.
//  As funcoes da API so mudam o estado e pedem uma volta (wrtc_engine_schedule); quem manda os
//  pacotes e sempre a volta.

#include "engine/wrtc_engine_peer.h"
#include "connection/wrtc_connection.h"
#include "connection/wrtc_connection_diag.h"
#include "ice/wrtc_ice.h"
#include "connection/wrtc_negotiation.h"
#include "connection/wrtc_mux.h"
#include "crypto/wrtc_crypto.h"
#include "dtls/wrtc_dtls.h"
#include "srtp/wrtc_srtp.h"
#include "rtp/wrtc_rtp.h"
#include "rtp/wrtc_rtcp.h"
#include "media/wrtc_sender.h"
#include "media/wrtc_receiver.h"
#include "media/wrtc_pacer.h"
#include "media/wrtc_stats.h"
#include "media/congestion/wrtc_rate_control.h"
#include "media/congestion/wrtc_twcc.h"
#include "datachannel/wrtc_datachannel.h"
#include "base/wrtc_time.h"
#include "base/wrtc_log.h"
#include <stdio.h>
#include <string.h>

/* uma base do ICE = um socket UDP no motor */
typedef char wrtc_bases_fit_engine[WRTC_ICE_MAX_BASES <= WRTC_ENGINE_MAX_UDP ? 1 : -1];

static WrtcCounter g_alive = WRTC_COUNTER("WrtcConnection");

#define BUF_PACKET     2048
#define BUF_APP        16384             /* registro DTLS de aplicacao (SCTP) */
#define MAX_PENDING  256
#define RTCP_US        1000000ull        /* relatorio SR/RR a cada segundo */
#define SDP_MAX        (256 * 1024)

typedef struct Track
{
    WrtcSender*    sender;
    WrtcReceiver* rec;
    uint32_t      ssrc_remote, ssrc_rtx_remote;   /* do SDP, ou aprendidos pelo mid */
    long long     frames_sent, frames_received, nacks_received, plis_received;
    long long     keys_requested;      /* pedidos de quadro-chave passados a aplicacao */
    uint64_t      last_key_us;
    int           announced;
} Track;

typedef struct Pending { WrtcConnectionEvent e; uint8_t* mem; } Pending;

struct WrtcConnection
{
    WrtcEnginePeer   peer;                /* primeiro: o motor so conhece isto */
    xmutex_t         lock;
    WrtcConnectionFn    callback;
    void*            user;
    xatomic_uint32   alive;                 /* acquire/release */
    int              closing, closed_by_peer, loopback;
    int              diag_wrap;     /* wrtc_connection_diag_near_wrap: contadores perto da volta */
    WrtcConnectionState state;
    uint32_t         rate_initial, rate_min, rate_max;
    uint32_t         sctp_rto_max_ms, sctp_max_retransmissions, ignore_blackout_ms;
    int              keyframe_on_request;     /* o pedido de chave e atendido: corta os reenvios */
    WrtcNegotiation   neg;
    int              ice_remote;           /* credenciais do outro lado ja no ICE */
    WrtcCertificate* cert;
    WrtcDtlsContext* ctx;
    WrtcIceAgent*   ice;
    WrtcDtls*        dtls;
    int              dtls_ok;
    WrtcSrtp*        srtp;
    WrtcDc*          dc;
    WrtcPacer*       pacer;
    WrtcControl*    control;
    WrtcTwccReceiver* twcc;
    uint8_t          ext_twcc, ext_mid;
    uint64_t         ntp_zero, next_rtcp;
    uint32_t         rate_announced;
    uint64_t         deadline_posted;
    Track           tr[WRTC_NEG_MAX_TRACKS];
    Pending         pend[MAX_PENDING];
    int              n_pend;
    long long        dg_env, dg_rec, bytes_env, bytes_rec, failures_srtp, dropped, events_lost;
    long long        byes_sent, byes_received;
    uint8_t          buf[BUF_PACKET], tmp[BUF_PACKET], app[BUF_APP];
};

static WrtcConnection* from_peer(WrtcEnginePeer* p) { return (WrtcConnection*)p; }

const char* wrtc_connection_state_text(WrtcConnectionState e)
{
    static const char* T[] = { "new", "connecting", "connected", "disconnected", "failed", "closed" };
    return (unsigned)e < 6 ? T[e] : "?";
}

/* ------------------------------------------------------------------ eventos */

static void lose_event(WrtcConnection* c)
{
    if (c->events_lost++ % 1000 == 0)
        wrtc_log(WRTC_LOG_WARNING, "connection", "%p: the application does not read events: %lld dropped", (void*)c, c->events_lost);
}

/* Copia o evento com os dados e o texto (os ponteiros de 'e' sao da volta, que acaba). */
static int copy_event(Pending* p, const WrtcConnectionEvent* e)
{
    size_t nt = e->text ? strlen(e->text) + 1 : 0;
    p->e = *e;
    p->mem = NULL;
    if (e->n || nt)
    {
        p->mem = (uint8_t*)wrtc_alloc(e->n + nt);
        if (!p->mem) return 0;
        if (e->n) { memcpy(p->mem, e->data, e->n); p->e.data = p->mem; }
        if (nt) { memcpy(p->mem + e->n, e->text, nt); p->e.text = (const char*)p->mem + e->n; }
    }
    return 1;
}

static void store_pending(WrtcConnection* c, const WrtcConnectionEvent* e)
{
    if (c->n_pend == MAX_PENDING || (e->type == WRTC_CONNECTION_EV_FRAME && c->n_pend > MAX_PENDING / 2)) { lose_event(c); return; }
    if (!copy_event(&c->pend[c->n_pend], e)) { lose_event(c); return; }
    c->n_pend++;
}

/* Poe na fila do motor um evento ja copiado (a memoria passa para a fila). 0 = fila cheia. */
static int post(WrtcConnection* c, const Pending* p)
{
    Pending* ev = (Pending*)wrtc_alloc(sizeof *ev);
    if (!ev) return 0;
    *ev = *p;
    if (wrtc_engine_event(&c->peer, ev)) return 1;
    wrtc_free(ev);
    return 0;
}

/* Na ordem: se ha pendente, o novo vai atras dele. */
static void event(WrtcConnection* c, WrtcConnectionEvent* e)
{
    Pending p;
    if (c->n_pend) { store_pending(c, e); return; }
    if (!copy_event(&p, e)) { lose_event(c); return; }
    if (post(c, &p)) return;
    if (p.mem) wrtc_free(p.mem);
    store_pending(c, e);
}

static void resend_pending(WrtcConnection* c)
{
    int k = 0;
    while (k < c->n_pend && post(c, &c->pend[k])) k++;       /* a memoria de cada um foi junto */
    if (!k) return;
    memmove(c->pend, c->pend + k, sizeof(Pending) * (size_t)(c->n_pend - k));
    c->n_pend -= k;
}

static void event_simple(WrtcConnection* c, WrtcConnectionEv type, int track, int channel)
{
    WrtcConnectionEvent e;
    memset(&e, 0, sizeof e);
    e.type = type;
    e.state = c->state;
    e.track = track;
    e.channel = channel;
    e.capture_ntp_us = -1;
    event(c, &e);
}

/* A conexao acabou do lado de la (close_notify sem ABORT antes, ou falhou): os canais de dados
 * fecham como no navegador -- cada canal aberto recebe CANAL_FECHADO. ABORT local do SCTP: nao
 * faz nada se a associacao ja tinha fechado (o ABORT do outro lado chegou antes). */
static void shutdown_channels(WrtcConnection* c, uint64_t now)
{
    if (c->dc && c->dtls_ok) wrtc_dc_shutdown(c->dc, 1, now);
}

static void update_state(WrtcConnection* c)
{
    WrtcIceState ie = c->ice ? wrtc_ice_state(c->ice) : WRTC_ICE_NEW;
    WrtcDtlsState de = c->dtls ? wrtc_dtls_state(c->dtls) : WRTC_DTLS_NEW;
    WrtcConnectionState e;
    if (c->closed_by_peer) e = WRTC_CONNECTION_CLOSED;
    else if (ie == WRTC_ICE_FAILED || de == WRTC_DTLS_FAILED) e = WRTC_CONNECTION_FAILED;
    else if (c->dtls_ok && ie == WRTC_ICE_CONNECTED) e = WRTC_CONNECTION_CONNECTED;
    else if (c->dtls_ok && ie == WRTC_ICE_DISCONNECTED) e = WRTC_CONNECTION_DISCONNECTED;
    else if (ie == WRTC_ICE_CHECKING || ie == WRTC_ICE_CONNECTED || ie == WRTC_ICE_DISCONNECTED || c->dtls) e = WRTC_CONNECTION_CONNECTING;
    else e = WRTC_CONNECTION_NEW;
    if (e == c->state) return;
    c->state = e;
    if (e == WRTC_CONNECTION_FAILED)
    {
        wrtc_log(WRTC_LOG_ERROR, "connection", "%p: failed (ICE %d%s%s)", (void*)c, (int)ie, de == WRTC_DTLS_FAILED ? ", DTLS: " : "",
                 de == WRTC_DTLS_FAILED ? wrtc_dtls_reason(c->dtls) : "");
        shutdown_channels(c, wrtc_now_us());
    }
    else if (e == WRTC_CONNECTION_CONNECTED && wrtc_log_active(WRTC_LOG_INFO))
    {
        WrtcIceParInfo par;
        char l[WRTC_ADDRESS_TEXT_MAX] = "?", r[WRTC_ADDRESS_TEXT_MAX] = "?";
        if (wrtc_ice_selected_pair(c->ice, &par) == WRTC_OK) { wrtc_address_text(&par.local, l, sizeof l); wrtc_address_text(&par.remote, r, sizeof r); }
        wrtc_log(WRTC_LOG_INFO, "connection", "%p: connected, %s -> %s (%s/%s), DTLS %s", (void*)c, l, r, wrtc_ice_type_text(par.local_type),
                 wrtc_ice_type_text(par.type_remote), c->neg.dtls_client ? "client" : "server");
    }
    else wrtc_log(WRTC_LOG_INFO, "connection", "%p: %s", (void*)c, wrtc_connection_state_text(e));
    event_simple(c, WRTC_CONNECTION_EV_STATE, -1, -1);
}

/* ------------------------------------------------------------------ envio */

static void send_base(WrtcConnection* c, int base, const uint8_t* d, size_t n, const WrtcAddress* destination)
{
    if (base < 0 || base >= c->peer.n_socks) return;
    if (wrtc_udp_send(c->peer.socks[base], d, n, destination) > 0) { c->dg_env++; c->bytes_env += (long long)n; }
}

/* Dado da aplicacao (DTLS, SRTP) pelo par escolhido do ICE (direto ou pelo relay). */
static void send_datum(WrtcConnection* c, const uint8_t* d, size_t n)
{
    WrtcIceRoute route;
    if (c->ice && wrtc_ice_send(c->ice, d, n, c->tmp, sizeof c->tmp, &route) == WRTC_OK) send_base(c, route.base, route.data, route.n, &route.destination);
}

static void send_rtcp(WrtcConnection* c, WrtcRtcpWriter* w)
{
    if (!c->srtp || w->error || !w->n) return;
    int m = wrtc_srtcp_protect(c->srtp, w->buf, w->n, w->cap);
    if (m > 0) send_datum(c, w->buf, (size_t)m);
}

static void outputs(WrtcConnection* c, uint64_t now)
{
    int n, base;
    WrtcAddress destination;
    if (c->ice) while ((n = wrtc_ice_next_send(c->ice, &base, &destination, c->buf, sizeof c->buf)) > 0) send_base(c, base, c->buf, (size_t)n, &destination);
    if (c->dc && c->dtls_ok)
        while ((n = wrtc_dc_next_send(c->dc, c->buf, sizeof c->buf, now)) > 0) wrtc_dtls_send(c->dtls, c->buf, (size_t)n, now);
    if (c->dtls) while ((n = wrtc_dtls_next_send(c->dtls, c->buf, sizeof c->buf)) > 0) send_datum(c, c->buf, (size_t)n);
    if (c->srtp && c->pacer)
    {
        int cls;
        while ((n = wrtc_pacer_next(c->pacer, now, c->buf, sizeof c->buf, &cls)) > 0)
        {
            wrtc_control_send(c->control, c->buf, (size_t)n, now);
            int m = wrtc_srtp_protect(c->srtp, c->buf, (size_t)n, sizeof c->buf);
            if (m > 0) send_datum(c, c->buf, (size_t)m);
        }
    }
}

/* ------------------------------------------------------------------ preparo (fim da negociacao) */

static void apply_ice_remote(WrtcConnection* c, uint64_t now)
{
    if (c->ice_remote) return;
    if (wrtc_ice_remote_credentials(c->ice, c->neg.ufrag_remote, c->neg.pwd_remote, now) != WRTC_OK) return;
    c->ice_remote = 1;
    for (int i = 0; i < c->neg.n_candidates_remotes; i++) wrtc_ice_add_remote(c->ice, &c->neg.candidates_remotes[i], now);
    wrtc_ice_count_ignored(c->ice, c->neg.candidates_remotes_ignored);
    if (c->neg.remote_end_of_candidates) wrtc_ice_end_of_remote_candidates(c->ice);
}

static void create_receiver(WrtcConnection* c, int i)
{
    const WrtcNegTrack* t = &c->neg.tracks[i];
    Track* x = &c->tr[i];
    if (x->rec || !x->ssrc_remote) return;
    WrtcReceiverConfig rc;
    memset(&rc, 0, sizeof rc);
    rc.format = t->codec.format;
    rc.ssrc = x->ssrc_remote;
    rc.clock_rate = t->codec.clock_rate;
    rc.pt = t->codec.pt;
    rc.ssrc_rtx = t->codec.pt_rtx ? x->ssrc_rtx_remote : 0;
    rc.pt_rtx = t->codec.pt_rtx;
    rc.local_ssrc = t->ssrc;
    rc.nack = t->codec.nack;
    rc.pli = t->codec.pli;
    rc.fir = t->codec.fir;
    x->rec = wrtc_receiver_create(&rc);
}

static void prepare_media(WrtcConnection* c, uint64_t now)
{
    WrtcNegotiation* n = &c->neg;
    c->ntp_zero = wrtc_ntp_now() - wrtc_us_to_ntp((int64_t)now);
    int do_send = 0, receive_twcc = 0;
    uint32_t local_ssrc = 0;
    for (int i = 0; i < n->n_tracks; i++)
    {
        const WrtcNegTrack* t = &n->tracks[i];
        if (t->refused || !t->mid[0]) continue;
        if (!local_ssrc) local_ssrc = t->ssrc;
        if (!c->ext_twcc && t->ext_twcc) c->ext_twcc = t->ext_twcc;
        if (!c->ext_mid && t->ext_mid) c->ext_mid = t->ext_mid;
        do_send |= t->do_send;
        receive_twcc |= t->receive && t->codec.twcc && t->ext_twcc;
    }
    if (local_ssrc)
    {
        WrtcControlConfig cc;
        memset(&cc, 0, sizeof cc);
        cc.ext_twcc = c->ext_twcc;
        cc.rate_initial = c->rate_initial;
        cc.rate_min = c->rate_min;
        cc.rate_max = c->rate_max;
        cc.ignore_blackout_ms = c->ignore_blackout_ms;
        c->control = wrtc_control_create(&cc);
        WrtcPacerConfig rcfg;
        memset(&rcfg, 0, sizeof rcfg);
        rcfg.rate_bps = c->control ? wrtc_control_rate(c->control) : 0;
        c->pacer = wrtc_pacer_create(&rcfg);
        if (receive_twcc)
        {
            WrtcTwccReceiverConfig tc;
            memset(&tc, 0, sizeof tc);
            tc.local_ssrc = local_ssrc;
            c->twcc = wrtc_twcc_receiver_create(&tc);
        }
    }
    for (int i = 0; i < n->n_tracks; i++)
    {
        const WrtcNegTrack* t = &n->tracks[i];
        Track* x = &c->tr[i];
        if (t->refused || !t->mid[0]) continue;
        x->ssrc_remote = t->ssrc_remote;
        x->ssrc_rtx_remote = t->ssrc_rtx_remote;
        if (t->do_send)
        {
            WrtcSenderConfig ec;
            memset(&ec, 0, sizeof ec);
            ec.format = t->codec.format;
            ec.ssrc = t->ssrc;
            ec.clock_rate = t->codec.clock_rate;
            ec.pt = t->codec.pt;
            ec.ssrc_rtx = t->codec.pt_rtx ? t->ssrc_rtx : 0;
            ec.pt_rtx = t->codec.pt_rtx;
            ec.ext_mid = t->ext_mid;
            ec.ext_twcc = t->ext_twcc;
            snprintf(ec.mid, sizeof ec.mid, "%s", t->mid);
            ec.ntp_zero = c->ntp_zero;
            if (c->diag_wrap)
            {
                ec.seq_ts_fixed = 1;
                ec.seq_initial = 65520;
                ec.ts_initial = UINT32_MAX - 5u * ec.clock_rate -
                    wrtc_us_to_ticks(now, ec.clock_rate);
            }
            snprintf(ec.cname, sizeof ec.cname, "%s", n->cname);
            if (t->type == WRTC_SDP_AUDIO) ec.history_packets = t->codec.nack ? 256 : 1;
            x->sender = wrtc_sender_create(&ec, now);
        }
        if (t->receive) create_receiver(c, i);
        if (t->is_new && !x->announced) { x->announced = 1; event_simple(c, WRTC_CONNECTION_EV_TRACK, i, -1); }
    }
    if (n->data)
    {
        WrtcDcConfig dcfg;
        memset(&dcfg, 0, sizeof dcfg);
        dcfg.dtls_client = n->dtls_client;
        dcfg.max_message_remote = n->max_message_remote ? n->max_message_remote : 65536;
        dcfg.sctp.local_port = 5000;
        dcfg.sctp.port_remote = n->sctp_port_remote ? n->sctp_port_remote : 5000;
        dcfg.sctp.max_message = 262144;
        if (c->diag_wrap) { dcfg.sctp.use_initial_tsn = 1; dcfg.sctp.tsn_initial = 0xffffffe0u; }
        dcfg.sctp.rto_max_ms = c->sctp_rto_max_ms;
        dcfg.sctp.max_retransmissions = c->sctp_max_retransmissions;
        c->dc = wrtc_dc_create(&dcfg, now);
    }
    c->next_rtcp = now + RTCP_US;
    (void)do_send;
}

static void create_dtls(WrtcConnection* c, uint64_t now)
{
    if (c->dtls || !c->neg.negotiated) return;
    WrtcDtlsConfig dcfg;
    memset(&dcfg, 0, sizeof dcfg);
    dcfg.client = c->neg.dtls_client;
    dcfg.alg_remote = c->neg.fp_alg_remote;
    dcfg.fingerprint_remote = c->neg.fp_remote;
    c->dtls = wrtc_dtls_create(c->ctx, &dcfg);
    if (c->dtls) wrtc_dtls_init(c->dtls, now);
}

static void check_dtls(WrtcConnection* c, uint64_t now)
{
    if (!c->dtls) return;
    WrtcDtlsState e = wrtc_dtls_state(c->dtls);
    if (!c->dtls_ok && e == WRTC_DTLS_CONNECTED)
    {
        c->dtls_ok = 1;
        int rtp = 0;
        for (int i = 0; i < c->neg.n_tracks; i++) rtp |= c->tr[i].sender != NULL || c->neg.tracks[i].receive;
        WrtcSrtpKeys k;
        if (rtp && wrtc_dtls_srtp_keys(c->dtls, &k) == WRTC_OK) c->srtp = wrtc_srtp_create(k.profile, k.local_key, k.local_salt, k.remote_key, k.remote_salt);
        if (c->dc) wrtc_dc_connect(c->dc, now);
    }
    if (c->dtls_ok && e == WRTC_DTLS_CLOSED && !c->closed_by_peer)
    {
        c->closed_by_peer = 1;
        shutdown_channels(c, now);
    }
}

/* ------------------------------------------------------------------ entrada */

static int track_by_local_ssrc(const WrtcConnection* c, uint32_t ssrc)
{
    for (int i = 0; i < c->neg.n_tracks; i++) if (c->tr[i].sender && c->neg.tracks[i].ssrc == ssrc) return i;
    return -1;
}

static int track_ssrc_remote(const WrtcConnection* c, uint32_t ssrc)
{
    for (int i = 0; i < c->neg.n_tracks; i++) if (c->neg.tracks[i].receive && ssrc && (c->tr[i].ssrc_remote == ssrc || c->tr[i].ssrc_rtx_remote == ssrc)) return i;
    return -1;
}

static void receive_rtp(WrtcConnection* c, const uint8_t* p, size_t n, uint64_t now)
{
    WrtcRtp r;
    if (wrtc_rtp_read(&r, p, n) != WRTC_OK) { c->dropped++; return; }
    int i = track_ssrc_remote(c, r.ssrc);
    if (i < 0 && c->ext_mid)
    {
        /* SSRC que o SDP nao anunciou: a trilha pelo mid (RFC 8843), e o SSRC fica aprendido */
        const WrtcRtpExt* x = wrtc_rtp_ext(&r, c->ext_mid);
        char mid[32];
        if (x && x->n < sizeof mid)
        {
            memcpy(mid, x->data, x->n);
            mid[x->n] = 0;
            int k = wrtc_neg_track_by_mid(&c->neg, mid);
            if (k >= 0 && c->neg.tracks[k].receive)
            {
                Track* t = &c->tr[k];
                if (c->neg.tracks[k].codec.pt_rtx && r.pt == c->neg.tracks[k].codec.pt_rtx) { if (!t->ssrc_rtx_remote) t->ssrc_rtx_remote = r.ssrc; }
                else if (!t->ssrc_remote) t->ssrc_remote = r.ssrc;
                create_receiver(c, k);
                i = track_ssrc_remote(c, r.ssrc);
            }
        }
    }
    if (i < 0 || !c->tr[i].rec) { c->dropped++; return; }
    if (c->twcc && c->ext_twcc) wrtc_twcc_receiver_packet(c->twcc, p, n, c->ext_twcc, now);
    wrtc_receiver_rtp(c->tr[i].rec, p, n, now);
}

static void blocks(WrtcConnection* c, const WrtcRtcpPacket* pk, uint64_t now)
{
    for (int b = 0; b < pk->n_blocks; b++)
    {
        int i = track_by_local_ssrc(c, pk->blocks[b].ssrc);
        if (i < 0) continue;
        wrtc_sender_rr(c->tr[i].sender, &pk->blocks[b], now);
        uint32_t rtt = wrtc_sender_rtt_us(c->tr[i].sender);
        if (c->control)
        {
            wrtc_control_rr(c->control, pk->blocks[b].fraction, now);
            if (rtt) wrtc_control_rtt(c->control, rtt);
        }
        if (rtt) for (int k = 0; k < c->neg.n_tracks; k++) if (c->tr[k].rec) wrtc_receiver_rtt(c->tr[k].rec, rtt);
    }
}

static void request_key(WrtcConnection* c, int i, uint64_t now)
{
    if (!wrtc_sender_request_keyframe(c->tr[i].sender)) return;
    /* como na sessao direta: no maximo um pedido a cada 300 ms ou 1,2 RTT (o libwebrtc usa 300 ms):
     * enquanto espera, o outro lado repete o PLI a cada 200 ms, e atender cada um faria um
     * quadro-chave atras do outro. Se o pedido e atendido (chave_sob_pedido), o outro lado vai
     * esperar o quadro-chave: reenviar o que veio antes so ocuparia a banda na frente dele (depois
     * de uma queda, centenas de reenvios). Se nao (arquivo), os reenvios seguem: cortar deixava o
     * proximo IDR do arquivo sem conserto e o Chrome repetia o PLI em cascata. */
    uint64_t rtt = wrtc_sender_rtt_us(c->tr[i].sender), interval = rtt * 6u / 5u > 300000u ? rtt * 6u / 5u : 300000u;
    if (c->tr[i].keys_requested && now - c->tr[i].last_key_us < interval) return;
    c->tr[i].keys_requested++;
    c->tr[i].last_key_us = now;
    if (c->keyframe_on_request)
    {
        wrtc_sender_cut_retransmission(c->tr[i].sender, now);
        wrtc_pacer_drop(c->pacer, WRTC_PACER_RETRANSMISSION);
    }
    event_simple(c, WRTC_CONNECTION_EV_REQUEST_KEYFRAME, i, -1);
}

static void receive_rtcp(WrtcConnection* c, const uint8_t* p, size_t n, uint64_t now)
{
    WrtcRtcpReader l;
    WrtcRtcpPacket pk;
    wrtc_rtcp_reader(&l, p, n);
    while (wrtc_rtcp_next(&l, &pk) == 1)
    {
        int i;
        switch (pk.type)
        {
            case 200:
                i = track_ssrc_remote(c, pk.ssrc);
                if (i >= 0 && c->tr[i].rec) wrtc_receiver_sr(c->tr[i].rec, pk.ntp, pk.rtp_ts, now);
                blocks(c, &pk, now);
                break;
            case 201: blocks(c, &pk, now); break;
            case 203:   /* BYE (ja autenticado): as trilhas que acabaram liberam a vaga no SRTP (4.2) */
                c->byes_received++;
                for (int k = 0; k < pk.n_bye; k++) if (c->srtp) wrtc_srtp_shutdown(c->srtp, pk.bye[k], 0);
                break;
            case 205:
                if (pk.fmt == 1 && (i = track_by_local_ssrc(c, pk.ssrc_media)) >= 0)
                {
                    /* em pedacos: depois de uma queda o Chrome pede centenas de SEQs num NACK so */
                    uint16_t seqs[256];
                    size_t pos = 0;
                    int k, any = 0;
                    while ((k = wrtc_rtcp_nack_from(&pk, &pos, seqs, 256)) > 0) { wrtc_sender_nack(c->tr[i].sender, c->pacer, seqs, k, now); any = 1; }
                    if (any) c->tr[i].nacks_received++;
                    request_key(c, i, now);                         /* NACK do que ja saiu do historico */
                }
                else if (pk.fmt == 15 && c->control) wrtc_control_twcc(c->control, &pk, now);
                break;
            case 206:
                if (pk.fmt == 1 && (i = track_by_local_ssrc(c, pk.ssrc_media)) >= 0) { wrtc_sender_pli(c->tr[i].sender); c->tr[i].plis_received++; request_key(c, i, now); }
                else if (pk.fmt == 4)
                {
                    WrtcRtcpFir v[8];
                    int k = wrtc_rtcp_fir(&pk, v, 8);
                    for (int j = 0; j < k; j++) if ((i = track_by_local_ssrc(c, v[j].ssrc)) >= 0) { wrtc_sender_fir(c->tr[i].sender, v[j].seq); request_key(c, i, now); }
                }
                else if (pk.fmt == 15 && c->control)
                {
                    uint64_t bps;
                    uint32_t ssrcs[8];
                    if (wrtc_rtcp_remb(&pk, &bps, ssrcs, 8) >= 0) wrtc_control_remb(c->control, bps, now);
                }
                break;
            default: break;
        }
    }
}

static void input(WrtcConnection* c, WrtcDatagrama* d, uint64_t now)
{
    WrtcIceEvent ev;
    c->dg_rec++;
    c->bytes_rec += d->n;
    if (wrtc_ice_receive(c->ice, d->base, &d->origin, d->d, d->n, now, &ev) != WRTC_OK || ev.type != WRTC_ICE_EV_DATA) return;
    uint8_t* p = (uint8_t*)ev.data;                          /* dentro do proprio buffer do datagrama */
    size_t n = ev.n;
    switch (wrtc_mux_class(p, n))
    {
        case WRTC_MUX_DTLS:
        {
            create_dtls(c, now);                              /* o outro lado pode comecar antes */
            if (!c->dtls) return;
            int k = wrtc_dtls_receive(c->dtls, p, n, now, c->app, sizeof c->app);
            while (k > 0)
            {
                if (c->dc) wrtc_dc_receive(c->dc, c->app, (size_t)k, now);
                k = wrtc_dtls_read(c->dtls, c->app, sizeof c->app, now);
            }
            check_dtls(c, now);
            break;
        }
        case WRTC_MUX_RTP:
        {
            if (!c->srtp) { c->dropped++; return; }       /* chegou antes do Finished do DTLS */
            int m = wrtc_srtp_unprotect(c->srtp, p, n);
            if (m < 0)
            {
                if (m == WRTC_ERROR_REPEATED) c->dropped++;
                else c->failures_srtp++;
                return;
            }
            receive_rtp(c, p, (size_t)m, now);
            break;
        }
        case WRTC_MUX_RTCP:
        {
            if (!c->srtp) { c->dropped++; return; }
            int m = wrtc_srtcp_unprotect(c->srtp, p, n);
            if (m < 0)
            {
                if (m == WRTC_ERROR_REPEATED) c->dropped++;
                else c->failures_srtp++;
                return;
            }
            receive_rtcp(c, p, (size_t)m, now);
            break;
        }
        default: c->dropped++; break;
    }
}

/* ------------------------------------------------------------------ a volta */

static void events_ice(WrtcConnection* c)
{
    WrtcIceEvent ev;
    while (wrtc_ice_next_event(c->ice, &ev))
    {
        if (ev.type == WRTC_ICE_EV_CANDIDATE)
        {
            WrtcSdpCandidate cd;
            char line[512];
            if (wrtc_ice_local_candidate(c->ice, ev.idx, &cd) != WRTC_OK || wrtc_sdp_candidate_write(&cd, line, sizeof line) < 0) continue;
            WrtcConnectionEvent e;
            memset(&e, 0, sizeof e);
            e.type = WRTC_CONNECTION_EV_CANDIDATE;
            e.state = c->state;
            e.track = e.channel = -1;
            e.capture_ntp_us = -1;
            e.text = line;
            event(c, &e);
        }
        else if (ev.type == WRTC_ICE_EV_END_OF_CANDIDATES) event_simple(c, WRTC_CONNECTION_EV_END_OF_CANDIDATES, -1, -1);
    }
}

static void events_dc(WrtcConnection* c)
{
    WrtcDcEvent d;
    while (wrtc_dc_next_event(c->dc, &d) == 1)
    {
        WrtcConnectionEvent e;
        memset(&e, 0, sizeof e);
        e.state = c->state;
        e.track = -1;
        e.channel = d.channel;
        e.capture_ntp_us = -1;
        switch (d.type)
        {
            case WRTC_DC_EV_OPEN:        e.type = WRTC_CONNECTION_EV_CHANNEL_OPEN; e.fresh = d.fresh; break;
            case WRTC_DC_EV_MESSAGE:      e.type = WRTC_CONNECTION_EV_CHANNEL_MESSAGE; e.binary = d.binary; e.data = d.data; e.n = d.n; break;
            case WRTC_DC_EV_QUEUE_LOW: e.type = WRTC_CONNECTION_EV_CHANNEL_QUEUE_LOW; break;
            case WRTC_DC_EV_CLOSED:       e.type = WRTC_CONNECTION_EV_CHANNEL_CLOSED; break;
            default: continue;
        }
        event(c, &e);
    }
}

static void media(WrtcConnection* c, uint64_t now)
{
    WrtcRtcpWriter w;
    for (int i = 0; i < c->neg.n_tracks; i++)
    {
        Track* t = &c->tr[i];
        if (!t->rec) continue;
        WrtcFrame q;
        while (wrtc_receiver_frame(t->rec, now, &q) == 1)
        {
            WrtcConnectionEvent e;
            memset(&e, 0, sizeof e);
            e.type = WRTC_CONNECTION_EV_FRAME;
            e.state = c->state;
            e.track = i;
            e.channel = -1;
            e.data = q.data;
            e.n = q.n;
            e.ts = q.ts;
            e.key = q.key;
            int64_t ntp;
            e.capture_ntp_us = wrtc_receiver_instant(t->rec, q.ts, &ntp) ? ntp : -1;
            t->frames_received++;
            event(c, &e);
        }
        if (c->srtp)
        {
            wrtc_rtcp_writer(&w, c->buf, sizeof c->buf - 64);
            if (wrtc_receiver_rtcp(t->rec, now, &w) > 0) send_rtcp(c, &w);   /* NACK e PLI devidos */
        }
    }
    if (!c->srtp) return;
    if (c->twcc && wrtc_twcc_receiver_deadline(c->twcc, now) <= now)
    {
        wrtc_rtcp_writer(&w, c->buf, sizeof c->buf - 64);
        if (wrtc_twcc_receiver_rtcp(c->twcc, now, &w, 0) > 0) send_rtcp(c, &w);
    }
    if (now >= c->next_rtcp)
    {
        /* SR de cada trilha que envia (o primeiro leva os blocos de recepcao), ou RR; e o CNAME */
        WrtcRtcpBlock b[16];
        int nb = 0;
        uint32_t remetente = 0;
        for (int i = 0; i < c->neg.n_tracks && nb < 16; i++) if (c->tr[i].rec) wrtc_receiver_block(c->tr[i].rec, now, &b[nb++]);
        wrtc_rtcp_writer(&w, c->buf, sizeof c->buf - 64);
        for (int i = 0; i < c->neg.n_tracks; i++)
        {
            if (!c->tr[i].sender) continue;
            wrtc_sender_sr(c->tr[i].sender, now, &w, remetente ? NULL : b, remetente ? 0 : nb);
            if (!remetente) remetente = c->neg.tracks[i].ssrc;
        }
        if (!remetente && nb)
            for (int i = 0; i < c->neg.n_tracks && !remetente; i++)
                if (c->tr[i].rec) { remetente = c->neg.tracks[i].ssrc; wrtc_rtcp_put_rr(&w, remetente, b, nb); }
        if (remetente) { wrtc_rtcp_put_cname(&w, remetente, c->neg.cname); send_rtcp(c, &w); }
        c->next_rtcp = now + RTCP_US;
    }
    if (c->control && c->pacer)
    {
        uint32_t rate = wrtc_control_rate(c->control);
        wrtc_pacer_rate(c->pacer, rate);
        uint32_t d = rate > c->rate_announced ? rate - c->rate_announced : c->rate_announced - rate;
        int do_send = 0;
        for (int i = 0; i < c->neg.n_tracks; i++) do_send |= c->tr[i].sender != NULL;
        if (do_send && (!c->rate_announced || d > c->rate_announced / 20))
        {
            c->rate_announced = rate;
            WrtcConnectionEvent e;
            memset(&e, 0, sizeof e);
            e.type = WRTC_CONNECTION_EV_RATE;
            e.state = c->state;
            e.track = e.channel = -1;
            e.capture_ntp_us = -1;
            e.rate_bps = rate;
            event(c, &e);
        }
    }
}

static uint64_t deadline(WrtcConnection* c, uint64_t now)
{
    uint64_t p = UINT64_MAX, x;
#define MIN_(v) do { x = (v); if (x < p) p = x; } while (0)
    if (c->ice) MIN_(wrtc_ice_deadline(c->ice));
    if (c->dtls) MIN_(wrtc_dtls_deadline(c->dtls));
    if (c->dc) MIN_(wrtc_dc_deadline(c->dc));
    if (c->srtp)
    {
        if (c->pacer) MIN_(wrtc_pacer_deadline(c->pacer, now));
        for (int i = 0; i < c->neg.n_tracks; i++) if (c->tr[i].rec) MIN_(wrtc_receiver_deadline(c->tr[i].rec, now));
        if (c->twcc) MIN_(wrtc_twcc_receiver_deadline(c->twcc, now));
        MIN_(c->next_rtcp);
    }
    if (c->n_pend) MIN_(now + 5000);                        /* a fila do motor estava cheia: tenta de novo */
#undef MIN_
    return p;
}

static void run_loop(WrtcConnection* c, uint64_t now)
{
    if (c->ice) { wrtc_ice_tick(c->ice, now); events_ice(c); }
    if (c->ice && c->neg.negotiated && !c->dtls && wrtc_ice_state(c->ice) == WRTC_ICE_CONNECTED) create_dtls(c, now);
    if (c->dtls) { wrtc_dtls_tick(c->dtls, now); check_dtls(c, now); }
    if (c->dc) { wrtc_dc_tick(c->dc, now); events_dc(c); }
    media(c, now);
    update_state(c);
    outputs(c, now);
    if (c->dc) events_dc(c);                                 /* o que o envio fez (pouco na fila) */
}

static void post_deadline(WrtcConnection* c, uint64_t now)
{
    uint64_t p = deadline(c, now);
    if (p == c->deadline_posted) return;
    c->deadline_posted = p;
    wrtc_engine_deadline(&c->peer, p);
}

static void op_task(WrtcEnginePeer* pt)
{
    WrtcConnection* c = from_peer(pt);
    WrtcDatagrama* d;
    thread_mutex_lock_inline(&c->lock);
    if (c->closing)
    {
        wrtc_engine_drain(&c->peer);
        thread_mutex_unlock_inline(&c->lock);
        return;
    }
    uint64_t now = wrtc_now_us();
    if (c->n_pend) resend_pending(c);
    while (ring_queue_pop_mc_(&c->peer.input, c->peer.input_buf, &d, (int)sizeof d))
    {
        if (d->type == WRTC_DG_UDP) input(c, d, now);   /* a conexao so registra sockets UDP */
        wrtc_engine_give_back(c->peer.m, d);
    }
    run_loop(c, now);
    post_deadline(c, now);
    thread_mutex_unlock_inline(&c->lock);
}

static void op_deliver(WrtcEnginePeer* p, void* ev)
{
    WrtcConnection* c = from_peer(p);
    if (c->callback) c->callback(c, &((Pending*)ev)->e, c->user);
}

static void op_drop(WrtcEnginePeer* p, void* ev)
{
    Pending* e = (Pending*)ev;
    (void)p;
    if (e->mem) wrtc_free(e->mem);
    wrtc_free(e);
}

static int op_alive(WrtcEnginePeer* p) { return (int)atomic_u32_get_inline(&from_peer(p)->alive); }

static void op_free(WrtcEnginePeer* p)
{
    WrtcConnection* c = from_peer(p);
    wrtc_engine_peer_finish(&c->peer);
    thread_mutex_destroy_inline(&c->lock);
    wrtc_free(c);
    wrtc_counter_remove(&g_alive);
}

static void op_close(WrtcEnginePeer* p) { wrtc_connection_close(from_peer(p)); }

static const WrtcEngineOps OPS = { op_task, op_deliver, op_drop, op_free, op_alive, op_close };

/* ------------------------------------------------------------------ criacao e fim */

void wrtc_connection_config_radio(WrtcConnectionConfig* c)
{
    if (!c) return;
    c->ice_consent_ms = 2000;
    c->ice_disconnected_ms = 3000;
    c->ice_failure_ms = 90000;
    c->sctp_rto_max_ms = 2000;
    c->sctp_max_retransmissions = 60;
    c->ignore_blackout_ms = 500;
}

WrtcConnection* wrtc_connection_create(WrtcEngine* m, const WrtcConnectionConfig* cfg)
{
    if (!m || !cfg) return NULL;
    WrtcConnection* c = (WrtcConnection*)wrtc_alloc_zero(sizeof *c);
    if (!c) return NULL;
    wrtc_counter_add(&g_alive);
    int peer_ok = wrtc_engine_peer_init(&c->peer, m, &OPS) == WRTC_OK;
    thread_mutex_init_inline(&c->lock);
    c->callback = cfg->callback;
    c->user = cfg->user;
    c->loopback = cfg->loopback;
    c->rate_initial = cfg->rate_initial;
    c->rate_min = cfg->rate_min;
    c->rate_max = cfg->rate_max;
    c->sctp_rto_max_ms = cfg->sctp_rto_max_ms;
    c->sctp_max_retransmissions = cfg->sctp_max_retransmissions;
    c->ignore_blackout_ms = cfg->ignore_blackout_ms;
    c->keyframe_on_request = cfg->keyframe_on_request;
    c->deadline_posted = UINT64_MAX;
    uint64_t now = wrtc_now_us();
    c->cert = wrtc_certificate_generate();
    c->ctx = c->cert ? wrtc_dtls_context_create(c->cert) : NULL;
    WrtcIceConfig ic;
    memset(&ic, 0, sizeof ic);
    ic.so_relay = cfg->so_relay;
    ic.consent_ms = cfg->ice_consent_ms;
    ic.disconnected_ms = cfg->ice_disconnected_ms;
    ic.failure_ms = cfg->ice_failure_ms;
    c->ice = wrtc_ice_create(&ic);
    if (!peer_ok || !c->ctx || !c->ice) goto failure;
    /* um socket por endereco local: cada um e uma base (candidato host) do ICE */
    WrtcAddress locais[WRTC_ICE_MAX_BASES];
    int n = cfg->n_locais;
    if (n > WRTC_ICE_MAX_BASES) n = WRTC_ICE_MAX_BASES;
    if (n > 0) memcpy(locais, cfg->locais, sizeof(WrtcAddress) * (size_t)n);
    else n = wrtc_network_addresses(locais, WRTC_ICE_MAX_BASES, cfg->loopback);
    for (int i = 0; i < n; i++)
    {
        WrtcAddress e = locais[i];
        e.port = 0;
        int error = 0;
        WrtcUdp* u = wrtc_udp_open(&e, &error);
        if (!u) continue;
        WrtcAddress real;
        if (wrtc_udp_local(u, &real) != WRTC_OK || wrtc_ice_add_base(c->ice, &real) != c->peer.n_socks) { wrtc_udp_close(u); continue; }
        c->peer.socks[c->peer.n_socks++] = u;
    }
    if (!c->peer.n_socks) goto failure;
    for (int i = 0; i < cfg->n_servers; i++)
    {
        const WrtcIceServer* s = &cfg->servers[i];
        if (s->user && s->password) wrtc_ice_server_turn(c->ice, &s->address, s->user, s->password);
        else wrtc_ice_server_stun(c->ice, &s->address);
    }
    wrtc_ice_gather(c->ice, now);
    char cname[17];
    uint8_t rnd[8];
    wrtc_random(rnd, sizeof rnd);
    for (int i = 0; i < 8; i++) snprintf(cname + 2 * i, 3, "%02x", rnd[i]);
    wrtc_neg_init(&c->neg, wrtc_ice_ufrag(c->ice), wrtc_ice_pwd(c->ice), wrtc_certificate_fingerprint(c->cert), cname);
    c->state = WRTC_CONNECTION_NEW;
    atomic_u32_set_inline(&c->alive, 1);
    wrtc_engine_register(m, &c->peer);
    wrtc_engine_schedule(&c->peer);                             /* candidatos da coleta viram eventos */
    return c;
failure:
    for (int i = 0; i < c->peer.n_socks; i++) wrtc_udp_close(c->peer.socks[i]);
    wrtc_ice_destroy(c->ice);
    wrtc_dtls_context_destroy(c->ctx);
    wrtc_certificate_destroy(c->cert);
    op_free(&c->peer);
    return NULL;
}

static void destroy_layers(WrtcConnection* c)
{
    for (int i = 0; i < WRTC_NEG_MAX_TRACKS; i++)
    {
        wrtc_sender_destroy(c->tr[i].sender);
        wrtc_receiver_destroy(c->tr[i].rec);
        c->tr[i].sender = NULL;
        c->tr[i].rec = NULL;
    }
    wrtc_dc_destroy(c->dc);
    wrtc_twcc_receiver_destroy(c->twcc);
    wrtc_control_destroy(c->control);
    wrtc_pacer_destroy(c->pacer);
    wrtc_srtp_destroy(c->srtp);
    wrtc_dtls_destroy(c->dtls);
    wrtc_dtls_context_destroy(c->ctx);
    wrtc_certificate_destroy(c->cert);
    wrtc_ice_destroy(c->ice);
    for (int i = 0; i < c->peer.n_socks; i++) wrtc_udp_close(c->peer.socks[i]);
    c->peer.n_socks = 0;
    c->dc = NULL; c->twcc = NULL; c->control = NULL; c->pacer = NULL; c->srtp = NULL; c->dtls = NULL; c->ctx = NULL; c->cert = NULL; c->ice = NULL;
    for (int i = 0; i < c->n_pend; i++) if (c->pend[i].mem) wrtc_free(c->pend[i].mem);
    c->n_pend = 0;
}

static void send_bye(WrtcConnection* c);   /* RTCP BYE no fechamento (4.5), mais abaixo */

void wrtc_connection_close(WrtcConnection* c)
{
    if (!c) return;
    thread_mutex_lock_inline(&c->lock);
    if (c->closing) { thread_mutex_unlock_inline(&c->lock); return; }
    /* o outro lado fica sabendo: ABORT do SCTP e close_notify do DTLS, ja. O ABORT sai antes:
     * depois do close_notify o DTLS nao cifra mais nada (e ele se perdia) */
    uint64_t now = wrtc_now_us();
    send_bye(c);
    if (c->dc && c->dtls_ok) wrtc_dc_shutdown(c->dc, 1, now);
    outputs(c, now);
    if (c->dtls && c->dtls_ok) wrtc_dtls_close(c->dtls, now);
    outputs(c, now);
    if (c->ice) { wrtc_ice_close(c->ice, now); outputs(c, now); }
    c->closing = 1;
    c->state = WRTC_CONNECTION_CLOSED;
    atomic_u32_set_inline(&c->alive, 0);
    thread_mutex_unlock_inline(&c->lock);
    /* a thread de rede solta os sockets e o temporizador; depois, a tarefa em andamento acaba */
    wrtc_engine_remove(c->peer.m, &c->peer);
    wrtc_engine_wait_task(&c->peer);
    thread_mutex_lock_inline(&c->lock);
    wrtc_engine_drain(&c->peer);
    destroy_layers(c);
    thread_mutex_unlock_inline(&c->lock);
    wrtc_engine_release(&c->peer);                              /* a referencia da aplicacao */
}

/* RTCP BYE (RFC 3550 6.6; A12, pendencia 4.5): no fechamento, um RR e o BYE de cada SSRC que
 * mandamos (midia e RTX), antes do close_notify -- depois dele nao ha mais chave para o SRTCP. O
 * navegador ja percebia pelo close_notify do DTLS; com o BYE, quem so recebe RTP (sem canal de
 * dados, ou com o DTLS perdido) tambem fica sabendo, e libera a vaga do SSRC (4.2). */
static void send_bye(WrtcConnection* c)
{
    if (!c->srtp || !c->neg.negotiated) return;
    uint32_t ssrcs[2 * 16];
    int n = 0;
    uint32_t remetente = 0;
    for (int i = 0; i < c->neg.n_tracks && n + 2 <= (int)(sizeof ssrcs / sizeof ssrcs[0]); i++)
    {
        if (!c->tr[i].sender) continue;
        ssrcs[n++] = c->neg.tracks[i].ssrc;
        if (c->neg.tracks[i].codec.pt_rtx && c->neg.tracks[i].ssrc_rtx) ssrcs[n++] = c->neg.tracks[i].ssrc_rtx;
    }
    if (n) remetente = ssrcs[0];
    else
        for (int i = 0; i < c->neg.n_tracks && !remetente; i++)
            if (c->tr[i].rec) { remetente = c->neg.tracks[i].ssrc; ssrcs[n++] = remetente; }   /* so recebe: o SSRC dos RR */
    if (!remetente) return;
    WrtcRtcpWriter w;
    static const char REASON[] = "fechando";
    wrtc_rtcp_writer(&w, c->buf, sizeof c->buf - 64);
    wrtc_rtcp_put_rr(&w, remetente, NULL, 0);                 /* composto: comeca em SR ou RR */
    wrtc_rtcp_put_bye(&w, ssrcs, n, REASON, sizeof REASON - 1);
    if (!w.error && w.n) { send_rtcp(c, &w); c->byes_sent++; }
}

/* ------------------------------------------------------------------ API */

#define ENTRA(c) do { if (!(c)) return WRTC_ERROR_ARGUMENT; thread_mutex_lock_inline(&(c)->lock); \
                      if ((c)->closing) { thread_mutex_unlock_inline(&(c)->lock); return WRTC_ERROR_STATE; } } while (0)
#define LEAVE(c, r) do { int r_ = (r); thread_mutex_unlock_inline(&(c)->lock); return r_; } while (0)

int wrtc_connection_track(WrtcConnection* c, const WrtcTrackConfig* t)
{
    if (!t) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    int k = wrtc_neg_track(&c->neg, t->type, t->direction, t->formats, t->n_formats, t->stream, t->id);
    if (k >= 0) wrtc_neg_track_variant(&c->neg, k, t->h264_profile, t->opus_stereo, t->g711_lei_a);
    LEAVE(c, k);
}

int wrtc_connection_data(WrtcConnection* c)
{
    ENTRA(c);
    LEAVE(c, wrtc_neg_data(&c->neg));
}

static int candidates_locais(WrtcConnection* c, WrtcSdpCandidate* v, int max, int* end)
{
    int n = wrtc_ice_n_locais(c->ice), k = 0;
    for (int i = 0; i < n && k < max; i++) if (wrtc_ice_local_candidate(c->ice, i, &v[k]) == WRTC_OK) k++;
    *end = wrtc_ice_gathering_done(c->ice);
    return k;
}

static int write_sdp(const WrtcSdp* s, char* buf, size_t cap)
{
    int n = wrtc_sdp_write(s, buf, cap);
    if (n < 0) return n;
    if ((size_t)n + 1 > cap) return WRTC_ERROR_SHORT;
    return n + 1;
}

int wrtc_connection_offer(WrtcConnection* c, char* buf, size_t cap)
{
    if (!buf) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    WrtcSdpCandidate cand[WRTC_SDP_MAX_CANDIDATES];
    int end = 0, nc = candidates_locais(c, cand, WRTC_SDP_MAX_CANDIDATES, &end);
    if (c->neg.state != WRTC_JSEP_STABLE || (c->neg.negotiated && !c->neg.restart_ice) ||
        c->closed_by_peer || c->state == WRTC_CONNECTION_FAILED) LEAVE(c, WRTC_ERROR_STATE);
    if (!c->neg.negotiated && wrtc_ice_role(c->ice, 1) != WRTC_OK) LEAVE(c, WRTC_ERROR_STATE);
    WrtcSdp* s = wrtc_sdp_create();
    if (!s) LEAVE(c, WRTC_ERROR_MEMORY);
    WrtcNegotiation copy = c->neg;
    int r = wrtc_neg_offer(&c->neg, cand, nc, end, s);
    if (r == WRTC_OK)
    {
        r = write_sdp(s, buf, cap);
        if (r < 0) c->neg = copy;                            /* nao saiu: como se nao tivesse oferecido */
    }
    wrtc_sdp_destroy(s);
    LEAVE(c, r);
}

static int le_sdp(const char* sdp, size_t n, WrtcSdp** s)
{
    *s = wrtc_sdp_create();
    if (!*s) return WRTC_ERROR_MEMORY;
    int r = wrtc_sdp_read(*s, sdp, n);
    if (r != WRTC_OK) { wrtc_sdp_destroy(*s); *s = NULL; }
    return r;
}

int wrtc_connection_remote_offer(WrtcConnection* c, const char* sdp, size_t n)
{
    if (!sdp) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    if (c->neg.state != WRTC_JSEP_STABLE || c->closed_by_peer || c->state == WRTC_CONNECTION_FAILED) LEAVE(c, WRTC_ERROR_STATE);
    WrtcSdp* s;
    int r = le_sdp(sdp, n, &s);
    if (r != WRTC_OK) LEAVE(c, r);
    int ja = c->neg.negotiated, had_restart = c->neg.restart_ice;
    WrtcNegotiation copy = c->neg;
    r = wrtc_neg_remote_offer(&c->neg, s);
    wrtc_sdp_destroy(s);
    if (r == WRTC_OK)
    {
        uint64_t now = wrtc_now_us();
        if (ja && !had_restart)
        {
            if (wrtc_ice_restart(c->ice, now) != WRTC_OK ||
                wrtc_neg_restart_ice(&c->neg, wrtc_ice_ufrag(c->ice), wrtc_ice_pwd(c->ice)) != WRTC_OK)
            {
                c->neg = copy;
                r = WRTC_ERROR_STATE;
            }
            else { c->ice_remote = 0; c->deadline_posted = UINT64_MAX; }
        }
        if (r == WRTC_OK && !ja && wrtc_ice_role(c->ice, 0) != WRTC_OK) { c->neg = copy; r = WRTC_ERROR_STATE; }
        if (r == WRTC_OK) apply_ice_remote(c, now);
    }
    thread_mutex_unlock_inline(&c->lock);
    if (r == WRTC_OK) wrtc_engine_schedule(&c->peer);
    return r;
}

int wrtc_connection_answer(WrtcConnection* c, char* buf, size_t cap)
{
    if (!buf) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    if (c->neg.state != WRTC_JSEP_REMOTE_OFFER) LEAVE(c, WRTC_ERROR_STATE);
    WrtcSdpCandidate cand[WRTC_SDP_MAX_CANDIDATES];
    int end = 0, nc = candidates_locais(c, cand, WRTC_SDP_MAX_CANDIDATES, &end);
    WrtcSdp* s = wrtc_sdp_create();
    if (!s) LEAVE(c, WRTC_ERROR_MEMORY);
    int ja = c->neg.negotiated;
    WrtcNegotiation copy = c->neg;
    int r = wrtc_neg_answer(&c->neg, cand, nc, end, s);
    if (r == WRTC_OK) r = write_sdp(s, buf, cap);
    wrtc_sdp_destroy(s);
    if (r < 0) c->neg = copy;                                /* nao saiu: a oferta continua esperando */
    else if (!ja) prepare_media(c, wrtc_now_us());
    thread_mutex_unlock_inline(&c->lock);
    if (r >= 0) wrtc_engine_schedule(&c->peer);
    return r;
}

int wrtc_connection_remote_answer(WrtcConnection* c, const char* sdp, size_t n)
{
    if (!sdp) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    if (c->neg.state != WRTC_JSEP_LOCAL_OFFER) LEAVE(c, WRTC_ERROR_STATE);
    WrtcSdp* s;
    int r = le_sdp(sdp, n, &s);
    if (r != WRTC_OK) LEAVE(c, r);
    int ja = c->neg.negotiated;
    WrtcNegotiation copy = c->neg;
    r = wrtc_neg_remote_answer(&c->neg, s);
    wrtc_sdp_destroy(s);
    if (r == WRTC_OK)
    {
        uint64_t now = wrtc_now_us();
        apply_ice_remote(c, now);
        if (!ja) prepare_media(c, now);
    }
    else c->neg = copy;
    thread_mutex_unlock_inline(&c->lock);
    if (r == WRTC_OK) wrtc_engine_schedule(&c->peer);
    return r;
}

int wrtc_connection_remote_candidate(WrtcConnection* c, const char* line)
{
    ENTRA(c);
    if (!c->ice_remote) LEAVE(c, WRTC_ERROR_STATE);             /* antes da descricao do outro lado */
    int r = WRTC_OK;
    if (!line || !*line) wrtc_ice_end_of_remote_candidates(c->ice);
    else
    {
        WrtcSdpCandidate cd;
        r = wrtc_sdp_candidate_read(line, &cd);
        if (r == WRTC_OK) r = wrtc_ice_add_remote(c->ice, &cd, wrtc_now_us());
    }
    thread_mutex_unlock_inline(&c->lock);
    wrtc_engine_schedule(&c->peer);
    return r;
}

int wrtc_connection_restart_ice(WrtcConnection* c)
{
    ENTRA(c);
    if (!c->neg.negotiated || c->neg.state != WRTC_JSEP_STABLE || c->closed_by_peer || c->state == WRTC_CONNECTION_FAILED)
        LEAVE(c, WRTC_ERROR_STATE);
    uint64_t now = wrtc_now_us();
    int r = wrtc_ice_restart(c->ice, now);
    if (r == WRTC_OK) r = wrtc_neg_restart_ice(&c->neg, wrtc_ice_ufrag(c->ice), wrtc_ice_pwd(c->ice));
    if (r == WRTC_OK) { c->ice_remote = 0; c->deadline_posted = UINT64_MAX; }
    thread_mutex_unlock_inline(&c->lock);
    if (r == WRTC_OK) wrtc_engine_schedule(&c->peer);
    return r;
}

int wrtc_connection_change_network(WrtcConnection* c, const WrtcAddress* locais, int n_locais)
{
    if (n_locais < 0 || (n_locais > 0 && !locais)) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    if (!c->neg.negotiated || c->neg.state != WRTC_JSEP_STABLE || c->closed_by_peer || c->state == WRTC_CONNECTION_FAILED)
        LEAVE(c, WRTC_ERROR_STATE);
    WrtcAddress ends[WRTC_ICE_MAX_BASES];
    int n = n_locais;
    if (n > WRTC_ICE_MAX_BASES) n = WRTC_ICE_MAX_BASES;
    if (n > 0) memcpy(ends, locais, sizeof(WrtcAddress) * (size_t)n);
    else n = wrtc_network_addresses(ends, WRTC_ICE_MAX_BASES, c->loopback);
    WrtcUdp* fresh_list[WRTC_ICE_MAX_BASES];
    WrtcAddress real_addrs[WRTC_ICE_MAX_BASES];
    int n_new = 0;
    for (int i = 0; i < n; i++)
    {
        WrtcAddress e = ends[i];
        e.port = 0;
        int error = 0;
        WrtcUdp* u = wrtc_udp_open(&e, &error);
        if (!u) continue;
        if (wrtc_udp_local(u, &real_addrs[n_new]) != WRTC_OK) { wrtc_udp_close(u); continue; }
        fresh_list[n_new++] = u;
    }
    if (!n_new) LEAVE(c, WRTC_ERROR);
    uint64_t now = wrtc_now_us();
    wrtc_ice_release_relays(c->ice, now);
    outputs(c, now);
    wrtc_engine_change_sockets(c->peer.m, &c->peer, fresh_list, n_new, NULL, NULL, 0);
    wrtc_engine_drain(&c->peer);
    for (int i = 0; i < c->peer.n_socks; i++) wrtc_udp_close(c->peer.socks[i]);
    for (int i = 0; i < n_new; i++) c->peer.socks[i] = fresh_list[i];
    c->peer.n_socks = n_new;
    int r = wrtc_ice_change_bases(c->ice, real_addrs, n_new, now);
    if (r == WRTC_OK) r = wrtc_neg_restart_ice(&c->neg, wrtc_ice_ufrag(c->ice), wrtc_ice_pwd(c->ice));
    c->ice_remote = 0;
    c->deadline_posted = UINT64_MAX;
    update_state(c);
    thread_mutex_unlock_inline(&c->lock);
    wrtc_engine_schedule(&c->peer);
    return r;
}

int wrtc_connection_send_frame(WrtcConnection* c, int track, const uint8_t* q, size_t n, int input_avcc, uint64_t capture_us)
{
    if (!q || !n || track < 0 || track >= WRTC_NEG_MAX_TRACKS) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    /* Depois de conectar, o quadro e aceito tambem durante um reinicio do ICE ou uma troca de rede
     * (CONECTANDO/DESCONECTADA com o DTLS pronto): sai quando houver rota, e o que se perder no
     * intervalo o NACK recupera. Recusado so antes de conectar e com a conexao fechada ou falha. */
    if (track >= c->neg.n_tracks || !c->tr[track].sender || !c->srtp || !c->dtls_ok
        || c->state == WRTC_CONNECTION_CLOSED || c->state == WRTC_CONNECTION_FAILED) LEAVE(c, WRTC_ERROR_STATE);
    int r = wrtc_sender_frame(c->tr[track].sender, c->pacer, q, n, input_avcc, capture_us, wrtc_now_us());
    if (r >= 0) c->tr[track].frames_sent++;
    thread_mutex_unlock_inline(&c->lock);
    wrtc_engine_schedule(&c->peer);
    return r < 0 ? r : WRTC_OK;
}

int wrtc_connection_request_keyframe(WrtcConnection* c, int track)
{
    if (track < 0 || track >= WRTC_NEG_MAX_TRACKS) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    if (track >= c->neg.n_tracks || !c->tr[track].rec) LEAVE(c, WRTC_ERROR_STATE);
    int r = wrtc_receiver_request_keyframe(c->tr[track].rec);
    thread_mutex_unlock_inline(&c->lock);
    if (!r) return WRTC_ERROR_SUPPORT;
    wrtc_engine_schedule(&c->peer);
    return WRTC_OK;
}

int wrtc_connection_rtp_ts(WrtcConnection* c, int track, uint64_t capture_us, uint32_t* ts)
{
    if (!ts || track < 0 || track >= WRTC_NEG_MAX_TRACKS) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    if (track >= c->neg.n_tracks || !c->tr[track].sender) LEAVE(c, WRTC_ERROR_STATE);
    *ts = wrtc_sender_ts(c->tr[track].sender, capture_us);
    LEAVE(c, WRTC_OK);
}

int wrtc_connection_channel(WrtcConnection* c, const WrtcDcChannelConfig* cc)
{
    if (!cc) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    if (!c->dc) LEAVE(c, WRTC_ERROR_STATE);
    int r = wrtc_dc_open(c->dc, cc, wrtc_now_us());
    thread_mutex_unlock_inline(&c->lock);
    wrtc_engine_schedule(&c->peer);
    return r;
}

int wrtc_connection_channel_send(WrtcConnection* c, uint16_t channel, int binary, const void* data, size_t n)
{
    ENTRA(c);
    if (!c->dc) LEAVE(c, WRTC_ERROR_STATE);
    int r = wrtc_dc_send(c->dc, channel, binary, data, n, wrtc_now_us());
    thread_mutex_unlock_inline(&c->lock);
    if (r == WRTC_OK) wrtc_engine_schedule(&c->peer);
    return r;
}

int wrtc_connection_channel_close(WrtcConnection* c, uint16_t channel)
{
    ENTRA(c);
    if (!c->dc) LEAVE(c, WRTC_ERROR_STATE);
    int r = wrtc_dc_close(c->dc, channel, wrtc_now_us());
    thread_mutex_unlock_inline(&c->lock);
    wrtc_engine_schedule(&c->peer);
    return r;
}

WrtcConnectionState wrtc_connection_state(WrtcConnection* c)
{
    if (!c) return WRTC_CONNECTION_CLOSED;
    thread_mutex_lock_inline(&c->lock);
    WrtcConnectionState e = c->state;
    thread_mutex_unlock_inline(&c->lock);
    return e;
}

int wrtc_connection_stats(WrtcConnection* c, WrtcConnectionStats* s)
{
    if (!s) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    memset(s, 0, sizeof *s);
    s->state = c->state;
    s->ice_state = c->ice ? (int)wrtc_ice_state(c->ice) : 0;
    s->dtls_state = c->dtls ? (int)wrtc_dtls_state(c->dtls) : 0;
    s->dtls_client = c->neg.dtls_client;
    s->controlando = c->ice ? wrtc_ice_controlando(c->ice) : 0;
    s->restarts_ice = c->ice ? (int)wrtc_ice_counters(c->ice)->restarts : 0;
    if (c->ice) s->ice = *wrtc_ice_counters(c->ice);
    WrtcIceParInfo par;
    if (c->ice && wrtc_ice_selected_pair(c->ice, &par) == WRTC_OK) { s->local = par.local; s->remote = par.remote; s->via_relay = par.via_relay; }
    s->datagrams_sent = c->dg_env;
    s->datagrams_received = c->dg_rec;
    s->bytes_sent = c->bytes_env;
    s->bytes_received = c->bytes_rec;
    s->failures_srtp = c->failures_srtp;
    s->byes_sent = c->byes_sent;
    s->byes_received = c->byes_received;
    s->dropped = c->dropped;
    if (c->control) { s->rate_bps = wrtc_control_rate(c->control); s->received_bps = wrtc_control_received(c->control); }
    for (int i = 0; i < c->neg.n_tracks && i < 8; i++)
    {
        const WrtcNegTrack* t = &c->neg.tracks[i];
        const Track* x = &c->tr[i];
        WrtcTrackStats* e = &s->tracks[i];
        e->type = t->type;
        snprintf(e->mid, sizeof e->mid, "%s", t->mid);
        snprintf(e->codec, sizeof e->codec, "%s", t->codec.name);
        e->do_send = t->do_send;
        e->receive = t->receive;
        e->frames_sent = x->frames_sent;
        e->nacks_received = x->nacks_received;
        e->plis_received = x->plis_received;
        e->frames_received = x->frames_received;
        if (x->sender)
        {
            const WrtcSenderCounters* k = wrtc_sender_counters(x->sender);
            e->packets_sent = k->packets;
            e->bytes_sent = k->octets;
            e->resends = k->resends;
            uint32_t rtt = wrtc_sender_rtt_us(x->sender);
            if (rtt) s->rtt_us = rtt;
        }
        if (x->rec)
        {
            const WrtcReceiverCounters* k = wrtc_receiver_counters(x->rec);
            e->packets_received = k->packets;
            e->lost_count = k->given_up;
            e->nacks_sent = k->nacks;
            e->plis_sent = k->plis + k->firs;
            e->jitter = wrtc_receiver_statistic(x->rec)->jitter16 >> 4;
        }
        s->n_tracks = i + 1;
    }
    if (c->dc)
    {
        const WrtcDcCounters* k = wrtc_dc_counters(c->dc);
        s->channel_messages_sent = k->messages_sent;
        s->channel_messages_received = k->messages_received;
    }
    LEAVE(c, WRTC_OK);
}

int wrtc_connection_diag_near_wrap(WrtcConnection* c)
{
    ENTRA(c);
    if (c->neg.negotiated || c->dtls || c->dc || c->tr[0].sender)
        LEAVE(c, WRTC_ERROR_STATE);
    c->diag_wrap = 1;
    LEAVE(c, WRTC_OK);
}

int wrtc_connection_diag_wraps(WrtcConnection* c, WrtcConnectionWraps* f)
{
    if (!c || !f) return WRTC_ERROR_ARGUMENT;
    ENTRA(c);
    memset(f, 0, sizeof *f);
    for (int i = 0; i < 2; i++)
    {
        if (!c->tr[i].sender) continue;
        f->next_seq[i] = wrtc_sender_seq(c->tr[i].sender);
        f->next_ts[i] = wrtc_sender_ts(c->tr[i].sender, wrtc_now_us());
        f->roc[i] = c->srtp ? wrtc_srtp_roc(c->srtp, c->neg.tracks[i].ssrc, 1) : -1;
    }
    if (c->dc)
    {
        f->next_tsn = wrtc_sctp_next_tsn(wrtc_dc_sctp(c->dc));
    }
    if (c->ice)
    {
        const WrtcIceCounters* k = wrtc_ice_counters(c->ice);
        f->consents_sent = k->consents_sent;
        f->consents_ok = k->consents_ok;
    }
    LEAVE(c, WRTC_OK);
}
