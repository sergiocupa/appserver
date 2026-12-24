//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (direto): sessao RTP direta servidor <-> app. Ver o .h e a especificacao no
//  plano (6.1).
//
//  Servidor: a escuta TCP e uma ponta do motor; cada conexao aceita vira uma sessao provisoria (a
//  aplicacao nao a ve) que faz o TLS e espera a primeira mensagem: OLA -> sessao nova (evento
//  SESSAO_NOVA); RETOMA -> o canal passa para a sessao viva com aquele id e segredo, e a
//  provisoria some. A provisoria que acaba se fecha pela fila de eventos (na thread da
//  aplicacao), porque uma tarefa nao pode esperar a si mesma.
//
//  Canal: cada MENSAGEM fica guardada ate o outro lado confirmar (CONFIRMA, juntando 50 ms); depois
//  de um RETOMA cada lado manda de novo as que o outro nao recebeu. CONFIRMA a cada 5 s e o
//  batimento: o cliente religa se o canal ficar mudo 15 s; o servidor solta o canal mudo por 20 s
//  e espera o RETOMA.
//
//  Midia: um ritmo, um controle de banda (TWCC) e um receptor de TWCC por sessao; por fluxo, envio
//  ou recepcao, e o FEC (video e objeto). O reparo do FEC volta para o ritmo (mesma classe do
//  fluxo) e sai sem transport-cc. O pacote recuperado pelo FEC entra na recepcao como RTX (SEQ
//  original na frente da carga): nao conta como recebido no RR, entao a perda que o outro lado ve
//  e a de antes do FEC e a politica nao oscila. No modo verificado o FEC cobre o pacote ja com o
//  CRC (o elemento fica no pacote recebido), o reparo leva o CRC dele, e o recuperado so entra se
//  o CRC dele conferir.

#include "engine/wrtc_engine_peer.h"
#include "direct/wrtc_direct.h"
#include "direct/wrtc_direct_msg.h"
#include "direct/wrtc_direct_diag.h"
#include "crypto/wrtc_crypto.h"
#include "crypto/wrtc_tls.h"
#include "srtp/wrtc_protection.h"
#include "rtp/wrtc_rtp.h"
#include "rtp/wrtc_rtcp.h"
#include "rtp/wrtc_rtp_crc.h"
#include "media/wrtc_format.h"
#include "media/wrtc_sender.h"
#include "media/wrtc_receiver.h"
#include "media/wrtc_pacer.h"
#include "media/wrtc_stats.h"
#include "media/wrtc_sync.h"
#include "media/fec/wrtc_fec.h"
#include "media/congestion/wrtc_rate_control.h"
#include "media/congestion/wrtc_twcc.h"
#include "base/wrtc_bytes.h"
#include "base/wrtc_time.h"
#include "base/wrtc_log.h"
#include <stdio.h>
#include <string.h>

static WrtcCounter g_sessions = WRTC_COUNTER("WrtcDirect");
static WrtcCounter g_servers = WRTC_COUNTER("WrtcDirectServer");

#define BUF_PACKET        2048
#define MSG_MAX           (WRTC_DIRECT_HEADER + WRTC_DIRECT_BODY_MAX)
#define ENT_CAP           (2 * MSG_MAX)       /* texto do canal esperando a mensagem completar */
#define LEAVE_MAX           (8u << 20)          /* bytes que o TCP nao aceitou ainda: acima, o canal caiu */
#define RET_MAX           (4u << 20)          /* MENSAGEM guardadas esperando confirmacao */
#define MAX_PENDING     256
#define RTCP_US           1000000ull
#define EXT_TWCC          1
#define EXT_CRC           2
#define PT_FIRST       96
#define PT_FEC            63                  /* fora de 64-95: RTCP na mesma porta (RFC 5761) */
#define CONNECT_US        3000000ull          /* TCP do cliente */
#define EXCHANGE_US          5000000ull          /* TLS e troca de mensagens depois do TCP */
#define PROVISIONAL_US     10000000ull         /* servidor: conexao aceita sem mensagem */
#define HEARTBEAT_US      5000000ull
#define MUTED_CLIENT_US   15000000ull
#define MUTED_SERVER_US  20000000ull
#define CONFIRM_US       50000ull
#define RESUME_MIN_MS     500u
#define RESUME_MAX_MS     8000u
#define FEC_L             10
#define FEC_D             5
#define BYE_REASON        "wrtc-fim"

enum { CHANNEL_NOTHING = 0, CHANNEL_CONNECTING, CHANNEL_TLS, CHANNEL_EXCHANGE, CHANNEL_OK };
enum { INTERNAL_NONE = 0, INTERNAL_DROP };

typedef struct Flow
{
    WrtcSender*       sender;
    WrtcReceiver*    rec;
    WrtcFecGenerator*  fec_g;
    WrtcFecReceiver* fec_r;
    int              level_fec;           /* gerador: 0, 1 (linhas), 2 (linhas e colunas) */
    double           loss, last_value;       /* fracao perdida do RR: media (5 s) e a ultima */
    long long        rrs_seen;
    long long        frames_env, frames_rec, nacks_rx, plis_rx, recovered_fec, fec_bad, malformed;
    long long        keys_requested;      /* pedidos de quadro-chave passados a aplicacao */
    uint64_t         last_key_us;
} Flow;

typedef struct Pending { WrtcDirectEvent e; uint8_t* mem; int internal; } Pending;

struct WrtcDirectServer
{
    WrtcEnginePeer    peer;              /* primeiro: o motor so conhece isto */
    xmutex_t          lock;              /* lista, fechado, proximo_id */
    xatomic_uint32    alive;
    int               closed;
    WrtcDirectConfig  cfg;                /* copia: cfg.envia aponta para 'envia' */
    WrtcDirectRequest  do_send[WRTC_DIRECT_MAX_FLOWS];
    int               tls;
    WrtcCertificate*  cert;
    WrtcTcp*          listener;
    WrtcAddress      local;
    WrtcDirect*       sessions;
};

struct WrtcDirect
{
    WrtcEnginePeer    peer;              /* primeiro */
    xmutex_t          lock;
    WrtcDirectFn      callback;
    void*             user;
    xatomic_uint32    alive;
    int               closing, client, provisional, discarded, discard_posted;
    WrtcDirectServer* srv;              /* servidor: quem aceitou (segura uma referencia dele) */
    WrtcDirect*       next_srv;           /* lista do servidor (trava do servidor) */
    WrtcDirectState  state;
    int               reason;
    /* configuracao */
    int               modes, fec_accepted, fec_fixed, n_send, use_tls;
    WrtcDirectRequest  do_send[WRTC_DIRECT_MAX_FLOWS];
    uint32_t          receive, rate_initial, rate_min, rate_max;
    uint64_t          no_traffic_us, resume_us;          /* UINT64_MAX = espera sempre */
    size_t            object_max;
    char              fingerprint[128];
    WrtcAddress      server_end;
    /* sessao */
    uint32_t          id;
    uint8_t           secret[16];
    int               has_table, mode, fec_max, n_flows, next_pt;
    WrtcDirectFlow   flows[WRTC_DIRECT_MAX_FLOWS];
    Flow             fx[WRTC_DIRECT_MAX_FLOWS];
    int               my[WRTC_DIRECT_MAX_FLOWS];
    char              cname[32];         /* 16 hex: cabe no do envio */
    uint32_t          ssrc_rtcp;
    WrtcProtection*     prot;
    WrtcPacer*        pacer;
    WrtcControl*     control;
    WrtcTwccReceiver* twcc;
    uint64_t          ntp_zero, next_rtcp, last_rx;
    uint32_t          rate_announced, rate_previous;
    uint64_t          overload_us;      /* ultima vez que o controle viu sobrecarga ou cortou a taxa */
    WrtcAddress      destination, destination_fixed, udp_other;   /* udp_outro: o UDP do outro lado pela troca (OLA ou SESSAO) */
    int               has_destination, has_fixed;
    WrtcUdp*          udp;
    /* canal de controle */
    int               channel, resumptions, channel_ger;
    int               tcp_read;           /* o TCP do canal esta no conjunto que a thread de rede espera */
    WrtcTcp*          tcp;
    WrtcTls*          tls;
    uint64_t          channel_since, channel_rx, channel_tx, no_channel_since, next_attempt;
    uint32_t          wait_ms;
    uint8_t*          ent;
    size_t            n_ent;
    uint8_t*          leave;
    size_t            n_leave, cap_leave;
    uint8_t*          ret;                /* MENSAGEM inteiras (com cabecalho), uma atras da outra */
    size_t            n_ret, cap_ret, env_ret;               /* env_ret: bytes de 'ret' ja escritos no canal atual */
    uint32_t          ret_base, ret_qtd;  /* numero da primeira guardada; quantas */
    uint32_t          received, confirmed;
    uint64_t          confirm_em;
    uint8_t*          obj;
    size_t            cap_obj;
    /* eventos e contadores */
    Pending          pend[MAX_PENDING];
    int               n_pend;
    uint64_t          deadline_posted;
    long long         dg_env, dg_rec, bytes_env, bytes_rec, refused_count, msgs_env, msgs_rec, events_lost;
    uint8_t           buf[BUF_PACKET], tmp[BUF_PACKET];
    uint8_t           msg[MSG_MAX];
};

static WrtcDirect* from_peer(WrtcEnginePeer* p) { return (WrtcDirect*)p; }
static WrtcDirectServer* server_from_peer(WrtcEnginePeer* p) { return (WrtcDirectServer*)p; }

const char* wrtc_direct_state_text(WrtcDirectState e)
{
    static const char* T[] = { "?", "connecting", "active", "no traffic", "closed", "failed" };
    return (unsigned)e < 6 ? T[e] : "?";
}

static const char* role(const WrtcDirect* d) { return d->client ? "client" : "server"; }

/* ------------------------------------------------------------------ eventos */

static void lose_event(WrtcDirect* d)
{
    if (d->events_lost++ % 1000 == 0)
        wrtc_log(WRTC_LOG_WARNING, "direct", "%p: the application does not read events: %lld dropped", (void*)d, d->events_lost);
}

static int copy_event(Pending* p, const WrtcDirectEvent* e)
{
    p->e = *e;
    p->mem = NULL;
    p->internal = INTERNAL_NONE;
    if (e->n)
    {
        p->mem = (uint8_t*)wrtc_alloc(e->n);
        if (!p->mem) return 0;
        memcpy(p->mem, e->data, e->n);
        p->e.data = p->mem;
    }
    return 1;
}

static void store_pending(WrtcDirect* d, const WrtcDirectEvent* e)
{
    int media = e->type == WRTC_DIRECT_EV_FRAME || e->type == WRTC_DIRECT_EV_OBJECT;
    if (d->n_pend == MAX_PENDING || (media && d->n_pend > MAX_PENDING / 2)) { lose_event(d); return; }
    if (!copy_event(&d->pend[d->n_pend], e)) { lose_event(d); return; }
    d->n_pend++;
}

static int post(WrtcDirect* d, const Pending* p)
{
    Pending* ev = (Pending*)wrtc_alloc(sizeof *ev);
    if (!ev) return 0;
    *ev = *p;
    if (wrtc_engine_event(&d->peer, ev)) return 1;
    wrtc_free(ev);
    return 0;
}

static void event(WrtcDirect* d, WrtcDirectEvent* e)
{
    Pending p;
    if (d->provisional) return;                                /* a aplicacao ainda nao conhece a sessao */
    if (d->n_pend) { store_pending(d, e); return; }
    if (!copy_event(&p, e)) { lose_event(d); return; }
    if (post(d, &p)) return;
    if (p.mem) wrtc_free(p.mem);
    store_pending(d, e);
}

static void resend_pending(WrtcDirect* d)
{
    int k = 0;
    while (k < d->n_pend && post(d, &d->pend[k])) k++;
    if (!k) return;
    memmove(d->pend, d->pend + k, sizeof(Pending) * (size_t)(d->n_pend - k));
    d->n_pend -= k;
}

static void event_empty(WrtcDirect* d, WrtcDirectEvent* e, WrtcDirectEv type)
{
    memset(e, 0, sizeof *e);
    e->type = type;
    e->state = d->state;
    e->session = d;
    e->flow = -1;
    e->capture_ntp_us = -1;
    e->channel_ok = d->channel == CHANNEL_OK;
}

static void event_simple(WrtcDirect* d, WrtcDirectEv type, int flow)
{
    WrtcDirectEvent e;
    event_empty(d, &e, type);
    e.flow = flow;
    e.reason = d->reason;
    event(d, &e);
}

static void change_state(WrtcDirect* d, WrtcDirectState e)
{
    if (d->state == e) return;
    d->state = e;
    wrtc_log(e == WRTC_DIRECT_FAILED ? WRTC_LOG_WARNING : WRTC_LOG_INFO, "direct", "%p (%s, session %u): %s", (void*)d, role(d), d->id,
             wrtc_direct_state_text(e));
    event_simple(d, WRTC_DIRECT_EV_STATE, -1);
}

/* A provisoria acabou: a aplicacao a fecha pela fila de eventos (op_entrega). */
static void try_discard(WrtcDirect* d)
{
    if (!d->discarded || d->discard_posted) return;
    Pending* ev = (Pending*)wrtc_alloc_zero(sizeof *ev);
    if (!ev) return;
    ev->internal = INTERNAL_DROP;
    if (wrtc_engine_event(&d->peer, ev)) d->discard_posted = 1;
    else wrtc_free(ev);
}

/* ------------------------------------------------------------------ canal: bytes */

/* O conjunto que a thread de rede espera: o UDP e o TCP do canal (se tcp_lido). Depois do
 * wrtc_engine_register a sessao nao mexe mais em ponta.socks/ponta.tcp (a thread de rede os le ao
 * tratar o registro, achado do ThreadSanitizer): so troca o conjunto por aqui, com listas dela. */
static void register_sockets(WrtcDirect* d)
{
    WrtcUdp* u[1] = { d->udp };
    WrtcTcp* t[1] = { d->tcp };
    uint8_t esc[1] = { 0 };
    wrtc_engine_change_sockets(d->peer.m, &d->peer, u, d->udp ? 1 : 0, t, esc, d->tcp && d->tcp_read ? 1 : 0);
}

/* Tira o TCP do motor e fecha o canal (TCP e TLS). */
static void channel_close_socket(WrtcDirect* d)
{
    if (d->tcp_read)
    {
        d->tcp_read = 0;
        register_sockets(d);
    }
    if (d->tcp) wrtc_tcp_close(d->tcp);
    wrtc_tls_destroy(d->tls);
    d->tcp = NULL;
    d->tls = NULL;
    d->n_ent = d->n_leave = 0;
    d->env_ret = 0;
    d->channel = CHANNEL_NOTHING;
    d->channel_ger++;
}

static int put_out(WrtcDirect* d, const uint8_t* p, size_t n)
{
    if (d->n_leave + n > LEAVE_MAX) return WRTC_ERROR_SHORT;
    if (d->n_leave + n > d->cap_leave)
    {
        size_t cap = d->cap_leave ? d->cap_leave : 16384;
        while (cap < d->n_leave + n) cap *= 2;
        uint8_t* b = (uint8_t*)wrtc_realloc(d->leave, cap);
        if (!b) return WRTC_ERROR_MEMORY;
        d->leave = b;
        d->cap_leave = cap;
    }
    memcpy(d->leave + d->n_leave, p, n);
    d->n_leave += n;
    return WRTC_OK;
}

static void channel_dropped(WrtcDirect* d, uint64_t now, const char* because);

static int tls_drain(WrtcDirect* d)
{
    int k;
    while (d->tls && (k = wrtc_tls_drain(d->tls, d->tmp, sizeof d->tmp)) > 0)
        if (put_out(d, d->tmp, (size_t)k) != WRTC_OK) return WRTC_ERROR_SHORT;
    return WRTC_OK;
}

/* Manda o que der do que espera o TCP. Erro = o canal caiu. */
static int channel_flush(WrtcDirect* d)
{
    size_t pos = 0;
    while (d->tcp && pos < d->n_leave)
    {
        int r = wrtc_tcp_send(d->tcp, d->leave + pos, d->n_leave - pos);
        if (r < 0) { d->n_leave = 0; return r; }
        if (r == 0) break;
        pos += (size_t)r;
    }
    if (pos) { memmove(d->leave, d->leave + pos, d->n_leave - pos); d->n_leave -= pos; }
    return WRTC_OK;
}

/* Uma mensagem inteira para o canal (com TLS, cifrada). WRTC_OK ou erro (o canal caiu). */
static int channel_write(WrtcDirect* d, const uint8_t* m, size_t n, uint64_t now)
{
    int r;
    if (!d->tcp) return WRTC_ERROR_STATE;
    if (d->tls) { r = wrtc_tls_write(d->tls, m, n); if (r == WRTC_OK) r = tls_drain(d); }
    else r = put_out(d, m, n);
    if (r == WRTC_OK) r = channel_flush(d);
    if (r != WRTC_OK) { channel_dropped(d, now, "channel write"); return r; }
    d->channel_tx = now;
    return WRTC_OK;
}

/* As MENSAGEM guardadas que ainda nao foram para este canal. */
static void channel_send_held(WrtcDirect* d, uint64_t now)
{
    while (d->channel == CHANNEL_OK && d->env_ret < d->n_ret)
    {
        size_t n = WRTC_DIRECT_HEADER + wrtc_be16(d->ret + d->env_ret + 2);
        int ger = d->channel_ger;
        if (channel_write(d, d->ret + d->env_ret, n, now) != WRTC_OK || ger != d->channel_ger) return;
        d->env_ret += n;
    }
}

/* O outro lado ja recebeu 'k' MENSAGEM desde o comeco: as primeiras saem da guarda. */
static void confirm_held(WrtcDirect* d, uint32_t k)
{
    uint32_t new_count = k - d->ret_base;
    if (new_count > d->ret_qtd) return;                           /* confirmou o que nao foi mandado: ignora */
    size_t pos = 0;
    for (uint32_t i = 0; i < new_count; i++) pos += WRTC_DIRECT_HEADER + wrtc_be16(d->ret + pos + 2);
    if (!pos) return;
    memmove(d->ret, d->ret + pos, d->n_ret - pos);
    d->n_ret -= pos;
    d->env_ret = d->env_ret > pos ? d->env_ret - pos : 0;
    d->ret_base = k;
    d->ret_qtd -= new_count;
}

static void send_confirm(WrtcDirect* d, uint64_t now)
{
    uint8_t m[16];
    int n = wrtc_dmsg_confirm(d->received, m, sizeof m);
    if (n > 0 && channel_write(d, m, (size_t)n, now) == WRTC_OK) d->confirmed = d->received;
    d->confirm_em = 0;
}

static void send_end(WrtcDirect* d, uint8_t reason, uint64_t now)
{
    uint8_t m[16];
    int n = wrtc_dmsg_end(reason, m, sizeof m);
    if (n <= 0 || !d->tcp) return;
    if (d->tls && wrtc_tls_state(d->tls) != WRTC_TLS_READY) return;
    int ger = d->channel_ger;
    if (channel_write(d, m, (size_t)n, now) != WRTC_OK || ger != d->channel_ger) return;
    if (d->tls) { wrtc_tls_close(d->tls); tls_drain(d); channel_flush(d); }
}

/* ------------------------------------------------------------------ midia: envio */

static void send_udp(WrtcDirect* d, const uint8_t* p, size_t n)
{
    if (!d->udp || !d->has_destination) return;
    if (wrtc_udp_send(d->udp, p, n, &d->destination) > 0) { d->dg_env++; d->bytes_env += (long long)n; }
}

static void send_rtcp(WrtcDirect* d, WrtcRtcpWriter* w)
{
    if (!d->prot || w->error || !w->n) return;
    int m = wrtc_protection_rtcp(d->prot, w->buf, w->n, sizeof d->buf);
    if (m > 0) send_udp(d, w->buf, (size_t)m);
}

static void send_bye(WrtcDirect* d)
{
    WrtcRtcpWriter w;
    uint32_t v[WRTC_DIRECT_MAX_FLOWS + 1];
    int n = 0;
    if (!d->prot) return;
    for (int i = 0; i < d->n_flows; i++) if (d->fx[i].sender) v[n++] = d->flows[i].ssrc;
    v[n++] = d->ssrc_rtcp;
    wrtc_rtcp_writer(&w, d->buf, sizeof d->buf - 64);
    wrtc_rtcp_put_rr(&w, d->ssrc_rtcp, NULL, 0);
    wrtc_rtcp_put_bye(&w, v, n, BYE_REASON, sizeof BYE_REASON - 1);
    send_rtcp(d, &w);
}

/* Fluxo meu (que este lado manda) com este SSRC de midia, RTX ou reparo. */
static int output_flow(const WrtcDirect* d, uint32_t ssrc, int* repair)
{
    for (int i = 0; i < d->n_flows; i++)
    {
        const WrtcDirectFlow* f = &d->flows[i];
        if (!d->fx[i].sender || !ssrc) continue;
        if (f->ssrc == ssrc || f->ssrc_rtx == ssrc) { *repair = 0; return i; }
        if (f->ssrc_fec == ssrc) { *repair = 1; return i; }
    }
    *repair = 0;
    return -1;
}

static void outputs(WrtcDirect* d, uint64_t now)
{
    int n, cls;
    if (!d->pacer || !d->prot) return;
    while ((n = wrtc_pacer_next(d->pacer, now, d->buf, sizeof d->buf - WRTC_PROTECTION_OVERHEAD_MAX, &cls)) > 0)
    {
        int repair = 0;
        uint32_t ssrc = n >= 12 ? wrtc_be32(d->buf + 8) : 0;
        int i = output_flow(d, ssrc, &repair);
        Flow* x = i >= 0 ? &d->fx[i] : NULL;
        if (!repair) wrtc_control_send(d->control, d->buf, (size_t)n, now);
        int generate = x && x->fec_g && x->level_fec && !repair && ssrc == d->flows[i].ssrc &&
                   cls != WRTC_PACER_RETRANSMISSION && cls != WRTC_PACER_PROBE;
        int checked = d->mode == WRTC_PROTECTION_VERIFIED;
        if (generate && !checked) wrtc_fec_generator_put(x->fec_g, d->buf, (size_t)n);
        int m = wrtc_protection_rtp(d->prot, d->buf, (size_t)n, sizeof d->buf);
        if (m < 0) continue;
        if (generate && checked) wrtc_fec_generator_put(x->fec_g, d->buf, (size_t)m);
        send_udp(d, d->buf, (size_t)m);
        if (generate)
        {
            int k;
            while ((k = wrtc_fec_generator_next(x->fec_g, d->tmp, sizeof d->tmp)) > 0) wrtc_pacer_put(d->pacer, d->tmp, (size_t)k, cls, now);
        }
    }
}

/* ------------------------------------------------------------------ midia: entrada */

static int input_flow(const WrtcDirect* d, uint32_t ssrc)
{
    for (int i = 0; i < d->n_flows; i++)
    {
        const WrtcDirectFlow* f = &d->flows[i];
        if (d->fx[i].rec && ssrc && (f->ssrc == ssrc || f->ssrc_rtx == ssrc || f->ssrc_fec == ssrc)) return i;
    }
    return -1;
}

static void active_server(WrtcDirect* d, uint64_t now);

/* Pacote valido do outro lado: o caminho acompanha a origem (troca de IP, NAT). */
static void valid(WrtcDirect* d, const WrtcAddress* origin, uint64_t now)
{
    d->last_rx = now;
    if (!d->has_fixed && (!d->has_destination || !wrtc_address_equal(&d->destination, origin)))
    {
        char t[WRTC_ADDRESS_TEXT_MAX] = "?";
        wrtc_address_text(origin, t, sizeof t);
        if (d->has_destination) wrtc_log(WRTC_LOG_INFO, "direct", "%p (%s): the other side is now at %s", (void*)d, role(d), t);
        d->destination = *origin;
        d->has_destination = 1;
    }
    if (!d->client && d->state == WRTC_DIRECT_CONNECTING) active_server(d, now);   /* o PRONTO se perdeu */
}

/* Pacotes que o FEC recuperou: entram como RTX (SEQ original na frente da carga). */
static void recovered(WrtcDirect* d, int i, uint64_t now)
{
    Flow* x = &d->fx[i];
    const WrtcDirectFlow* f = &d->flows[i];
    int k;
    while ((k = wrtc_fec_receiver_recovered(x->fec_r, d->tmp, sizeof d->tmp - 2)) > 0)
    {
        uint8_t* p = d->tmp;
        size_t n = (size_t)k;
        if (n < 12) continue;
        size_t h = 12 + 4 * (size_t)(p[0] & 0x0F);
        if ((p[0] & 0x10) && n >= h + 4) h += 4 + 4 * (size_t)wrtc_be16(p + h + 2);
        /* no modo verificado o recuperado traz o CRC do original: o que nao confere nao entra */
        if (h > n || (d->mode == WRTC_PROTECTION_VERIFIED && wrtc_rtp_crc_check(p, n, EXT_CRC) != WRTC_OK)) { x->fec_bad++; continue; }
        x->recovered_fec++;
        if (f->ssrc_rtx && f->pt_rtx)
        {
            uint16_t seq = wrtc_be16(p + 2);
            memmove(p + h + 2, p + h, n - h);
            wrtc_put_be16(p + h, seq);
            p[1] = (uint8_t)((p[1] & 0x80) | f->pt_rtx);
            wrtc_put_be32(p + 8, f->ssrc_rtx);
            n += 2;
        }
        wrtc_receiver_rtp(x->rec, p, n, now);
    }
}

static void receive_rtp(WrtcDirect* d, uint8_t* p, size_t n, const WrtcAddress* origin, uint64_t now)
{
    int m = wrtc_protection_rtp_open(d->prot, p, n);
    if (m < 0) { d->refused_count++; return; }
    uint32_t ssrc = wrtc_be32(p + 8);
    int i = input_flow(d, ssrc);
    if (i < 0) { d->refused_count++; return; }
    valid(d, origin, now);
    Flow* x = &d->fx[i];
    const WrtcDirectFlow* f = &d->flows[i];
    if (ssrc == f->ssrc_fec)
    {
        if (x->fec_r) { wrtc_fec_receiver_repair(x->fec_r, p, (size_t)m); recovered(d, i, now); }
        return;
    }
    if (d->twcc) wrtc_twcc_receiver_packet(d->twcc, p, (size_t)m, EXT_TWCC, now);
    if (x->fec_r && ssrc == f->ssrc) wrtc_fec_receiver_media(x->fec_r, p, (size_t)m);
    wrtc_receiver_rtp(x->rec, p, (size_t)m, now);
    if (x->fec_r) recovered(d, i, now);
}

static void blocks(WrtcDirect* d, const WrtcRtcpPacket* pk, uint64_t now)
{
    int rep;
    for (int b = 0; b < pk->n_blocks; b++)
    {
        int i = output_flow(d, pk->blocks[b].ssrc, &rep);
        if (i < 0 || rep || pk->blocks[b].ssrc != d->flows[i].ssrc) continue;
        wrtc_sender_rr(d->fx[i].sender, &pk->blocks[b], now);
        uint32_t rtt = wrtc_sender_rtt_us(d->fx[i].sender);
        if (d->control)
        {
            wrtc_control_rr(d->control, pk->blocks[b].fraction, now);
            if (rtt) wrtc_control_rtt(d->control, rtt);
        }
        if (rtt) for (int k = 0; k < d->n_flows; k++) if (d->fx[k].rec) wrtc_receiver_rtt(d->fx[k].rec, rtt);
    }
}

static void request_key(WrtcDirect* d, int i, uint64_t now)
{
    Flow* x = &d->fx[i];
    if (!wrtc_sender_request_keyframe(x->sender)) return;
    /* no maximo um pedido a cada 300 ms ou 1,2 RTT (o libwebrtc usa 300 ms): enquanto espera, o
     * outro lado repete o PLI a cada 200 ms; atender cada um faria um quadro-chave atras do outro
     * (cinco por segundo depois de uma queda), a fonte passaria da taxa e o ritmo descartaria
     * justamente os quadros-chave. O repetido nao corta os reenvios: o quadro-chave que ja vai a
     * caminho ainda pode precisar deles. */
    uint64_t rtt = wrtc_sender_rtt_us(x->sender), interval = rtt * 6u / 5u > 300000u ? rtt * 6u / 5u : 300000u;
    if (x->keys_requested && now - x->last_key_us < interval) return;
    x->keys_requested++;
    x->last_key_us = now;
    /* o outro lado vai esperar o quadro-chave: reenviar o que veio antes so ocuparia a banda (depois
     * de uma queda, os reenvios velhos ficariam na frente do quadro-chave no ritmo) */
    wrtc_sender_cut_retransmission(x->sender, now);
    wrtc_pacer_drop(d->pacer, WRTC_PACER_RETRANSMISSION);
    event_simple(d, WRTC_DIRECT_EV_REQUEST_KEYFRAME, i);
}

static void remote_end(WrtcDirect* d, int reason);

static int output_media_flow(const WrtcDirect* d, uint32_t ssrc)
{
    int rep, i = output_flow(d, ssrc, &rep);
    return i >= 0 && !rep && d->flows[i].ssrc == ssrc ? i : -1;
}

static void receive_rtcp(WrtcDirect* d, uint8_t* p, size_t n, const WrtcAddress* origin, uint64_t now)
{
    int m = wrtc_protection_rtcp_open(d->prot, p, n);
    if (m < 0) { d->refused_count++; return; }
    if (wrtc_rtcp_validate(p, (size_t)m) <= 0) { d->refused_count++; return; }
    valid(d, origin, now);
    WrtcRtcpReader l;
    WrtcRtcpPacket pk;
    wrtc_rtcp_reader(&l, p, (size_t)m);
    while (wrtc_rtcp_next(&l, &pk) == 1)
    {
        int i;
        switch (pk.type)
        {
            case 200:
                i = input_flow(d, pk.ssrc);
                if (i >= 0 && d->flows[i].ssrc == pk.ssrc) wrtc_receiver_sr(d->fx[i].rec, pk.ntp, pk.rtp_ts, now);
                blocks(d, &pk, now);
                break;
            case 201: blocks(d, &pk, now); break;
            case 203:
                if (pk.n_reason == sizeof BYE_REASON - 1 && pk.reason && !memcmp(pk.reason, BYE_REASON, pk.n_reason))
                {
                    remote_end(d, WRTC_DIRECT_END_NORMAL);
                    return;
                }
                break;
            case 205:
                if (pk.fmt == 1 && (i = output_media_flow(d, pk.ssrc_media)) >= 0)
                {
                    /* em pedacos: um NACK grande (depois de uma queda) nao e recusado inteiro */
                    uint16_t seqs[256];
                    size_t pos = 0;
                    int k, any = 0;
                    while ((k = wrtc_rtcp_nack_from(&pk, &pos, seqs, 256)) > 0) { wrtc_sender_nack(d->fx[i].sender, d->pacer, seqs, k, now); any = 1; }
                    if (any) d->fx[i].nacks_rx++;
                    request_key(d, i, now);                  /* NACK do que ja saiu do historico */
                }
                else if (pk.fmt == 15 && d->control) wrtc_control_twcc(d->control, &pk, now);
                break;
            case 206:
                if (pk.fmt == 1 && (i = output_media_flow(d, pk.ssrc_media)) >= 0)
                {
                    wrtc_sender_pli(d->fx[i].sender);
                    d->fx[i].plis_rx++;
                    request_key(d, i, now);
                }
                else if (pk.fmt == 4)
                {
                    WrtcRtcpFir v[8];
                    int k = wrtc_rtcp_fir(&pk, v, 8);
                    for (int j = 0; j < k; j++) if ((i = output_media_flow(d, v[j].ssrc)) >= 0) { wrtc_sender_fir(d->fx[i].sender, v[j].seq); request_key(d, i, now); }
                }
                else if (pk.fmt == 15 && d->control)
                {
                    uint64_t bps;
                    uint32_t ssrcs[8];
                    if (wrtc_rtcp_remb(&pk, &bps, ssrcs, 8) >= 0) wrtc_control_remb(d->control, bps, now);
                }
                break;
            default: break;
        }
    }
}

static int media_alive(const WrtcDirect* d)
{
    return d->has_table && d->prot && (d->state == WRTC_DIRECT_CONNECTING || d->state == WRTC_DIRECT_ACTIVE || d->state == WRTC_DIRECT_NO_TRAFFIC);
}

static void input_udp(WrtcDirect* d, WrtcDatagrama* g, uint64_t now)
{
    d->dg_rec++;
    d->bytes_rec += g->n;
    if (!media_alive(d)) return;
    uint8_t* p = g->d;
    size_t n = g->n;
    if (wrtc_rtp_e_rtcp(p, n)) receive_rtcp(d, p, n, &g->origin, now);
    else if (n >= 12 && (p[0] >> 6) == 2) receive_rtp(d, p, n, &g->origin, now);
    else d->refused_count++;
}

/* ------------------------------------------------------------------ midia: a volta */

static void policy_fec(WrtcDirect* d, uint64_t now)
{
    for (int i = 0; i < d->n_flows; i++)
    {
        Flow* x = &d->fx[i];
        if (!x->fec_g) continue;
        const WrtcSenderCounters* k = wrtc_sender_counters(x->sender);
        if (k->rrs != x->rrs_seen)
        {
            x->rrs_seen = k->rrs;
            x->last_value = wrtc_sender_loss(x->sender) / 256.0;
            /* RR a cada 1 s: sobe rapido (media de uns 2 s) e desce devagar (uns 5 s) */
            double a = x->last_value > x->loss ? 0.5 : 0.2;
            x->loss = x->loss * (1.0 - a) + x->last_value * a;
        }
        int target;
        switch (d->fec_fixed)
        {
            case WRTC_DIRECT_FEC_ROWS_ONLY: target = 1; break;
            case WRTC_DIRECT_FEC_ALWAYS_2D: target = 2; break;
            case WRTC_DIRECT_FEC_NEVER:     target = 0; break;
            default:
                if (x->loss >= 0.05 || x->last_value >= 0.10) target = 2;
                else if (x->loss >= 0.01) target = x->level_fec == 2 && x->loss >= 0.03 ? 2 : 1;
                else target = x->level_fec >= 1 && x->loss >= 0.005 ? 1 : 0;
                break;
        }
        /* perda de congestionamento (a propria fila no gargalo): o reparo disputaria a banda que
         * falta e so pioraria (no perfil radio da 6.8, com FEC: video 89% e p95 de 642 ms; sem: 94% e
         * 302 ms). Com sobrecarga ou a taxa caindo nos ultimos 10 s, o FEC desliga, qualquer que seja
         * a perda: a taxa de perda nao diz se ela veio da fila (na queda da banda a fila transborda e
         * a media passa de 5%) ou do radio. Com banda estreita, so linhas (+10%) */
        uint32_t rate = d->control ? wrtc_control_rate(d->control) : 0;
        if (d->fec_fixed == WRTC_DIRECT_FEC_AUTO)
        {
            if (d->overload_us && now - d->overload_us < 10000000u) target = 0;
            if (rate && rate < 500000u && target > 1) target = 1;
        }
        if (target > d->fec_max) target = d->fec_max;
        if (target == x->level_fec) continue;
        wrtc_fec_generator_levels(x->fec_g, (uint8_t)(target ? FEC_L : 0), (uint8_t)(target == 2 ? FEC_D : 0));
        wrtc_log(WRTC_LOG_INFO, "direct", "%p (%s): flow %d, FEC %s (loss %.1f%%)", (void*)d, role(d), i,
                 target == 2 ? "rows and columns" : target ? "rows only" : "off", x->loss * 100.0);
        x->level_fec = target;
    }
}

static void reports(WrtcDirect* d, uint64_t now)
{
    WrtcRtcpWriter w;
    WrtcRtcpBlock b[WRTC_DIRECT_MAX_FLOWS];
    int nb = 0;
    for (int i = 0; i < d->n_flows; i++) if (d->fx[i].rec) wrtc_receiver_block(d->fx[i].rec, now, &b[nb++]);
    wrtc_rtcp_writer(&w, d->buf, sizeof d->buf - 64);
    uint32_t remetente = 0;
    for (int i = 0; i < d->n_flows; i++)
    {
        if (!d->fx[i].sender) continue;
        wrtc_sender_sr(d->fx[i].sender, now, &w, remetente ? NULL : b, remetente ? 0 : nb);
        if (!remetente) remetente = d->flows[i].ssrc;
    }
    if (!remetente) { remetente = d->ssrc_rtcp; wrtc_rtcp_put_rr(&w, remetente, b, nb); }
    wrtc_rtcp_put_cname(&w, remetente, d->cname);
    send_rtcp(d, &w);
}

/* Parte da taxa que sobra para quem codifica, tirado o FEC. */
static uint32_t rate_util(const WrtcDirect* d, uint32_t rate)
{
    int level = 0;
    for (int i = 0; i < d->n_flows; i++) if (d->fx[i].level_fec > level) level = d->fx[i].level_fec;
    if (level == 2) return (uint32_t)((uint64_t)rate * (FEC_L * FEC_D) / (FEC_L * FEC_D + FEC_L + FEC_D));
    if (level == 1) return (uint32_t)((uint64_t)rate * FEC_L / (FEC_L + 1));
    return rate;
}

static void media(WrtcDirect* d, uint64_t now)
{
    WrtcRtcpWriter w;
    for (int i = 0; i < d->n_flows; i++)
    {
        Flow* x = &d->fx[i];
        if (!x->rec) continue;
        WrtcFrame q;
        while (wrtc_receiver_frame(x->rec, now, &q) == 1)
        {
            WrtcDirectEvent e;
            event_empty(d, &e, WRTC_DIRECT_EV_FRAME);
            e.flow = i;
            e.ts = q.ts;
            e.key = q.key;
            int64_t ntp;
            e.capture_ntp_us = wrtc_receiver_instant(x->rec, q.ts, &ntp) ? ntp : -1;
            if (d->flows[i].type == WRTC_DIRECT_OBJECT)
            {
                e.type = WRTC_DIRECT_EV_OBJECT;
                if (wrtc_object_read(q.data, q.n, &e.object_type, &e.ts_ref, &e.data, &e.n) != WRTC_OK) { x->malformed++; continue; }
            }
            else { e.data = q.data; e.n = q.n; }
            x->frames_rec++;
            event(d, &e);
        }
        wrtc_rtcp_writer(&w, d->buf, sizeof d->buf - 64);
        if (wrtc_receiver_rtcp(x->rec, now, &w) > 0) send_rtcp(d, &w);   /* NACK e PLI */
    }
    if (d->twcc && wrtc_twcc_receiver_deadline(d->twcc, now) <= now)
    {
        wrtc_rtcp_writer(&w, d->buf, sizeof d->buf - 64);
        if (wrtc_twcc_receiver_rtcp(d->twcc, now, &w, 0) > 0) send_rtcp(d, &w);
    }
    if (now >= d->next_rtcp)
    {
        reports(d, now);
        policy_fec(d, now);
        d->next_rtcp = now + RTCP_US;
    }
    if (d->control && d->pacer)
    {
        uint32_t rate = wrtc_control_rate(d->control);
        if (wrtc_control_signal(d->control) == WRTC_SIGNAL_OVERLOAD || (d->rate_previous && rate < d->rate_previous - d->rate_previous / 10)) d->overload_us = now;
        d->rate_previous = rate;
        wrtc_pacer_rate(d->pacer, rate);
        uint32_t util = rate_util(d, rate);
        uint32_t dif = util > d->rate_announced ? util - d->rate_announced : d->rate_announced - util;
        int do_send = 0;
        for (int i = 0; i < d->n_flows; i++) do_send |= d->fx[i].sender != NULL;
        if (do_send && (!d->rate_announced || dif > d->rate_announced / 20))
        {
            d->rate_announced = util;
            WrtcDirectEvent e;
            event_empty(d, &e, WRTC_DIRECT_EV_RATE);
            e.rate_bps = util;
            event(d, &e);
        }
    }
}

static void traffic(WrtcDirect* d, uint64_t now)
{
    int muted = now - d->last_rx >= d->no_traffic_us;
    if (d->state == WRTC_DIRECT_ACTIVE && muted) change_state(d, WRTC_DIRECT_NO_TRAFFIC);
    else if (d->state == WRTC_DIRECT_NO_TRAFFIC && !muted) change_state(d, WRTC_DIRECT_ACTIVE);
}

/* ------------------------------------------------------------------ tabela e camadas de midia */

static int request_valid(const WrtcDirectRequest* p)
{
    switch (p->type)
    {
        case WRTC_DIRECT_VIDEO:  return wrtc_format_video((WrtcFormat)p->format);
        case WRTC_DIRECT_AUDIO:  return p->format == WRTC_FMT_OPUS || p->format == WRTC_FMT_G711;
        case WRTC_DIRECT_OBJECT: return p->format == WRTC_FMT_OBJECT;
        default:                 return 0;
    }
}

static int accept_format(uint32_t receive, uint8_t format) { return !receive || (format < 32 && (receive & (1u << format))); }

static int ssrc_used(const WrtcDirect* d, uint32_t s)
{
    if (!s || s == d->ssrc_rtcp) return 1;
    for (int i = 0; i < d->n_flows; i++)
        if (d->flows[i].ssrc == s || d->flows[i].ssrc_rtx == s || d->flows[i].ssrc_fec == s) return 1;
    return 0;
}

static uint32_t ssrc_new(const WrtcDirect* d)
{
    uint32_t s = 0;
    while (ssrc_used(d, s)) wrtc_random(&s, sizeof s);
    return s;
}

static void put_flow(WrtcDirect* d, const WrtcDirectRequest* p, int flow_dir)
{
    if (d->n_flows >= WRTC_DIRECT_MAX_FLOWS || !request_valid(p)) return;
    WrtcDirectFlow f;
    memset(&f, 0, sizeof f);
    f.idx = (uint8_t)d->n_flows;
    f.flow_dir = (uint8_t)flow_dir;
    f.type = p->type;
    f.format = p->format;
    f.channels = p->type == WRTC_DIRECT_AUDIO ? (uint8_t)(p->channels ? p->channels : 1) : 0;
    f.clock_rate = wrtc_format_clock((WrtcFormat)p->format);
    f.pt = (uint8_t)d->next_pt++;
    f.reference = 255;
    d->flows[d->n_flows] = f;                               /* zerado: os SSRC sorteados conferem com os ja postos */
    d->flows[d->n_flows].ssrc = ssrc_new(d);
    if (p->type != WRTC_DIRECT_AUDIO)
    {
        d->flows[d->n_flows].pt_rtx = (uint8_t)d->next_pt++;
        d->flows[d->n_flows].ssrc_rtx = ssrc_new(d);
        if (d->fec_max)
        {
            d->flows[d->n_flows].pt_fec = PT_FEC;
            d->flows[d->n_flows].ssrc_fec = ssrc_new(d);
        }
    }
    d->n_flows++;
}

/* k-esimo pedido deste lado -> indice na tabela (o mesmo tipo e formato, na ordem). */
static void map_my(WrtcDirect* d)
{
    int flow_dir = d->client ? WRTC_DIRECT_FROM_CLIENT : WRTC_DIRECT_FROM_SERVER;
    uint8_t used[WRTC_DIRECT_MAX_FLOWS] = { 0 };
    for (int k = 0; k < WRTC_DIRECT_MAX_FLOWS; k++) d->my[k] = -1;
    for (int k = 0; k < d->n_send; k++)
        for (int j = 0; j < d->n_flows; j++)
        {
            const WrtcDirectFlow* f = &d->flows[j];
            if (used[j] || f->flow_dir != flow_dir || f->type != d->do_send[k].type || f->format != d->do_send[k].format) continue;
            used[j] = 1;
            d->my[k] = j;
            break;
        }
}

static int level_de(int mask) { return mask & WRTC_DIRECT_FEC_2D ? 2 : mask & WRTC_DIRECT_FEC_ROWS ? 1 : 0; }

/* Cria envio/recepcao/FEC de cada fluxo, a protecao, o ritmo e o controle. */
static int create_media(WrtcDirect* d, const uint8_t* local_key, const uint8_t* local_salt, const uint8_t* remote_key,
                      const uint8_t* remote_salt, uint64_t now)
{
    int my_direction = d->client ? WRTC_DIRECT_FROM_CLIENT : WRTC_DIRECT_FROM_SERVER;
    int receive = 0;
    d->ntp_zero = wrtc_ntp_now() - wrtc_us_to_ntp((int64_t)now);
    d->ssrc_rtcp = ssrc_new(d);
    WrtcProtectionConfig pc;
    memset(&pc, 0, sizeof pc);
    pc.mode = d->mode;
    pc.local_key = local_key;
    pc.local_salt = local_salt;
    pc.remote_key = remote_key;
    pc.remote_salt = remote_salt;
    pc.ext_crc = EXT_CRC;
    d->prot = wrtc_protection_create(&pc);
    if (!d->prot) return WRTC_ERROR_CRYPTO;
    WrtcControlConfig cc;
    memset(&cc, 0, sizeof cc);
    cc.ext_twcc = EXT_TWCC;
    cc.rate_initial = d->rate_initial;
    cc.rate_min = d->rate_min;
    cc.rate_max = d->rate_max;
    cc.ignore_blackout_ms = 500;                                /* queda do radio nao e congestionamento (6.8) */
    d->control = wrtc_control_create(&cc);
    WrtcPacerConfig rc;
    memset(&rc, 0, sizeof rc);
    rc.rate_bps = d->control ? wrtc_control_rate(d->control) : 0;
    rc.radio = 1;                                             /* protege o audio quando a fonte passa da banda (6.8) */
    rc.queue_max_ms = 600;
    d->pacer = wrtc_pacer_create(&rc);
    if (!d->control || !d->pacer) return WRTC_ERROR_MEMORY;
    for (int i = 0; i < d->n_flows; i++)
    {
        const WrtcDirectFlow* f = &d->flows[i];
        Flow* x = &d->fx[i];
        if (f->flow_dir == my_direction)
        {
            WrtcSenderConfig ec;
            memset(&ec, 0, sizeof ec);
            ec.format = (WrtcFormat)f->format;
            ec.ssrc = f->ssrc;
            ec.clock_rate = f->clock_rate;
            ec.pt = f->pt;
            ec.ssrc_rtx = f->ssrc_rtx;
            ec.pt_rtx = f->pt_rtx;
            ec.ext_twcc = EXT_TWCC;
            ec.ntp_zero = d->ntp_zero;
            if (f->type == WRTC_DIRECT_AUDIO) ec.history_packets = 1;          /* sem NACK no audio */
            snprintf(ec.cname, sizeof ec.cname, "%s", d->cname);
            x->sender = wrtc_sender_create(&ec, now);
            if (!x->sender) return WRTC_ERROR_MEMORY;
            if (f->pt_fec && f->ssrc_fec)
            {
                WrtcFecConfig fc;
                memset(&fc, 0, sizeof fc);
                fc.ssrc_protected = f->ssrc;
                fc.ssrc_fec = f->ssrc_fec;
                fc.pt_fec = f->pt_fec;
                fc.L = FEC_L;
                fc.D = FEC_D;
                x->fec_g = wrtc_fec_generator_create(&fc);
                if (!x->fec_g) return WRTC_ERROR_MEMORY;
                wrtc_fec_generator_levels(x->fec_g, 0, 0);                         /* a politica liga */
            }
        }
        else
        {
            WrtcReceiverConfig rcfg;
            memset(&rcfg, 0, sizeof rcfg);
            rcfg.format = (WrtcFormat)f->format;
            rcfg.ssrc = f->ssrc;
            rcfg.clock_rate = f->clock_rate;
            rcfg.pt = f->pt;
            rcfg.ssrc_rtx = f->ssrc_rtx;
            rcfg.pt_rtx = f->pt_rtx;
            rcfg.local_ssrc = d->ssrc_rtcp;
            rcfg.nack = f->type != WRTC_DIRECT_AUDIO;
            rcfg.pli = f->type == WRTC_DIRECT_VIDEO;
            if (f->type == WRTC_DIRECT_OBJECT) rcfg.limit_frame = d->object_max + WRTC_OBJECT_HEADER;
            x->rec = wrtc_receiver_create(&rcfg);
            if (!x->rec) return WRTC_ERROR_MEMORY;
            if (f->pt_fec && f->ssrc_fec)
            {
                x->fec_r = wrtc_fec_receiver_create(f->ssrc, f->ssrc_fec, 0);
                if (!x->fec_r) return WRTC_ERROR_MEMORY;
            }
            receive = 1;
        }
    }
    if (receive)
    {
        WrtcTwccReceiverConfig tc;
        memset(&tc, 0, sizeof tc);
        tc.local_ssrc = d->ssrc_rtcp;
        d->twcc = wrtc_twcc_receiver_create(&tc);
        if (!d->twcc) return WRTC_ERROR_MEMORY;
    }
    map_my(d);
    d->has_table = 1;
    d->next_rtcp = now;                                  /* o primeiro relatorio ja abre o caminho */
    d->last_rx = now;
    if (wrtc_log_active(WRTC_LOG_INFO))
    {
        char t[WRTC_ADDRESS_TEXT_MAX] = "?";
        wrtc_address_text(&d->destination, t, sizeof t);
        wrtc_log(WRTC_LOG_INFO, "direct", "%p (%s, session %u): protection %s, %d flow(s), FEC up to %s, media to %s", (void*)d, role(d), d->id,
                 wrtc_protection_text(d->mode), d->n_flows, d->fec_max == 2 ? "rows and columns" : d->fec_max ? "rows" : "none", t);
    }
    return WRTC_OK;
}

static int open_udp(WrtcDirect* d, const WrtcAddress* local)
{
    WrtcAddress e = *local;
    int error = 0;
    e.port = 0;
    d->udp = wrtc_udp_open(&e, &error);
    if (!d->udp) return error ? error : WRTC_ERROR_STATE;
    return WRTC_OK;
}

static int mode_preferred(int common)
{
    if (common & WRTC_PROTECTION_CIPHERED) return WRTC_PROTECTION_CIPHERED;
    if (common & WRTC_PROTECTION_AUTHENTICATED) return WRTC_PROTECTION_AUTHENTICATED;
    if (common & WRTC_PROTECTION_VERIFIED) return WRTC_PROTECTION_VERIFIED;
    if (common & WRTC_PROTECTION_OPEN) return WRTC_PROTECTION_OPEN;
    return 0;
}

/* Modos que este lado aceita (os com chave so com TLS no canal). */
static int modes_accepted(const WrtcDirect* d)
{
    int m = (d->modes ? d->modes : 15) & 15;
    if (!d->use_tls) m &= ~(WRTC_PROTECTION_CIPHERED | WRTC_PROTECTION_AUTHENTICATED);
    return m;
}

/* ------------------------------------------------------------------ abertura (servidor) */

static void failed(WrtcDirect* d, const char* because, int reason)
{
    wrtc_log(WRTC_LOG_WARNING, "direct", "%p (%s): opening failed: %s", (void*)d, role(d), because);
    d->reason = reason;
    change_state(d, WRTC_DIRECT_FAILED);
}

static void drop(WrtcDirect* d, uint64_t now, uint8_t end_reason)
{
    if (end_reason != 255) send_end(d, end_reason, now);
    channel_close_socket(d);
    d->discarded = 1;
    try_discard(d);
}

static void active_server(WrtcDirect* d, uint64_t now)
{
    if (d->state != WRTC_DIRECT_CONNECTING) return;
    d->next_rtcp = now;
    d->last_rx = now;
    event_simple(d, WRTC_DIRECT_EV_FLOWS, -1);
    change_state(d, WRTC_DIRECT_ACTIVE);
}

static void accept_ola(WrtcDirect* d, const WrtcDirectHello* o, uint64_t now)
{
    WrtcDirectServer* s = d->srv;
    int closed;
    thread_mutex_lock_inline(&s->lock);
    closed = s->closed;
    if (!closed)
    {
        int unique;
        do
        {
            wrtc_random(&d->id, sizeof d->id);
            unique = d->id != 0;
            for (WrtcDirect* x = s->sessions; x && unique; x = x->next_srv) if (x != d && x->id == d->id) unique = 0;
        } while (!unique);
    }
    thread_mutex_unlock_inline(&s->lock);
    if (closed) { drop(d, now, WRTC_DIRECT_END_REFUSED); return; }
    d->mode = mode_preferred(modes_accepted(d) & o->modes);
    if (!d->mode)
    {
        wrtc_log(WRTC_LOG_WARNING, "direct", "%p: HELLO without a common protection mode (client 0x%x, server 0x%x)", (void*)d, o->modes, modes_accepted(d));
        drop(d, now, WRTC_DIRECT_END_NO_MODE);
        return;
    }
    d->fec_max = level_de(d->fec_accepted & o->fec);
    WrtcAddress local, remote;
    if (wrtc_tcp_local(d->tcp, &local) != WRTC_OK || wrtc_tcp_remote(d->tcp, &remote) != WRTC_OK || open_udp(d, &local) != WRTC_OK)
    {
        drop(d, now, WRTC_DIRECT_END_REFUSED);
        return;
    }
    d->destination = remote;
    d->destination.port = o->port_udp;
    d->has_destination = o->port_udp != 0;
    d->udp_other = d->destination;
    if (d->has_fixed) { d->destination = d->destination_fixed; d->has_destination = 1; }
    d->next_pt = PT_FIRST;
    for (int k = 0; k < d->n_send; k++) if (accept_format(o->receive, d->do_send[k].format)) put_flow(d, &d->do_send[k], WRTC_DIRECT_FROM_SERVER);
    for (int k = 0; k < o->n_send; k++) if (accept_format(d->receive, o->do_send[k].format)) put_flow(d, &o->do_send[k], WRTC_DIRECT_FROM_CLIENT);
    for (int i = 0; i < d->n_flows; i++)
    {
        WrtcDirectFlow* f = &d->flows[i];
        if (f->type != WRTC_DIRECT_OBJECT) continue;
        for (int j = 0; j < d->n_flows; j++)
            if (d->flows[j].type == WRTC_DIRECT_VIDEO && d->flows[j].flow_dir == f->flow_dir) { f->reference = (uint8_t)j; break; }
    }
    WrtcDirectSessionMsg m;
    memset(&m, 0, sizeof m);
    m.id = d->id;
    wrtc_random(d->secret, sizeof d->secret);
    memcpy(m.secret, d->secret, 16);
    m.mode = (uint8_t)d->mode;
    if (d->mode == WRTC_PROTECTION_CIPHERED || d->mode == WRTC_PROTECTION_AUTHENTICATED)
    {
        wrtc_random(m.server_key, sizeof m.server_key);
        wrtc_random(m.server_salt, sizeof m.server_salt);
        wrtc_random(m.client_key, sizeof m.client_key);
        wrtc_random(m.client_salt, sizeof m.client_salt);
    }
    WrtcAddress ul;
    wrtc_udp_local(d->udp, &ul);
    m.port_udp = ul.port;
    snprintf(m.cname, sizeof m.cname, "%s", d->cname);
    m.ext_twcc = EXT_TWCC;
    m.ext_crc = EXT_CRC;
    m.n_flows = d->n_flows;
    memcpy(m.flows, d->flows, sizeof(WrtcDirectFlow) * (size_t)d->n_flows);
    register_sockets(d);                                      /* o UDP passa a ser lido */
    if (create_media(d, m.server_key, m.server_salt, m.client_key, m.client_salt, now) != WRTC_OK)
    {
        drop(d, now, WRTC_DIRECT_END_REFUSED);
        return;
    }
    int n = wrtc_dmsg_session(&m, d->msg, sizeof d->msg);
    memset(&m, 0, sizeof m);                                  /* as chaves nao ficam na pilha */
    int ger = d->channel_ger;
    if (n <= 0 || channel_write(d, d->msg, (size_t)n, now) != WRTC_OK || ger != d->channel_ger) return;
    d->provisional = 0;
    d->channel = CHANNEL_OK;
    d->channel_rx = now;
    WrtcDirectEvent e;
    event_empty(d, &e, WRTC_DIRECT_EV_SESSION_NEW);
    event(d, &e);
    channel_send_held(d, now);
}

/* Depois de tirar o TCP do motor e antes de por o novo: o que ainda estava na fila do canal velho
 * nao pode ser lido como do novo. O UDP que esperava e tratado. */
static void drain_old(WrtcDirect* d, uint64_t now)
{
    WrtcDatagrama* g;
    while (ring_queue_pop_mc_(&d->peer.input, d->peer.input_buf, &g, (int)sizeof g))
    {
        if (g->type == WRTC_DG_UDP) input_udp(d, g, now);
        wrtc_engine_give_back(d->peer.m, g);
    }
}

/* RETOMA numa provisoria: o canal passa para a sessao viva. */
static void adopt(WrtcDirect* x, uint32_t id, const uint8_t secret[16], uint32_t received, uint64_t now)
{
    WrtcDirectServer* s = x->srv;
    WrtcDirect* t = NULL;
    thread_mutex_lock_inline(&s->lock);
    for (WrtcDirect* d = s->sessions; d; d = d->next_srv)
        if (d != x && !d->provisional && d->id == id && d->has_table)
        {
            if (wrtc_equal_constant_time(d->secret, secret, 16)) { t = d; wrtc_engine_take(&t->peer); }
            break;
        }
    thread_mutex_unlock_inline(&s->lock);
    if (!t)
    {
        wrtc_log(WRTC_LOG_WARNING, "direct", "%p: RESUME of session %u, which does not exist (or wrong secret)", (void*)x, id);
        drop(x, now, WRTC_DIRECT_END_NO_SESSION);
        return;
    }
    /* o canal sai da provisoria */
    WrtcTcp* tcp = x->tcp;
    WrtcTls* tls = x->tls;
    x->tcp_read = 0;
    register_sockets(x);
    x->tcp = NULL;
    x->tls = NULL;
    channel_close_socket(x);
    x->discarded = 1;
    try_discard(x);
    /* e entra na sessao viva */
    thread_mutex_lock_inline(&t->lock);
    if (t->closing || t->state == WRTC_DIRECT_CLOSED || t->state == WRTC_DIRECT_FAILED)
    {
        thread_mutex_unlock_inline(&t->lock);
        wrtc_tls_destroy(tls);
        wrtc_tcp_close(tcp);
        wrtc_engine_release(&t->peer);
        return;
    }
    int down = t->channel != CHANNEL_OK;
    channel_close_socket(t);                                    /* o canal velho, se o servidor ainda nao tinha visto a queda */
    drain_old(t, now);
    t->tcp = tcp;
    t->tls = tls;
    t->tcp_read = 1;
    register_sockets(t);
    t->channel = CHANNEL_OK;
    t->channel_rx = t->channel_tx = now;
    t->no_channel_since = 0;
    t->resumptions++;
    confirm_held(t, received);
    t->env_ret = 0;
    send_confirm(t, now);
    channel_send_held(t, now);
    if (t->channel == CHANNEL_OK)
    {
        wrtc_log(WRTC_LOG_INFO, "direct", "%p (server, session %u): channel resumed (%u message(s) resent)", (void*)t, t->id, t->ret_qtd);
        if (t->state == WRTC_DIRECT_CONNECTING) active_server(t, now);
        if (down) event_simple(t, WRTC_DIRECT_EV_CHANNEL, -1);
    }
    thread_mutex_unlock_inline(&t->lock);
    wrtc_engine_schedule(&t->peer);
    wrtc_engine_release(&t->peer);
}

/* ------------------------------------------------------------------ abertura (cliente) */

static void send_opening(WrtcDirect* d, uint64_t now)
{
    int n;
    if (!d->has_table)
    {
        WrtcDirectHello o;
        WrtcAddress ul;
        memset(&o, 0, sizeof o);
        o.version = WRTC_DIRECT_VERSION;
        o.modes = (uint8_t)modes_accepted(d);
        o.fec = (uint8_t)d->fec_accepted;
        if (wrtc_udp_local(d->udp, &ul) == WRTC_OK) o.port_udp = ul.port;
        o.receive = d->receive;
        for (int k = 0; k < d->n_send; k++) if (request_valid(&d->do_send[k])) o.do_send[o.n_send++] = d->do_send[k];
        n = wrtc_dmsg_hello(&o, d->msg, sizeof d->msg);
    }
    else n = wrtc_dmsg_resume(d->id, d->secret, d->received, d->msg, sizeof d->msg);
    if (n > 0) channel_write(d, d->msg, (size_t)n, now);
}

static void apply_session(WrtcDirect* d, const WrtcDirectSessionMsg* m, uint64_t now)
{
    int mode = m->mode;
    if ((mode & (mode - 1)) || !(mode & modes_accepted(d)))
    {
        send_end(d, WRTC_DIRECT_END_NO_MODE, now);
        channel_close_socket(d);
        failed(d, "protection mode not accepted by the client", WRTC_DIRECT_END_NO_MODE);
        return;
    }
    d->mode = mode;
    d->id = m->id;
    memcpy(d->secret, m->secret, 16);
    d->fec_max = level_de(d->fec_accepted);
    d->n_flows = m->n_flows;
    memcpy(d->flows, m->flows, sizeof(WrtcDirectFlow) * (size_t)m->n_flows);
    d->destination = d->server_end;
    d->destination.port = m->port_udp;
    d->has_destination = m->port_udp != 0;
    d->udp_other = d->destination;
    if (d->has_fixed) { d->destination = d->destination_fixed; d->has_destination = 1; }
    if (create_media(d, m->client_key, m->client_salt, m->server_key, m->server_salt, now) != WRTC_OK)
    {
        send_end(d, WRTC_DIRECT_END_PROTOCOL, now);
        channel_close_socket(d);
        failed(d, "invalid table or protection", WRTC_DIRECT_END_PROTOCOL);
        return;
    }
    uint8_t b[8];
    int n = wrtc_dmsg_ready(b, sizeof b);
    int ger = d->channel_ger;
    if (n <= 0 || channel_write(d, b, (size_t)n, now) != WRTC_OK || ger != d->channel_ger) return;
    d->channel = CHANNEL_OK;
    d->wait_ms = RESUME_MIN_MS;
    event_simple(d, WRTC_DIRECT_EV_FLOWS, -1);
    change_state(d, WRTC_DIRECT_ACTIVE);
    channel_send_held(d, now);
}

static void channel_connect(WrtcDirect* d, uint64_t now)
{
    int error = 0;
    d->channel_since = now;
    d->tcp = wrtc_tcp_connect_init(&d->server_end, &error);
    if (!d->tcp) { channel_dropped(d, now, "TCP connection"); return; }
    d->channel = CHANNEL_CONNECTING;
}

static void channel_connected(WrtcDirect* d, uint64_t now)
{
    d->tcp_read = 1;
    register_sockets(d);
    d->channel_since = d->channel_rx = now;
    if (d->use_tls)
    {
        d->tls = wrtc_tls_client(d->fingerprint);
        if (!d->tls) { channel_dropped(d, now, "TLS"); return; }
        d->channel = CHANNEL_TLS;
        if (tls_drain(d) != WRTC_OK || channel_flush(d) != WRTC_OK) channel_dropped(d, now, "channel write");
    }
    else
    {
        d->channel = CHANNEL_EXCHANGE;
        send_opening(d, now);
    }
}

/* ------------------------------------------------------------------ canal: mensagens */

static void remote_end(WrtcDirect* d, int reason)
{
    if (d->state == WRTC_DIRECT_CLOSED || d->state == WRTC_DIRECT_FAILED) return;
    channel_close_socket(d);
    d->no_channel_since = 0;
    d->reason = reason;
    change_state(d, d->has_table ? WRTC_DIRECT_CLOSED : WRTC_DIRECT_FAILED);
}

static void message(WrtcDirect* d, uint8_t type, const uint8_t* body, size_t nc, uint64_t now)
{
    if (d->provisional)
    {
        if (type == WRTC_DMSG_HELLO)
        {
            WrtcDirectHello o;
            if (wrtc_dmsg_read_hello(body, nc, &o) != WRTC_OK) { drop(d, now, WRTC_DIRECT_END_PROTOCOL); return; }
            accept_ola(d, &o, now);
        }
        else if (type == WRTC_DMSG_RESUME)
        {
            uint32_t id, rec;
            uint8_t seg[16];
            if (wrtc_dmsg_read_resume(body, nc, &id, seg, &rec) != WRTC_OK) { drop(d, now, WRTC_DIRECT_END_PROTOCOL); return; }
            adopt(d, id, seg, rec, now);
        }
        else drop(d, now, WRTC_DIRECT_END_PROTOCOL);
        return;
    }
    if (type == WRTC_DMSG_END)
    {
        uint8_t mo = 0;
        wrtc_dmsg_read_end(body, nc, &mo);
        remote_end(d, mo);
        return;
    }
    if (d->client && d->channel == CHANNEL_EXCHANGE)
    {
        if (!d->has_table && type == WRTC_DMSG_SESSION)
        {
            WrtcDirectSessionMsg m;
            int r = wrtc_dmsg_read_session(body, nc, &m);
            if (r == WRTC_OK) apply_session(d, &m, now);
            else { send_end(d, WRTC_DIRECT_END_PROTOCOL, now); channel_close_socket(d); failed(d, "malformed SESSION", WRTC_DIRECT_END_PROTOCOL); }
            memset(&m, 0, sizeof m);
            return;
        }
        if (d->has_table && type == WRTC_DMSG_CONFIRM)
        {
            uint32_t k;
            if (wrtc_dmsg_read_confirm(body, nc, &k) != WRTC_OK) { channel_dropped(d, now, "malformed CONFIRM"); return; }
            d->channel = CHANNEL_OK;
            d->no_channel_since = 0;
            d->wait_ms = RESUME_MIN_MS;
            d->resumptions++;
            confirm_held(d, k);
            d->env_ret = 0;
            wrtc_log(WRTC_LOG_INFO, "direct", "%p (client, session %u): channel resumed (%u message(s) resent)", (void*)d, d->id, d->ret_qtd);
            channel_send_held(d, now);
            if (d->channel == CHANNEL_OK) event_simple(d, WRTC_DIRECT_EV_CHANNEL, -1);
            return;
        }
        channel_dropped(d, now, "out-of-order message during opening");
        return;
    }
    if (d->channel != CHANNEL_OK) return;
    switch (type)
    {
        case WRTC_DMSG_MESSAGE:
        {
            d->received++;
            d->msgs_rec++;
            if (!d->confirm_em) d->confirm_em = now + CONFIRM_US;
            WrtcDirectEvent e;
            event_empty(d, &e, WRTC_DIRECT_EV_MESSAGE);
            e.data = body;
            e.n = nc;
            event(d, &e);
            break;
        }
        case WRTC_DMSG_CONFIRM:
        {
            uint32_t k;
            if (wrtc_dmsg_read_confirm(body, nc, &k) == WRTC_OK) confirm_held(d, k);
            break;
        }
        case WRTC_DMSG_READY:
            if (!d->client) active_server(d, now);
            break;
        default:
            wrtc_log(WRTC_LOG_WARNING, "direct", "%p (%s): unexpected message %u on the channel", (void*)d, role(d), type);
            break;
    }
}

static void le_messages(WrtcDirect* d, uint64_t now)
{
    size_t pos = 0;
    int ger = d->channel_ger;
    while (pos < d->n_ent)
    {
        uint8_t type;
        const uint8_t* body;
        size_t nc;
        int k = wrtc_dmsg_next(d->ent + pos, d->n_ent - pos, &type, &body, &nc);
        if (k == 0) break;
        if (k < 0) { channel_dropped(d, now, "malformed message"); return; }
        message(d, type, body, nc, now);
        if (ger != d->channel_ger) return;                      /* o canal mudou: o resto e de outro canal */
        pos += (size_t)k;
    }
    if (pos) { memmove(d->ent, d->ent + pos, d->n_ent - pos); d->n_ent -= pos; }
}

static int put_in(WrtcDirect* d, const uint8_t* p, size_t n)
{
    if (d->n_ent + n > ENT_CAP) return WRTC_ERROR_SHORT;
    memcpy(d->ent + d->n_ent, p, n);
    d->n_ent += n;
    return WRTC_OK;
}

static void channel_bytes(WrtcDirect* d, const uint8_t* p, size_t n, uint64_t now)
{
    if (d->channel != CHANNEL_TLS && d->channel != CHANNEL_EXCHANGE && d->channel != CHANNEL_OK) return;
    d->channel_rx = now;
    int ger = d->channel_ger;
    if (!d->tls)
    {
        if (put_in(d, p, n) != WRTC_OK) { channel_dropped(d, now, "message too large"); return; }
        le_messages(d, now);
        return;
    }
    if (wrtc_tls_feed(d->tls, p, n) != WRTC_OK)
    {
        char because[160];
        snprintf(because, sizeof because, "TLS: %s", wrtc_tls_reason(d->tls));
        tls_drain(d);
        channel_flush(d);                                  /* o alerta vai para o outro lado */
        channel_dropped(d, now, because);
        return;
    }
    if (tls_drain(d) != WRTC_OK || channel_flush(d) != WRTC_OK) { channel_dropped(d, now, "channel write"); return; }
    if (d->channel == CHANNEL_TLS && wrtc_tls_state(d->tls) == WRTC_TLS_READY)
    {
        d->channel = CHANNEL_EXCHANGE;
        if (d->client) send_opening(d, now);
        if (ger != d->channel_ger) return;
    }
    for (;;)
    {
        int k = wrtc_tls_read(d->tls, d->msg, sizeof d->msg);
        if (k == 0) break;
        if (k < 0) { channel_dropped(d, now, k == WRTC_ERROR_CLOSED ? "close_notify" : "TLS read"); return; }
        if (put_in(d, d->msg, (size_t)k) != WRTC_OK) { channel_dropped(d, now, "message too large"); return; }
        le_messages(d, now);
        if (ger != d->channel_ger || !d->tls) return;
    }
    if (tls_drain(d) != WRTC_OK || channel_flush(d) != WRTC_OK) channel_dropped(d, now, "channel write");
}

static void channel_dropped(WrtcDirect* d, uint64_t now, const char* because)
{
    int was_ok = d->channel == CHANNEL_OK;
    channel_close_socket(d);
    if (d->provisional) { d->discarded = 1; try_discard(d); return; }
    if (d->state == WRTC_DIRECT_CLOSED || d->state == WRTC_DIRECT_FAILED) return;
    if (!d->has_table) { failed(d, because, -1); return; }
    if (was_ok)
    {
        wrtc_log(WRTC_LOG_WARNING, "direct", "%p (%s, session %u): control channel lost (%s); media continues", (void*)d, role(d), d->id, because);
        d->no_channel_since = now;
        event_simple(d, WRTC_DIRECT_EV_CHANNEL, -1);
    }
    if (d->client)
    {
        d->next_attempt = now + (uint64_t)d->wait_ms * 1000u;
        d->wait_ms = d->wait_ms * 2 > RESUME_MAX_MS ? RESUME_MAX_MS : d->wait_ms * 2;
    }
}

static void channel_tick(WrtcDirect* d, uint64_t now)
{
    if (d->state == WRTC_DIRECT_CLOSED || d->state == WRTC_DIRECT_FAILED || d->discarded) return;
    switch (d->channel)
    {
        case CHANNEL_CONNECTING:
        {
            int r = wrtc_tcp_connected(d->tcp, 0);
            if (r > 0) channel_connected(d, now);
            else if (r < 0) channel_dropped(d, now, "TCP connection refused");
            else if (now - d->channel_since >= CONNECT_US) channel_dropped(d, now, "TCP connection timeout");
            break;
        }
        case CHANNEL_TLS:
        case CHANNEL_EXCHANGE:
            if (now - d->channel_since >= (d->provisional ? PROVISIONAL_US : EXCHANGE_US)) channel_dropped(d, now, "channel opening timeout");
            break;
        case CHANNEL_OK:
            if (now - d->channel_rx >= (d->client ? MUTED_CLIENT_US : MUTED_SERVER_US)) { channel_dropped(d, now, "silent channel"); break; }
            if ((d->confirm_em && now >= d->confirm_em) || now - d->channel_tx >= HEARTBEAT_US) send_confirm(d, now);
            if (d->n_leave && channel_flush(d) != WRTC_OK) channel_dropped(d, now, "channel write");
            break;
        default:
            if (d->client && d->has_table && d->next_attempt && now >= d->next_attempt)
            {
                d->next_attempt = 0;
                channel_connect(d, now);
            }
            break;
    }
    if (d->no_channel_since && d->resume_us != UINT64_MAX && now - d->no_channel_since >= d->resume_us
        && d->state != WRTC_DIRECT_CLOSED && d->state != WRTC_DIRECT_FAILED)
    {
        wrtc_log(WRTC_LOG_WARNING, "direct", "%p (%s, session %u): no control channel for %llu s: closed", (void*)d, role(d), d->id,
                 (unsigned long long)(d->resume_us / 1000000u));
        send_bye(d);
        channel_close_socket(d);
        d->no_channel_since = 0;
        d->reason = -1;
        change_state(d, WRTC_DIRECT_CLOSED);
    }
}

/* ------------------------------------------------------------------ a volta da sessao */

static uint64_t deadline(WrtcDirect* d, uint64_t now)
{
    uint64_t p = UINT64_MAX, x;
#define MIN_(v) do { x = (v); if (x < p) p = x; } while (0)
    if (media_alive(d))
    {
        if (d->pacer) MIN_(wrtc_pacer_deadline(d->pacer, now));
        for (int i = 0; i < d->n_flows; i++) if (d->fx[i].rec) MIN_(wrtc_receiver_deadline(d->fx[i].rec, now));
        if (d->twcc) MIN_(wrtc_twcc_receiver_deadline(d->twcc, now));
        MIN_(d->next_rtcp);
        if (d->state == WRTC_DIRECT_ACTIVE) MIN_(d->last_rx + d->no_traffic_us);
    }
    if (d->state != WRTC_DIRECT_CLOSED && d->state != WRTC_DIRECT_FAILED && !d->discarded)
    {
        switch (d->channel)
        {
            case CHANNEL_CONNECTING: MIN_(now + 10000); break;
            case CHANNEL_TLS:
            case CHANNEL_EXCHANGE: MIN_(d->channel_since + (d->provisional ? PROVISIONAL_US : EXCHANGE_US)); break;
            case CHANNEL_OK:
                MIN_(d->channel_tx + HEARTBEAT_US);
                MIN_(d->channel_rx + (d->client ? MUTED_CLIENT_US : MUTED_SERVER_US));
                if (d->confirm_em) MIN_(d->confirm_em);
                if (d->n_leave) MIN_(now + 5000);
                break;
            default:
                if (d->next_attempt) MIN_(d->next_attempt);
                break;
        }
        if (d->no_channel_since && d->resume_us != UINT64_MAX) MIN_(d->no_channel_since + d->resume_us);
    }
    if (d->n_pend || (d->discarded && !d->discard_posted)) MIN_(now + 5000);
#undef MIN_
    return p;
}

/* Sonda de banda depois de uma queda grande (wrtc_control_probe): uns pacotes recentes de video de
 * novo pelo RTX, de uma vez (fora do ritmo e do FEC): o espaco entre as chegadas mostra se o caminho
 * ja voltou. */
#define PROBE_PACKETS 4
static void probe(WrtcDirect* d, uint64_t now)
{
    if (!d->control || !d->prot || !wrtc_control_probe(d->control, now)) return;
    for (int i = 0; i < d->n_flows; i++)
    {
        Flow* x = &d->fx[i];
        if (!x->sender || d->flows[i].type != WRTC_DIRECT_VIDEO || !d->flows[i].ssrc_rtx) continue;
        for (int k = 0; k < PROBE_PACKETS; k++)
        {
            int n = wrtc_sender_probe(x->sender, d->buf, sizeof d->buf - WRTC_PROTECTION_OVERHEAD_MAX);
            if (n <= 0) return;
            if (wrtc_control_send_probe(d->control, d->buf, (size_t)n, now) < 0) return;
            int m = wrtc_protection_rtp(d->prot, d->buf, (size_t)n, sizeof d->buf);
            if (m > 0) send_udp(d, d->buf, (size_t)m);
        }
        return;
    }
}

static void run_loop(WrtcDirect* d, uint64_t now)
{
    channel_tick(d, now);
    if (media_alive(d))
    {
        media(d, now);
        outputs(d, now);
        probe(d, now);
        traffic(d, now);
    }
    try_discard(d);
}

static void post_deadline(WrtcDirect* d, uint64_t now)
{
    uint64_t p = deadline(d, now);
    if (p == d->deadline_posted) return;
    d->deadline_posted = p;
    wrtc_engine_deadline(&d->peer, p);
}

static void op_task(WrtcEnginePeer* pt)
{
    WrtcDirect* d = from_peer(pt);
    WrtcDatagrama* g;
    thread_mutex_lock_inline(&d->lock);
    if (d->closing)
    {
        wrtc_engine_drain(&d->peer);
        thread_mutex_unlock_inline(&d->lock);
        return;
    }
    uint64_t now = wrtc_now_us();
    if (d->n_pend) resend_pending(d);
    while (ring_queue_pop_mc_(&d->peer.input, d->peer.input_buf, &g, (int)sizeof g))
    {
        switch (g->type)
        {
            case WRTC_DG_UDP: input_udp(d, g, now); break;
            case WRTC_DG_TCP: if (g->base == 0) channel_bytes(d, g->d, g->n, now); break;
            case WRTC_DG_TCP_END:
                if (g->base == 0 && (d->channel == CHANNEL_TLS || d->channel == CHANNEL_EXCHANGE || d->channel == CHANNEL_OK)) channel_dropped(d, now, "TCP closed");
                break;
            case WRTC_DG_TCP_NEW:
            {
                WrtcTcp* t;
                memcpy(&t, g->d, sizeof t);
                wrtc_tcp_close(t);
                break;
            }
            default: break;
        }
        wrtc_engine_give_back(d->peer.m, g);
    }
    run_loop(d, now);
    post_deadline(d, now);
    thread_mutex_unlock_inline(&d->lock);
}

static void close_session(WrtcDirect* d);

static void op_deliver(WrtcEnginePeer* p, void* ev)
{
    WrtcDirect* d = from_peer(p);
    Pending* e = (Pending*)ev;
    if (e->internal == INTERNAL_DROP) { close_session(d); return; }
    if (d->callback) d->callback(d, &e->e, d->user);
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
    WrtcDirect* d = from_peer(p);
    WrtcDirectServer* s = d->srv;
    wrtc_engine_peer_finish(&d->peer);
    thread_mutex_destroy_inline(&d->lock);
    wrtc_free(d->ent);
    if (d->leave) wrtc_free(d->leave);
    if (d->ret) wrtc_free(d->ret);
    if (d->obj) wrtc_free(d->obj);
    wrtc_free(d);
    wrtc_counter_remove(&g_sessions);
    if (s) wrtc_engine_release(&s->peer);
}

static void op_close(WrtcEnginePeer* p) { close_session(from_peer(p)); }

static const WrtcEngineOps OPS = { op_task, op_deliver, op_drop, op_free, op_alive, op_close };

/* ------------------------------------------------------------------ criacao e fim da sessao */

static WrtcDirect* session_alloc(WrtcEngine* m, const WrtcDirectConfig* cfg)
{
    WrtcDirect* d = (WrtcDirect*)wrtc_alloc_zero(sizeof *d);
    if (!d) return NULL;
    wrtc_counter_add(&g_sessions);
    int ok = wrtc_engine_peer_init(&d->peer, m, &OPS) == WRTC_OK;
    thread_mutex_init_inline(&d->lock);
    d->ent = (uint8_t*)wrtc_alloc(ENT_CAP);
    if (!ok || !d->ent) { op_free(&d->peer); return NULL; }
    d->callback = cfg->callback;
    d->user = cfg->user;
    d->modes = cfg->modes;
    d->fec_accepted = cfg->fec & (WRTC_DIRECT_FEC_ROWS | WRTC_DIRECT_FEC_2D);
    d->fec_fixed = cfg->fec_fixed;
    d->n_send = cfg->n_send > WRTC_DIRECT_MAX_FLOWS ? WRTC_DIRECT_MAX_FLOWS : cfg->n_send;
    if (d->n_send > 0) memcpy(d->do_send, cfg->do_send, sizeof(WrtcDirectRequest) * (size_t)d->n_send);
    else d->n_send = 0;
    d->receive = cfg->receive;
    d->rate_initial = cfg->rate_initial;
    d->rate_min = cfg->rate_min;
    d->rate_max = cfg->rate_max;
    d->no_traffic_us = (uint64_t)(cfg->no_traffic_ms ? cfg->no_traffic_ms : 3000u) * 1000u;
    d->resume_us = cfg->resume_ms == UINT32_MAX ? UINT64_MAX : (uint64_t)(cfg->resume_ms ? cfg->resume_ms : 120000u) * 1000u;
    d->object_max = cfg->object_max ? cfg->object_max : (1u << 20);
    d->deadline_posted = UINT64_MAX;
    d->wait_ms = RESUME_MIN_MS;
    d->state = WRTC_DIRECT_CONNECTING;
    for (int k = 0; k < WRTC_DIRECT_MAX_FLOWS; k++) d->my[k] = -1;
    uint8_t rnd[8];
    wrtc_random(rnd, sizeof rnd);
    for (int i = 0; i < 8; i++) snprintf(d->cname + 2 * i, 3, "%02x", rnd[i]);
    return d;
}

static void destroy_layers(WrtcDirect* d)
{
    for (int i = 0; i < WRTC_DIRECT_MAX_FLOWS; i++)
    {
        Flow* x = &d->fx[i];
        wrtc_sender_destroy(x->sender);
        wrtc_receiver_destroy(x->rec);
        wrtc_fec_generator_destroy(x->fec_g);
        wrtc_fec_receiver_destroy(x->fec_r);
        memset(x, 0, sizeof *x);
    }
    wrtc_twcc_receiver_destroy(d->twcc);
    wrtc_control_destroy(d->control);
    wrtc_pacer_destroy(d->pacer);
    wrtc_protection_destroy(d->prot);
    d->twcc = NULL; d->control = NULL; d->pacer = NULL; d->prot = NULL;
    if (d->udp) wrtc_udp_close(d->udp);
    if (d->tcp) wrtc_tcp_close(d->tcp);
    wrtc_tls_destroy(d->tls);
    d->udp = NULL; d->tcp = NULL; d->tls = NULL;
    d->peer.n_socks = d->peer.n_tcp = 0;
    for (int i = 0; i < d->n_pend; i++) if (d->pend[i].mem) wrtc_free(d->pend[i].mem);
    d->n_pend = 0;
    memset(d->secret, 0, sizeof d->secret);
}

static void close_session(WrtcDirect* d)
{
    if (!d) return;
    thread_mutex_lock_inline(&d->lock);
    if (d->closing) { thread_mutex_unlock_inline(&d->lock); return; }
    uint64_t now = wrtc_now_us();
    if (media_alive(d)) send_bye(d);
    if (d->channel == CHANNEL_OK) send_end(d, WRTC_DIRECT_END_NORMAL, now);
    d->closing = 1;
    d->state = WRTC_DIRECT_CLOSED;
    atomic_u32_set_inline(&d->alive, 0);
    thread_mutex_unlock_inline(&d->lock);
    if (d->srv)
    {
        WrtcDirectServer* s = d->srv;
        thread_mutex_lock_inline(&s->lock);
        for (WrtcDirect** q = &s->sessions; *q; q = &(*q)->next_srv) if (*q == d) { *q = d->next_srv; break; }
        thread_mutex_unlock_inline(&s->lock);
    }
    wrtc_engine_remove(d->peer.m, &d->peer);
    wrtc_engine_wait_task(&d->peer);
    thread_mutex_lock_inline(&d->lock);
    wrtc_engine_drain(&d->peer);
    destroy_layers(d);
    thread_mutex_unlock_inline(&d->lock);
    wrtc_engine_release(&d->peer);                              /* a referencia da aplicacao (ou do servidor, na provisoria) */
}

void wrtc_direct_close(WrtcDirect* d) { close_session(d); }

WrtcDirect* wrtc_direct_connect(WrtcEngine* m, const WrtcAddress* server, const WrtcDirectConfig* cfg)
{
    if (!m || !server || !cfg || !server->family || !server->port || cfg->n_send < 0 || (cfg->n_send && !cfg->do_send)) return NULL;
    WrtcDirect* d = session_alloc(m, cfg);
    if (!d) return NULL;
    d->client = 1;
    d->server_end = *server;
    if (cfg->fingerprint_server && cfg->fingerprint_server[0])
    {
        snprintf(d->fingerprint, sizeof d->fingerprint, "%s", cfg->fingerprint_server);
        d->use_tls = 1;
    }
    WrtcAddress local;
    memset(&local, 0, sizeof local);
    local.family = server->family;
    if (open_udp(d, &local) != WRTC_OK) { op_free(&d->peer); return NULL; }
    d->peer.socks[0] = d->udp;                               /* o conjunto do registro (antes do wrtc_engine_register) */
    d->peer.n_socks = 1;
    atomic_u32_set_inline(&d->alive, 1);
    wrtc_engine_register(m, &d->peer);
    thread_mutex_lock_inline(&d->lock);
    channel_connect(d, wrtc_now_us());
    thread_mutex_unlock_inline(&d->lock);
    wrtc_engine_schedule(&d->peer);
    return d;
}

/* ------------------------------------------------------------------ servidor */

static void create_provisional(WrtcDirectServer* s, WrtcTcp* tcp, uint64_t now)
{
    WrtcDirect* d = session_alloc(s->peer.m, &s->cfg);
    if (!d) { wrtc_tcp_close(tcp); return; }
    d->srv = s;
    wrtc_engine_take(&s->peer);
    d->provisional = 1;
    d->use_tls = s->tls;
    if (s->tls)
    {
        d->tls = wrtc_tls_server(s->cert);
        if (!d->tls) { wrtc_tcp_close(tcp); op_free(&d->peer); return; }
    }
    d->tcp = tcp;
    d->tcp_read = 1;
    d->peer.tcp[0] = tcp;                                    /* o conjunto do registro (antes do wrtc_engine_register) */
    d->peer.n_tcp = 1;
    d->channel = s->tls ? CHANNEL_TLS : CHANNEL_EXCHANGE;
    d->channel_since = d->channel_rx = d->channel_tx = now;
    atomic_u32_set_inline(&d->alive, 1);
    thread_mutex_lock_inline(&s->lock);
    d->next_srv = s->sessions;
    s->sessions = d;
    thread_mutex_unlock_inline(&s->lock);
    wrtc_engine_register(s->peer.m, &d->peer);
    wrtc_engine_schedule(&d->peer);
}

static void srv_task(WrtcEnginePeer* p)
{
    WrtcDirectServer* s = server_from_peer(p);
    WrtcDatagrama* g;
    thread_mutex_lock_inline(&s->lock);
    int closed = s->closed;
    thread_mutex_unlock_inline(&s->lock);
    if (closed) { wrtc_engine_drain(&s->peer); return; }
    uint64_t now = wrtc_now_us();
    while (ring_queue_pop_mc_(&s->peer.input, s->peer.input_buf, &g, (int)sizeof g))
    {
        if (g->type == WRTC_DG_TCP_NEW)
        {
            WrtcTcp* t;
            memcpy(&t, g->d, sizeof t);
            create_provisional(s, t, now);
        }
        wrtc_engine_give_back(s->peer.m, g);
    }
}

static void srv_deliver(WrtcEnginePeer* p, void* ev) { (void)p; (void)ev; }
static void srv_drop(WrtcEnginePeer* p, void* ev) { (void)p; wrtc_free(ev); }
static int  srv_alive(WrtcEnginePeer* p) { return (int)atomic_u32_get_inline(&server_from_peer(p)->alive); }

static void srv_free(WrtcEnginePeer* p)
{
    WrtcDirectServer* s = server_from_peer(p);
    wrtc_engine_peer_finish(&s->peer);
    thread_mutex_destroy_inline(&s->lock);
    if (s->listener) wrtc_tcp_close(s->listener);
    wrtc_certificate_destroy(s->cert);
    wrtc_free(s);
    wrtc_counter_remove(&g_servers);
}

static void srv_close(WrtcEnginePeer* p) { wrtc_direct_server_close(server_from_peer(p)); }

static const WrtcEngineOps OPS_SRV = { srv_task, srv_deliver, srv_drop, srv_free, srv_alive, srv_close };

WrtcDirectServer* wrtc_direct_server_create(WrtcEngine* m, const WrtcAddress* listener, int tls, const WrtcDirectConfig* cfg)
{
    if (!m || !listener || !cfg || cfg->n_send < 0 || cfg->n_send > WRTC_DIRECT_MAX_FLOWS || (cfg->n_send && !cfg->do_send)) return NULL;
    WrtcDirectServer* s = (WrtcDirectServer*)wrtc_alloc_zero(sizeof *s);
    if (!s) return NULL;
    wrtc_counter_add(&g_servers);
    int ok = wrtc_engine_peer_init(&s->peer, m, &OPS_SRV) == WRTC_OK;
    thread_mutex_init_inline(&s->lock);
    s->cfg = *cfg;
    if (cfg->n_send) memcpy(s->do_send, cfg->do_send, sizeof(WrtcDirectRequest) * (size_t)cfg->n_send);
    s->cfg.do_send = s->do_send;
    s->cfg.fingerprint_server = NULL;
    s->tls = tls != 0;
    if (s->tls) s->cert = wrtc_certificate_generate();
    int error = 0;
    s->listener = ok && (!s->tls || s->cert) ? wrtc_tcp_listen(listener, 64, &error) : NULL;
    if (!s->listener || wrtc_tcp_local(s->listener, &s->local) != WRTC_OK)
    {
        if (ok) srv_free(&s->peer);
        else { thread_mutex_destroy_inline(&s->lock); if (s->listener) wrtc_tcp_close(s->listener); wrtc_certificate_destroy(s->cert); wrtc_free(s); wrtc_counter_remove(&g_servers); }
        return NULL;
    }
    s->peer.tcp[0] = s->listener;
    s->peer.tcp_listen[0] = 1;
    s->peer.n_tcp = 1;
    atomic_u32_set_inline(&s->alive, 1);
    if (wrtc_log_active(WRTC_LOG_INFO))
    {
        char t[WRTC_ADDRESS_TEXT_MAX] = "?";
        wrtc_address_text(&s->local, t, sizeof t);
        wrtc_log(WRTC_LOG_INFO, "direct", "server %p listening on %s (%s)", (void*)s, t, s->tls ? "TLS 1.3" : "plain TCP");
    }
    wrtc_engine_register(m, &s->peer);
    return s;
}

void wrtc_direct_server_close(WrtcDirectServer* s)
{
    if (!s) return;
    thread_mutex_lock_inline(&s->lock);
    if (s->closed) { thread_mutex_unlock_inline(&s->lock); return; }
    s->closed = 1;
    atomic_u32_set_inline(&s->alive, 0);
    thread_mutex_unlock_inline(&s->lock);
    wrtc_engine_remove(s->peer.m, &s->peer);
    wrtc_engine_wait_task(&s->peer);
    wrtc_engine_drain(&s->peer);
    thread_mutex_lock_inline(&s->lock);
    if (s->listener) wrtc_tcp_close(s->listener);
    s->listener = NULL;
    s->peer.n_tcp = 0;
    thread_mutex_unlock_inline(&s->lock);
    wrtc_engine_release(&s->peer);                              /* as sessoes seguram o resto */
}

int wrtc_direct_server_local(const WrtcDirectServer* s, WrtcAddress* local)
{
    if (!s || !local) return WRTC_ERROR_ARGUMENT;
    *local = s->local;
    return WRTC_OK;
}

const char* wrtc_direct_server_fingerprint(const WrtcDirectServer* s)
{
    return s && s->cert ? wrtc_certificate_fingerprint(s->cert) : NULL;
}

/* ------------------------------------------------------------------ API da sessao */

#define ENTRA(d) do { if (!(d)) return WRTC_ERROR_ARGUMENT; thread_mutex_lock_inline(&(d)->lock); \
                      if ((d)->closing) { thread_mutex_unlock_inline(&(d)->lock); return WRTC_ERROR_STATE; } } while (0)
#define LEAVE(d, r) do { int r_ = (r); thread_mutex_unlock_inline(&(d)->lock); return r_; } while (0)

static int can_send(const WrtcDirect* d)
{
    return d->has_table && (d->state == WRTC_DIRECT_ACTIVE || d->state == WRTC_DIRECT_NO_TRAFFIC);
}

int wrtc_direct_flows(WrtcDirect* d, WrtcDirectFlow* v, int max)
{
    if (!v || max < 0) return WRTC_ERROR_ARGUMENT;
    ENTRA(d);
    int n = d->has_table ? (d->n_flows < max ? d->n_flows : max) : 0;
    if (n) memcpy(v, d->flows, sizeof(WrtcDirectFlow) * (size_t)n);
    LEAVE(d, n);
}

int wrtc_direct_my_flow(WrtcDirect* d, int k)
{
    ENTRA(d);
    int r = d->has_table && k >= 0 && k < d->n_send ? d->my[k] : -1;
    LEAVE(d, r);
}

int wrtc_direct_send_frame(WrtcDirect* d, int flow, const uint8_t* q, size_t n, int input_avcc, uint64_t capture_us)
{
    if (!q || !n || flow < 0 || flow >= WRTC_DIRECT_MAX_FLOWS) return WRTC_ERROR_ARGUMENT;
    ENTRA(d);
    if (!can_send(d) || flow >= d->n_flows || !d->fx[flow].sender) LEAVE(d, WRTC_ERROR_STATE);
    if (d->flows[flow].type == WRTC_DIRECT_OBJECT) LEAVE(d, WRTC_ERROR_ARGUMENT);       /* objeto: wrtc_direct_send_object */
    int r = wrtc_sender_frame(d->fx[flow].sender, d->pacer, q, n, input_avcc, capture_us, wrtc_now_us());
    if (r >= 0) d->fx[flow].frames_env++;
    thread_mutex_unlock_inline(&d->lock);
    wrtc_engine_schedule(&d->peer);
    return r < 0 ? r : WRTC_OK;
}

int wrtc_direct_send_object(WrtcDirect* d, int flow, uint8_t type, uint64_t capture_frame_us, const void* data, size_t n)
{
    if ((!data && n) || flow < 0 || flow >= WRTC_DIRECT_MAX_FLOWS) return WRTC_ERROR_ARGUMENT;
    ENTRA(d);
    if (!can_send(d) || flow >= d->n_flows || !d->fx[flow].sender) LEAVE(d, WRTC_ERROR_STATE);
    const WrtcDirectFlow* f = &d->flows[flow];
    if (f->type != WRTC_DIRECT_OBJECT) LEAVE(d, WRTC_ERROR_ARGUMENT);
    if (n > d->object_max) LEAVE(d, WRTC_ERROR_SUPPORT);
    size_t needs = n + WRTC_OBJECT_HEADER;
    if (needs > d->cap_obj)
    {
        uint8_t* b = (uint8_t*)wrtc_realloc(d->obj, needs);
        if (!b) LEAVE(d, WRTC_ERROR_MEMORY);
        d->obj = b;
        d->cap_obj = needs;
    }
    /* ts_ref: o timestamp que o video de referencia deu (ou daria) ao quadro desse instante */
    int ref = f->reference;
    WrtcSender* clock_rate = ref < d->n_flows && d->fx[ref].sender ? d->fx[ref].sender : d->fx[flow].sender;
    uint32_t ts_ref = wrtc_sender_ts(clock_rate, capture_frame_us);
    int k = wrtc_object_build(type, ts_ref, data, n, d->obj, d->cap_obj);
    if (k < 0) LEAVE(d, k);
    int r = wrtc_sender_frame(d->fx[flow].sender, d->pacer, d->obj, (size_t)k, 0, capture_frame_us, wrtc_now_us());
    if (r >= 0) d->fx[flow].frames_env++;
    thread_mutex_unlock_inline(&d->lock);
    wrtc_engine_schedule(&d->peer);
    return r < 0 ? r : WRTC_OK;
}

int wrtc_direct_rtp_ts(WrtcDirect* d, int flow, uint64_t capture_us, uint32_t* ts)
{
    if (!ts || flow < 0 || flow >= WRTC_DIRECT_MAX_FLOWS) return WRTC_ERROR_ARGUMENT;
    ENTRA(d);
    if (!d->has_table || flow >= d->n_flows || !d->fx[flow].sender) LEAVE(d, WRTC_ERROR_STATE);
    *ts = wrtc_sender_ts(d->fx[flow].sender, capture_us);
    LEAVE(d, WRTC_OK);
}

int wrtc_direct_message(WrtcDirect* d, const void* data, size_t n)
{
    if (!data && n) return WRTC_ERROR_ARGUMENT;
    if (n > WRTC_DIRECT_BODY_MAX) return WRTC_ERROR_SUPPORT;
    ENTRA(d);
    if (d->state == WRTC_DIRECT_CLOSED || d->state == WRTC_DIRECT_FAILED) LEAVE(d, WRTC_ERROR_STATE);
    size_t tam = WRTC_DIRECT_HEADER + n;
    if (d->n_ret + tam > RET_MAX) LEAVE(d, WRTC_ERROR_SHORT);    /* o outro lado nao confirma: fila cheia */
    if (d->n_ret + tam > d->cap_ret)
    {
        size_t cap = d->cap_ret ? d->cap_ret : 16384;
        while (cap < d->n_ret + tam) cap *= 2;
        uint8_t* b = (uint8_t*)wrtc_realloc(d->ret, cap);
        if (!b) LEAVE(d, WRTC_ERROR_MEMORY);
        d->ret = b;
        d->cap_ret = cap;
    }
    int k = wrtc_dmsg_message(data, n, d->ret + d->n_ret, d->cap_ret - d->n_ret);
    if (k < 0) LEAVE(d, k);
    d->n_ret += (size_t)k;
    d->ret_qtd++;
    d->msgs_env++;
    channel_send_held(d, wrtc_now_us());
    thread_mutex_unlock_inline(&d->lock);
    wrtc_engine_schedule(&d->peer);
    return WRTC_OK;
}

int wrtc_direct_stats(WrtcDirect* d, WrtcDirectStats* s)
{
    if (!s) return WRTC_ERROR_ARGUMENT;
    ENTRA(d);
    memset(s, 0, sizeof *s);
    s->state = d->state;
    s->id = d->has_table ? d->id : 0;
    s->mode = d->has_table ? d->mode : 0;
    s->stored = (int)d->ret_qtd;
    s->channel_ok = d->channel == CHANNEL_OK;
    s->tls = d->use_tls;
    s->resumptions = d->resumptions;
    if (d->control) s->rate_bps = wrtc_control_rate(d->control);
    if (d->pacer)
    {
        const WrtcPacerCounters* rk = wrtc_pacer_counters(d->pacer);
        s->dropped_pacer = rk->dropped;
        s->dropped_video = rk->dropped_by_class[WRTC_PACER_VIDEO];
        s->pacer_limited = rk->limited;
        s->pacer_input_bps = rk->input_bps;
    }
    if (d->control)
    {
        const WrtcControlCounters* ck = wrtc_control_counters(d->control);
        s->probes_rose = ck->probes_rose;
    }
    s->dg_env = d->dg_env;
    s->dg_rec = d->dg_rec;
    s->bytes_env = d->bytes_env;
    s->bytes_rec = d->bytes_rec;
    s->refused_count = d->refused_count;
    s->messages_env = d->msgs_env;
    s->messages_rec = d->msgs_rec;
    s->n_flows = d->has_table ? d->n_flows : 0;
    for (int i = 0; i < s->n_flows; i++)
    {
        const Flow* x = &d->fx[i];
        WrtcDirectFlowStats* e = &s->flows[i];
        e->frames_env = x->frames_env;
        e->frames_rec = x->frames_rec;
        e->nacks_rx = x->nacks_rx;
        e->plis_rx = x->plis_rx;
        e->keys_requested = x->keys_requested;
        e->recovered_fec = x->recovered_fec;
        e->fec_bad = x->fec_bad;
        e->level_fec = x->level_fec;
        if (x->sender)
        {
            const WrtcSenderCounters* k = wrtc_sender_counters(x->sender);
            e->packets_env = k->packets;
            e->resends = k->resends;
            s->probes += k->probes;
            uint32_t rtt = wrtc_sender_rtt_us(x->sender);
            if (rtt) s->rtt_us = rtt;
        }
        if (x->fec_g) e->repairs_env = wrtc_fec_generator_counters(x->fec_g)->repairs;
        if (x->rec)
        {
            const WrtcReceiverCounters* k = wrtc_receiver_counters(x->rec);
            e->packets_rec = k->packets;
            e->lost_count = k->given_up;
            e->nacks_tx = k->nacks;
            e->plis_tx = k->plis + k->firs;
        }
        if (x->fec_r) e->repairs_rec = wrtc_fec_receiver_counters(x->fec_r)->repairs;
    }
    LEAVE(d, WRTC_OK);
}

/* ------------------------------------------------------------------ diagnostico (testes) */

int wrtc_direct_diag_udp_local(WrtcDirect* d, WrtcAddress* e)
{
    if (!e) return WRTC_ERROR_ARGUMENT;
    ENTRA(d);
    if (!d->udp) LEAVE(d, WRTC_ERROR_STATE);
    LEAVE(d, wrtc_udp_local(d->udp, e));
}

int wrtc_direct_diag_udp_remote(WrtcDirect* d, WrtcAddress* e)
{
    if (!e) return WRTC_ERROR_ARGUMENT;
    ENTRA(d);
    if (!d->has_table || !d->udp_other.family) LEAVE(d, WRTC_ERROR_STATE);
    *e = d->udp_other;
    LEAVE(d, WRTC_OK);
}

int wrtc_direct_diag_fixed_destination(WrtcDirect* d, const WrtcAddress* e)
{
    if (!e) return WRTC_ERROR_ARGUMENT;
    ENTRA(d);
    d->destination_fixed = *e;
    d->has_fixed = 1;
    if (d->has_table) { d->destination = *e; d->has_destination = 1; }
    LEAVE(d, WRTC_OK);
}

int wrtc_direct_diag_kill_channel(WrtcDirect* d)
{
    ENTRA(d);
    if (d->channel == CHANNEL_NOTHING) LEAVE(d, WRTC_ERROR_STATE);
    channel_dropped(d, wrtc_now_us(), "dropped by the test");
    thread_mutex_unlock_inline(&d->lock);
    wrtc_engine_schedule(&d->peer);
    return WRTC_OK;
}
