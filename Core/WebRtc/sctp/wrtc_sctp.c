//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (sctp): associacao SCTP sobre DTLS. Ver o .h.
//
//  Organizacao:
//    envio     uma fila de mensagens (copia) por stream, e os streams com fila revezando a cada
//              mensagem -> pedacos com TSN em voo (anel indexado por TSN), com a politica de
//              confiabilidade da mensagem;
//    recepcao  TSN recebidos (cumulativo + mapa acima dele), fragmentos por stream ordenados por
//              TSN, mensagens completas esperando o SSN, e a fila de eventos;
//    saida     um pacote por chamada: primeiro os chunks de controle devidos, depois DATA
//              (retransmissao antes de dado novo) dentro das janelas.

#include "sctp/wrtc_sctp.h"
#include "base/wrtc_crc.h"
#include "crypto/wrtc_crypto.h"
#include "base/wrtc_bytes.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcSctp");

/* ------------------------------------------------------------------ constantes */

enum { CH_DATA = 0, CH_INIT = 1, CH_INIT_ACK = 2, CH_SACK = 3, CH_HB = 4, CH_HB_ACK = 5, CH_ABORT = 6,
       CH_SHUTDOWN = 7, CH_SHUTDOWN_ACK = 8, CH_ERROR = 9, CH_COOKIE_ECHO = 10, CH_COOKIE_ACK = 11,
       CH_SHUTDOWN_COMPLETE = 14, CH_RECONFIG = 130, CH_FWD_TSN = 192 };
enum { P_HB_INFO = 1, P_COOKIE = 7, P_OUT_RESET = 13, P_RESPONSE = 16, P_EXTENSIONS = 0x8008, P_FWD_TSN = 0xC000 };
#define F_E 0x01
#define F_B 0x02
#define F_U 0x04
#define CAB_COMMON   12
#define CAB_DATA    16
#define REC_WINDOW  16384u                /* TSN acima do cumulativo que cabem no mapa */
#define MAX_GAPS 64
#define MAX_DUPS    16
#define MAX_T1      8
#define COOKIE_LIFE 60000000u
#define COOKIE_TAM  (4 + 8 + 4 * 6 + 2 * 2 + 4 + WRTC_SHA1_SIZE)

static int tsn_smallest(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int tsn_smallest_equal(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
static int ssn_smallest_equal(uint16_t a, uint16_t b) { return (int16_t)(uint16_t)(a - b) <= 0; }

/* ------------------------------------------------------------------ estruturas */

typedef struct Msg
{
    struct Msg* next;
    uint8_t*    data;
    size_t      n, sent;
    uint16_t    stream, ssn;
    uint32_t    ppid;
    uint8_t     is_unordered, has_ssn, abandoned;
    int         max_rtx;
    uint64_t    expire_us;
    int         alive;                    /* pedacos com TSN ainda nao confirmados */
} Msg;

typedef struct Chunk
{
    uint32_t tsn;
    Msg*     m;
    uint32_t pos;
    uint16_t n;
    uint8_t  flags, state;               /* estado: 0 vazio, 1 em voo, 2 confirmado por lacuna, 3 abandonado */
    uint8_t  marked, rtx, faltas, fast;
    uint64_t sent_us;
} Chunk;

typedef struct Frag
{
    struct Frag* next;
    uint32_t     tsn, ppid;
    uint16_t     ssn, n;
    uint8_t      flags;
    uint8_t      d[1];
} Frag;

typedef struct Ready
{
    struct Ready* next;
    uint16_t       ssn;
    uint32_t       ppid;
    uint8_t*       data;
    size_t         n;
} Ready;

typedef struct Stream
{
    uint16_t ssn_output, ssn_input;
    size_t   pending;                   /* bytes ainda nao confirmados deste stream */
    size_t   na_queue;                     /* bytes ainda sem TSN */
    uint8_t  reset_request, reset_in_flight, closed;
    uint8_t  no_ring;                     /* tem mensagem na fila: esta no revezamento */
    int32_t  rr_next;                     /* proximo stream do anel (id) */
    struct Msg *queue, *queue_tail;          /* mensagens ainda nao cortadas inteiras */
    Frag*    frags;
    Ready*  ready;
} Stream;

typedef struct Ev
{
    WrtcSctpEv type;
    uint16_t   stream;
    uint32_t   ppid;
    uint8_t    is_unordered;
    uint8_t*   data;
    size_t     n;
} Ev;

struct WrtcSctp
{
    WrtcSctpConfig     c;
    WrtcSctpState     state;
    uint8_t            secret[32];
    uint32_t           my_tag, tag_par, my_tsn_initial;
    int                par_fwd, par_reconfig;
    uint16_t           par_streams;
    /* envio */
    int32_t            rr_tail;                   /* ultimo stream do anel (id); o seguinte dele e a vez; -1 = vazio */
    size_t             n_queue;                     /* mensagens nas filas */
    Chunk*            flight;
    uint32_t           flight_cap;
    uint32_t           next_tsn, cum_ack, early;
    size_t             em_flight, pending, rwnd_par;
    uint32_t           cwnd, ssthresh, partial;
    int                fast;
    int                ha_marked;               /* pode haver pedaco esperando retransmissao (desliga numa passada sem nenhum) */
    uint32_t           recovery;
    int                has_rtt;
    uint64_t           srtt, rttvar, rto;
    uint64_t           t3, t1, t2, t_sack, t_hb, t_reconfig, last_activity;
    int                n_t1, errors;
    int                fwd_due;
    /* recepcao */
    uint32_t           cum_rec, largest_rec;
    int                has_rec;
    uint8_t*           rec;                /* REC_JANELA bits: TSN cum_rec+1.. recebidos */
    uint32_t           dups[MAX_DUPS];
    int                n_dups, sack_due, packets_without_sack;
    size_t             used;
    uint32_t           window_announced;
    int                complete_reflected;
    /* streams */
    Stream*            st;
    uint32_t           n_st;
    /* controle a mandar */
    int                init_due, cookie_echo_due, cookie_ack_due, shutdown_due, shutdown_ack_due,
                       shutdown_complete_due, abort_due, hb_due;
    uint8_t            init_ack[256];
    size_t             n_init_ack;
    uint32_t           tag_init_ack;
    uint8_t*           cookie;
    size_t             n_cookie;
    uint32_t           ack_tag, ack_rwnd, ack_tsn, ack_flags;   /* do INIT ACK, para quando vier o COOKIE ACK */
    uint16_t           ack_mis;
    uint8_t            hb_eco[64];
    size_t             n_hb_eco;
    uint64_t           hb_nonce, hb_sent;
    int                hb_waiting;
    /* reconfiguracao (RFC 6525) */
    uint32_t           req_seq, req_par;           /* nosso proximo pedido; o proximo do outro lado */
    uint8_t*           reconfig_req;
    size_t             n_reconfig_req;
    uint16_t           req_streams[64];
    int                n_req_streams;
    int                reset_a_request;              /* ha stream com reset pedido e ainda nao mandado */
    uint8_t            reconfig_resp[16];
    int                reconfig_resp_due;
    uint32_t           resp_last_seq, resp_last_res;
    int                has_resp_last;
    uint32_t           deferred_seq, deferred_tsn;     /* pedido do outro lado esperando os dados */
    uint16_t           deferred_streams[64];
    int                n_deferred, has_deferred;
    /* eventos */
    Ev*                ev;
    int                ev_ini, ev_n, ev_cap;
    uint8_t*           ev_current;
    WrtcSctpCounters ct;
};

/* ------------------------------------------------------------------ utilitarios */

static uint64_t rto_initial(const WrtcSctp* s) { return (uint64_t)s->c.rto_initial_ms * 1000u; }
static uint32_t max_frag(const WrtcSctp* s) { return s->c.mtu - CAB_COMMON - CAB_DATA; }

static int put_event(WrtcSctp* s, WrtcSctpEv type, uint16_t stream, uint32_t ppid, int not_ord, uint8_t* data, size_t n)
{
    if (s->ev_n == s->ev_cap)
    {
        int cap = s->ev_cap ? s->ev_cap * 2 : 32;
        Ev* v = (Ev*)wrtc_alloc(sizeof(Ev) * (size_t)cap);
        if (!v) { if (data) wrtc_free(data); return WRTC_ERROR_MEMORY; }
        for (int i = 0; i < s->ev_n; i++) v[i] = s->ev[(s->ev_ini + i) % s->ev_cap];
        if (s->ev) wrtc_free(s->ev);
        s->ev = v;
        s->ev_cap = cap;
        s->ev_ini = 0;
    }
    Ev* e = &s->ev[(s->ev_ini + s->ev_n) % s->ev_cap];
    e->type = type;
    e->stream = stream;
    e->ppid = ppid;
    e->is_unordered = (uint8_t)not_ord;
    e->data = data;
    e->n = n;
    s->ev_n++;
    return WRTC_OK;
}

static Stream* stream(WrtcSctp* s, uint16_t id)
{
    if (id >= s->n_st)
    {
        uint32_t n = s->n_st ? s->n_st : 16;
        while (n <= id) n *= 2;
        if (n > 65536) n = 65536;
        Stream* v = (Stream*)wrtc_alloc_zero(sizeof(Stream) * n);
        if (!v) return NULL;
        if (s->st) { memcpy(v, s->st, sizeof(Stream) * s->n_st); wrtc_free(s->st); }
        s->st = v;
        s->n_st = n;
    }
    return &s->st[id];
}

static Chunk* chunk_at(const WrtcSctp* s, uint32_t tsn) { return &s->flight[tsn & (s->flight_cap - 1)]; }

static int grow_flight(WrtcSctp* s)
{
    uint32_t cap = s->flight_cap ? s->flight_cap * 2 : 256;
    Chunk* v = (Chunk*)wrtc_alloc_zero(sizeof(Chunk) * cap);
    if (!v) return WRTC_ERROR_MEMORY;
    for (uint32_t t = s->cum_ack + 1; tsn_smallest(t, s->next_tsn); t++) v[t & (cap - 1)] = *chunk_at(s, t);
    if (s->flight) wrtc_free(s->flight);
    s->flight = v;
    s->flight_cap = cap;
    return WRTC_OK;
}

static void free_msg(WrtcSctp* s, Msg* m)
{
    (void)s;
    if (m->data) wrtc_free(m->data);
    wrtc_free(m);
}

/* Um pedaco sai da conta (confirmado ou abandonado). */
static void chunk_leave(WrtcSctp* s, Chunk* p)
{
    Msg* m = p->m;
    if (p->state == 1 && !p->marked) s->em_flight -= p->n;
    if (s->pending >= p->n) s->pending -= p->n;
    Stream* st = stream(s, m->stream);
    if (st && st->pending >= p->n) st->pending -= p->n;
    p->state = 0;
    p->m = NULL;
    if (--m->alive == 0 && m->sent == m->n) free_msg(s, m);
}

/* ------------------------------------------------------------------ criacao */

WrtcSctp* wrtc_sctp_create(const WrtcSctpConfig* c, uint64_t now_us)
{
    WrtcSctp* s = (WrtcSctp*)wrtc_alloc_zero(sizeof *s);
    if (!s) return NULL;
    wrtc_counter_add(&g_alive);
    if (c) s->c = *c;
    if (!s->c.local_port) s->c.local_port = 5000;
    if (!s->c.port_remote) s->c.port_remote = 5000;
    if (!s->c.mtu) s->c.mtu = 1200;
    if (s->c.mtu < 256) s->c.mtu = 256;
    if (!s->c.window) s->c.window = 1024 * 1024;
    if (!s->c.streams) s->c.streams = 65535;
    if (!s->c.max_message) s->c.max_message = 256 * 1024;
    if (!s->c.rto_initial_ms) s->c.rto_initial_ms = 1000;
    if (!s->c.rto_min_ms) s->c.rto_min_ms = 200;
    if (!s->c.rto_max_ms) s->c.rto_max_ms = 60000;
    if (!s->c.heartbeat_ms) s->c.heartbeat_ms = 30000;
    if (!s->c.max_retransmissions) s->c.max_retransmissions = 10;
    s->rec = (uint8_t*)wrtc_alloc_zero(REC_WINDOW);
    if (!s->rec || grow_flight(s) != WRTC_OK) { wrtc_sctp_destroy(s); return NULL; }
    wrtc_random(s->secret, sizeof s->secret);
    do s->my_tag = wrtc_random_u32(); while (!s->my_tag);
    s->my_tsn_initial = s->c.use_initial_tsn ? s->c.tsn_initial : wrtc_random_u32();
    s->next_tsn = s->my_tsn_initial;
    s->cum_ack = s->early = s->my_tsn_initial - 1;
    s->req_seq = s->my_tsn_initial;                          /* RFC 6525: o primeiro pedido usa o TSN inicial */
    s->rto = rto_initial(s);
    uint32_t two = 2 * s->c.mtu > 4380 ? 2 * s->c.mtu : 4380;
    s->cwnd = 4 * s->c.mtu < two ? 4 * s->c.mtu : two;     /* min(4 MTU, max(2 MTU, 4380)) (7.2.1) */
    s->ssthresh = UINT32_MAX;
    s->window_announced = s->c.window;
    s->rr_tail = -1;                        /* a do INIT: a janela so "reabre" depois de um SACK com ela baixa */
    s->last_activity = now_us;
    return s;
}

void wrtc_sctp_destroy(WrtcSctp* s)
{
    if (!s) return;
    for (uint32_t i = 0; i < s->n_st; i++)
        for (Msg* m = s->st[i].queue; m;)
        {
            Msg* x = m->next;
            if (m->alive == 0) free_msg(s, m);
            else m->sent = m->n;                           /* os pedacos em voo a liberam */
            m = x;
        }
    if (s->flight)
    {
        for (uint32_t t = s->cum_ack + 1; tsn_smallest(t, s->next_tsn); t++)
        {
            Chunk* p = chunk_at(s, t);
            if (p->m) { p->m->sent = p->m->n; chunk_leave(s, p); }
        }
        wrtc_free(s->flight);
    }
    for (uint32_t i = 0; i < s->n_st; i++)
    {
        for (Frag* f = s->st[i].frags; f;) { Frag* x = f->next; wrtc_free(f); f = x; }
        for (Ready* p = s->st[i].ready; p;) { Ready* x = p->next; wrtc_free(p->data); wrtc_free(p); p = x; }
    }
    if (s->st) wrtc_free(s->st);
    for (int i = 0; i < s->ev_n; i++) { Ev* e = &s->ev[(s->ev_ini + i) % s->ev_cap]; if (e->data) wrtc_free(e->data); }
    if (s->ev) wrtc_free(s->ev);
    if (s->ev_current) wrtc_free(s->ev_current);
    if (s->rec) wrtc_free(s->rec);
    if (s->cookie) wrtc_free(s->cookie);
    if (s->reconfig_req) wrtc_free(s->reconfig_req);
    wrtc_free(s);
    wrtc_counter_remove(&g_alive);
}

WrtcSctpState wrtc_sctp_state(const WrtcSctp* s) { return s ? s->state : WRTC_SCTP_CLOSED; }
size_t wrtc_sctp_pending(const WrtcSctp* s) { return s ? s->pending : 0; }
uint32_t wrtc_sctp_rto_us(const WrtcSctp* s) { return s ? (uint32_t)s->rto : 0; }
uint32_t wrtc_sctp_cwnd(const WrtcSctp* s) { return s ? s->cwnd : 0; }
const WrtcSctpCounters* wrtc_sctp_counters(const WrtcSctp* s) { return s ? &s->ct : NULL; }

size_t wrtc_sctp_stream_pending(const WrtcSctp* s, uint16_t id)
{
    return s && id < s->n_st ? s->st[id].pending : 0;
}

size_t wrtc_sctp_stream_queued(const WrtcSctp* s, uint16_t id)
{
    return s && id < s->n_st ? s->st[id].na_queue : 0;
}

/* ------------------------------------------------------------------ cookie */

static void cookie_subscribe(const WrtcSctp* s, uint8_t* c, size_t n_without_mac)
{
    wrtc_hmac_sha1(s->secret, sizeof s->secret, c, n_without_mac, c + n_without_mac);
}

/* Cookie: marca, hora, nossa tag e TSN inicial, a tag do outro lado e os parametros dele. */
static size_t cookie_build(const WrtcSctp* s, uint8_t* c, uint64_t now, uint32_t tag_par, uint32_t rwnd_par,
                           uint16_t os_par, uint16_t mis_par, uint32_t tsn_par, uint32_t flags_par)
{
    WrtcWriter w;
    wrtc_writer_init(&w, c, COOKIE_TAM);
    wrtc_write_u32(&w, 0x57524331u);                         /* "WRC1" */
    wrtc_write_u64(&w, now);
    wrtc_write_u32(&w, s->my_tag);
    wrtc_write_u32(&w, s->my_tsn_initial);
    wrtc_write_u32(&w, tag_par);
    wrtc_write_u32(&w, rwnd_par);
    wrtc_write_u32(&w, tsn_par);
    wrtc_write_u32(&w, flags_par);
    wrtc_write_u16(&w, os_par);
    wrtc_write_u16(&w, mis_par);
    wrtc_write_u32(&w, 0);
    cookie_subscribe(s, c, w.pos);
    return w.pos + WRTC_SHA1_SIZE;
}

/* ------------------------------------------------------------------ montagem de chunks */

typedef struct Pac { uint8_t* b; size_t cap, n; } Pac;

static uint8_t* chunk(Pac* p, uint8_t type, uint8_t flags, size_t body)
{
    size_t n = 4 + body, n4 = (n + 3) & ~(size_t)3;
    if (p->n + n4 > p->cap) return NULL;
    uint8_t* c = p->b + p->n;
    memset(c, 0, n4);
    c[0] = type;
    c[1] = flags;
    wrtc_put_be16(c + 2, (uint16_t)n);
    p->n += n4;
    return c + 4;
}

static size_t avail(const Pac* p) { return p->cap > p->n ? p->cap - p->n : 0; }

/* INIT e INIT ACK: parte fixa + extensoes (RE-CONFIG, FORWARD-TSN) + FORWARD-TSN suportado. */
static size_t init_build(const WrtcSctp* s, uint8_t* c, const uint8_t* cookie, size_t n_cookie)
{
    WrtcWriter w;
    wrtc_writer_init(&w, c, 16 + 8 + 4 + 4 + n_cookie + 4);
    wrtc_write_u32(&w, s->my_tag);
    wrtc_write_u32(&w, s->c.window);
    wrtc_write_u16(&w, s->c.streams);
    wrtc_write_u16(&w, s->c.streams);
    wrtc_write_u32(&w, s->my_tsn_initial);
    wrtc_write_u16(&w, P_EXTENSIONS);
    wrtc_write_u16(&w, 6);
    wrtc_write_u8(&w, CH_RECONFIG);
    wrtc_write_u8(&w, CH_FWD_TSN);
    wrtc_write_u16(&w, 0);                                  /* preenchimento */
    wrtc_write_u16(&w, P_FWD_TSN);
    wrtc_write_u16(&w, 4);
    if (cookie)
    {
        wrtc_write_u16(&w, P_COOKIE);
        wrtc_write_u16(&w, (uint16_t)(4 + n_cookie));
        wrtc_write_bytes(&w, cookie, n_cookie);
        wrtc_write_zeros(&w, (4 - (n_cookie & 3)) & 3);
    }
    return w.pos;
}

/* ------------------------------------------------------------------ abertura */

int wrtc_sctp_connect(WrtcSctp* s, uint64_t now_us)
{
    if (!s) return WRTC_ERROR_ARGUMENT;
    if (s->state != WRTC_SCTP_CLOSED) return WRTC_ERROR_STATE;
    s->state = WRTC_SCTP_COOKIE_WAIT;
    s->init_due = 1;
    s->n_t1 = 0;
    s->t1 = now_us + s->rto;
    return WRTC_OK;
}

static void establish(WrtcSctp* s, uint32_t tag_par, uint32_t rwnd_par, uint32_t tsn_par, uint16_t mis_par, uint32_t flags_par, uint64_t now)
{
    s->tag_par = tag_par;
    s->rwnd_par = rwnd_par;
    s->cum_rec = tsn_par - 1;
    s->largest_rec = s->cum_rec;
    s->has_rec = 1;
    s->req_par = tsn_par;                                     /* o primeiro pedido dele usa o TSN inicial dele */
    s->par_streams = mis_par < s->c.streams ? mis_par : s->c.streams;
    s->par_fwd = (flags_par & 1) != 0;
    s->par_reconfig = (flags_par & 2) != 0;
    s->state = WRTC_SCTP_ESTABLISHED;
    s->t1 = 0;
    s->init_due = s->cookie_echo_due = 0;
    s->last_activity = now;
    s->t_hb = now + (uint64_t)s->c.heartbeat_ms * 1000u;
    put_event(s, WRTC_SCTP_EV_CONNECTED, 0, 0, 0, NULL, 0);
}

/* Le os parametros opcionais de INIT/INIT ACK: extensoes e cookie. */
static uint32_t le_parameters(const uint8_t* p, size_t n, const uint8_t** cookie, size_t* n_cookie)
{
    uint32_t flags = 0;
    for (size_t i = 0; i + 4 <= n;)
    {
        uint16_t type = wrtc_be16(p + i), t = wrtc_be16(p + i + 2);
        if (t < 4 || i + t > n) break;
        if (type == P_FWD_TSN) flags |= 1;
        if (type == P_EXTENSIONS)
            for (size_t k = 4; k < t; k++) { if (p[i + k] == CH_FWD_TSN) flags |= 1; if (p[i + k] == CH_RECONFIG) flags |= 2; }
        if (type == P_COOKIE && cookie) { *cookie = p + i + 4; *n_cookie = t - 4u; }
        i += ((size_t)t + 3) & ~(size_t)3;
    }
    return flags;
}

static void receive_init(WrtcSctp* s, const uint8_t* v, size_t n, uint64_t now)
{
    if (n < 16) return;
    uint32_t tag = wrtc_be32(v), rwnd = wrtc_be32(v + 4), tsn = wrtc_be32(v + 12);
    uint16_t os = wrtc_be16(v + 8), mis = wrtc_be16(v + 10);
    if (!tag || !os || !mis) return;                          /* INIT invalido: ignora */
    uint32_t flags = le_parameters(v + 16, n - 16, NULL, NULL);
    /* INIT ACK com as nossas tag e TSN de sempre (tambem nos INIT cruzados, 5.2.1) e o cookie */
    uint8_t ck[COOKIE_TAM];
    size_t nc = cookie_build(s, ck, now, tag, rwnd, os, mis, tsn, flags);
    s->n_init_ack = init_build(s, s->init_ack, ck, nc);
    s->tag_init_ack = tag;
    (void)mis;
}

static void receive_init_ack(WrtcSctp* s, const uint8_t* v, size_t n, uint64_t now)
{
    if (s->state != WRTC_SCTP_COOKIE_WAIT || n < 16) return;
    uint32_t tag = wrtc_be32(v);
    if (!tag || !wrtc_be16(v + 8) || !wrtc_be16(v + 10)) return;
    const uint8_t* ck = NULL;
    size_t nck = 0;
    s->ack_flags = le_parameters(v + 16, n - 16, &ck, &nck);
    s->ack_tag = tag;
    s->ack_rwnd = wrtc_be32(v + 4);
    s->ack_mis = wrtc_be16(v + 10);
    s->ack_tsn = wrtc_be32(v + 12);
    if (!ck || !nck) return;
    if (s->cookie) wrtc_free(s->cookie);
    s->cookie = (uint8_t*)wrtc_alloc(nck);
    if (!s->cookie) return;
    memcpy(s->cookie, ck, nck);
    s->n_cookie = nck;
    s->tag_par = tag;                                         /* COOKIE ECHO ja vai com a tag dele */
    s->state = WRTC_SCTP_COOKIE_ECHOED;
    s->init_due = 0;
    s->cookie_echo_due = 1;
    s->n_t1 = 0;
    s->t1 = now + s->rto;
}

static void receive_cookie_echo(WrtcSctp* s, const uint8_t* v, size_t n, uint64_t now)
{
    uint8_t mac[WRTC_SHA1_SIZE];
    if (n != COOKIE_TAM || wrtc_be32(v) != 0x57524331u) return;
    wrtc_hmac_sha1(s->secret, sizeof s->secret, v, COOKIE_TAM - WRTC_SHA1_SIZE, mac);
    if (memcmp(mac, v + COOKIE_TAM - WRTC_SHA1_SIZE, WRTC_SHA1_SIZE) != 0) return;   /* cookie que nao e nosso */
    WrtcReader l;
    wrtc_reader_init(&l, v + 4, COOKIE_TAM - 4);
    uint64_t hour = wrtc_read_u64(&l);
    uint32_t my = wrtc_read_u32(&l);
    wrtc_read_u32(&l);
    uint32_t tag_par = wrtc_read_u32(&l), rwnd = wrtc_read_u32(&l), tsn = wrtc_read_u32(&l), flags = wrtc_read_u32(&l);
    wrtc_read_u16(&l);
    uint16_t mis = wrtc_read_u16(&l);
    if (now > hour + COOKIE_LIFE || my != s->my_tag) return;   /* velho, ou de outra associacao */
    if (s->state != WRTC_SCTP_ESTABLISHED && s->state < WRTC_SCTP_SHUTDOWN_PENDING) establish(s, tag_par, rwnd, tsn, mis, flags, now);
    else if (tag_par != s->tag_par) return;
    s->cookie_ack_due = 1;
}

/* ------------------------------------------------------------------ recepcao de dados */

static int bit(const WrtcSctp* s, uint32_t tsn) { return s->rec[(tsn) % REC_WINDOW]; }

static void advance_cum(WrtcSctp* s)
{
    while (tsn_smallest(s->cum_rec, s->largest_rec) && bit(s, s->cum_rec + 1))
    {
        s->cum_rec++;
        s->rec[s->cum_rec % REC_WINDOW] = 0;
    }
}

static void deliver_ready(WrtcSctp* s, uint16_t id, Stream* st)
{
    while (st->ready && st->ready->ssn == st->ssn_input)
    {
        Ready* p = st->ready;
        st->ready = p->next;
        put_event(s, WRTC_SCTP_EV_MESSAGE, id, p->ppid, 0, p->data, p->n);
        st->ssn_input++;
        wrtc_free(p);
    }
}

/* Uma mensagem inteira chegou (remontada). */
static void message_ready(WrtcSctp* s, uint16_t id, Stream* st, uint16_t ssn, uint32_t ppid, int not_ord, uint8_t* data, size_t n)
{
    if (not_ord) { put_event(s, WRTC_SCTP_EV_MESSAGE, id, ppid, 1, data, n); return; }
    if (ssn == st->ssn_input)
    {
        put_event(s, WRTC_SCTP_EV_MESSAGE, id, ppid, 0, data, n);
        st->ssn_input++;
        deliver_ready(s, id, st);
        return;
    }
    if (ssn_smallest_equal(ssn, (uint16_t)(st->ssn_input - 1))) { wrtc_free(data); s->used -= n; return; }   /* ja pulado */
    Ready* p = (Ready*)wrtc_alloc(sizeof *p);
    if (!p) { wrtc_free(data); return; }
    p->ssn = ssn;
    p->ppid = ppid;
    p->data = data;
    p->n = n;
    Ready** q = &st->ready;
    while (*q && ssn_smallest_equal((*q)->ssn, ssn)) q = &(*q)->next;
    p->next = *q;
    *q = p;
}

/* Procura a mensagem que contem 'f' (TSN seguidos de B a E no mesmo stream) e a monta. */
static void try_assemble(WrtcSctp* s, uint16_t id, Stream* st, Frag* f)
{
    Frag *ini = NULL, *ant_ini = NULL;
    /* do comeco da lista ate o B do bloco seguido que contem f */
    Frag *ant = NULL, *block = NULL, *ant_block = NULL;
    for (Frag* x = st->frags; x; ant = x, x = x->next)
    {
        if (!ant || x->tsn != ant->tsn + 1 || (x->flags & F_B)) { block = x; ant_block = ant; }
        if (x == f) break;
    }
    if (!block || !(block->flags & F_B)) return;
    ini = block;
    ant_ini = ant_block;
    size_t total = 0;
    Frag* end = NULL;
    for (Frag* x = ini; x; x = x->next)
    {
        if (x != ini && (x->tsn != end->tsn + 1 || (x->flags & F_B))) return;   /* falta pedaco */
        total += x->n;
        end = x;
        if (x->flags & F_E) break;
    }
    if (!end || !(end->flags & F_E)) return;
    uint8_t* data = (uint8_t*)wrtc_alloc(total ? total : 1);
    if (!data) return;
    size_t o = 0;
    Frag* after = end->next;
    uint16_t ssn = ini->ssn;
    uint32_t ppid = ini->ppid;
    int not_ord = (ini->flags & F_U) != 0;
    for (Frag* x = ini; x != after;)
    {
        Frag* next = x->next;
        memcpy(data + o, x->d, x->n);
        o += x->n;
        wrtc_free(x);
        x = next;
    }
    if (ant_ini) ant_ini->next = after;
    else st->frags = after;
    message_ready(s, id, st, ssn, ppid, not_ord, data, total);
}

static void receive_data(WrtcSctp* s, uint8_t flags, const uint8_t* v, size_t n)
{
    if (n < 13) return;                                       /* DATA sem dado de usuario */
    uint32_t tsn = wrtc_be32(v), ppid = wrtc_be32(v + 8);
    uint16_t id = wrtc_be16(v + 4), ssn = wrtc_be16(v + 6);
    size_t payload = n - 12;
    s->ct.data_received++;
    s->packets_without_sack++;
    if (tsn_smallest_equal(tsn, s->cum_rec) || (tsn_smallest(tsn, s->largest_rec + 1) && bit(s, tsn)))
    {
        if (s->n_dups < MAX_DUPS) s->dups[s->n_dups++] = tsn;
        s->ct.repeated++;
        s->sack_due = 2;
        return;
    }
    if (id >= s->c.streams) return;
    if ((uint32_t)(tsn - s->cum_rec) >= REC_WINDOW || s->used + payload > s->c.window)
    {
        s->ct.no_space++;
        s->sack_due = 2;                                   /* sem lugar: descarta e diz a janela (6.2) */
        return;
    }
    Stream* st = stream(s, id);
    Frag* f = st ? (Frag*)wrtc_alloc(sizeof(Frag) + payload) : NULL;
    if (!f) return;
    f->tsn = tsn;
    f->ppid = ppid;
    f->ssn = ssn;
    f->n = (uint16_t)payload;
    f->flags = flags;
    memcpy(f->d, v + 12, payload);
    /* 6.7: SACK na hora se havia lacuna antes deste TSN (ele pode te-la fechado) ou se ficou uma */
    int gap_before = tsn_smallest(s->cum_rec, s->largest_rec);
    s->rec[tsn % REC_WINDOW] = 1;
    if (tsn_smallest(s->largest_rec, tsn)) s->largest_rec = tsn;
    advance_cum(s);
    if (gap_before || tsn_smallest(s->cum_rec, s->largest_rec)) s->sack_due = 2;
    s->used += payload;
    Frag** q = &st->frags;
    while (*q && tsn_smallest((*q)->tsn, tsn)) q = &(*q)->next;
    f->next = *q;
    *q = f;
    try_assemble(s, id, st, f);
}

/* ------------------------------------------------------------------ SACK recebido */

static void measure_rtt(WrtcSctp* s, uint64_t r)
{
    /* RFC 9260 6.3.1 */
    if (!s->has_rtt) { s->srtt = r; s->rttvar = r / 2; s->has_rtt = 1; }
    else
    {
        uint64_t d = s->srtt > r ? s->srtt - r : r - s->srtt;
        s->rttvar = (3 * s->rttvar + d) / 4;
        s->srtt = (7 * s->srtt + r) / 8;
    }
    s->rto = s->srtt + 4 * s->rttvar;
    uint64_t mn = (uint64_t)s->c.rto_min_ms * 1000u, mx = (uint64_t)s->c.rto_max_ms * 1000u;
    if (s->rto < mn) s->rto = mn;
    if (s->rto > mx) s->rto = mx;
}

static void advance_abandoned(WrtcSctp* s)
{
    /* RFC 3758 3.5: o ponto avancado anda sobre os abandonados seguidos */
    if (tsn_smallest(s->early, s->cum_ack)) s->early = s->cum_ack;
    while (tsn_smallest(s->early + 1, s->next_tsn))
    {
        Chunk* p = chunk_at(s, s->early + 1);
        if (p->tsn != s->early + 1 || p->state != 3) break;
        s->early++;
    }
    if (tsn_smallest(s->cum_ack, s->early)) s->fwd_due = 1;
}

static void abandon(WrtcSctp* s, Msg* m)
{
    if (m->abandoned) return;
    m->abandoned = 1;
    s->ct.abandoned_count++;
    for (uint32_t t = s->cum_ack + 1; tsn_smallest(t, s->next_tsn); t++)
    {
        Chunk* p = chunk_at(s, t);
        if (p->m != m || p->state == 0 || p->state == 3) continue;
        if (p->state == 1 && !p->marked) s->em_flight -= p->n;
        p->marked = 0;
        p->state = 3;
    }
    /* o que nao saiu nunca vai sair */
    Stream* st = stream(s, m->stream);
    size_t rest = m->n - m->sent;
    if (st) { if (st->na_queue >= rest) st->na_queue -= rest; if (st->pending >= rest) st->pending -= rest; }
    if (s->pending >= rest) s->pending -= rest;
    m->sent = m->n;
}

static int expired(const Msg* m, int rtx, uint64_t now)
{
    if (m->expire_us && now >= m->expire_us) return 1;
    return m->max_rtx >= 0 && rtx > m->max_rtx;
}

static void receive_sack(WrtcSctp* s, const uint8_t* v, size_t n, uint64_t now)
{
    if (n < 12) return;
    uint32_t cum = wrtc_be32(v), arwnd = wrtc_be32(v + 4);
    uint16_t n_lac = wrtc_be16(v + 8), n_dup = wrtc_be16(v + 10);
    if (12 + 4 * (size_t)n_lac + 4 * (size_t)n_dup > n) return;
    s->ct.sacks++;
    if (tsn_smallest(cum, s->cum_ack) || !tsn_smallest(cum, s->next_tsn)) return;   /* velho, ou confirma o que nao saiu */
    s->errors = 0;                                             /* o outro lado responde (8.1): inclusive com a janela zerada */
    size_t confirmed = 0;
    int advanced = cum != s->cum_ack;
    size_t em_flight_before = s->em_flight;
    uint64_t sample = 0;
    uint32_t htna = cum;                                      /* maior TSN confirmado agora (HTNA, 7.2.4) */
    int has_htna = 0;
    for (uint32_t t = s->cum_ack + 1; tsn_smallest_equal(t, cum); t++)
    {
        Chunk* p = chunk_at(s, t);
        if (p->state == 0) continue;
        if (p->state == 1)
        {
            confirmed += p->n;
            htna = t;
            has_htna = 1;
            if (!p->rtx && !p->marked && p->sent_us) sample = now - p->sent_us;   /* Karn: so o que saiu uma vez */
        }
        chunk_leave(s, p);
    }
    if (sample) measure_rtt(s, sample);
    s->cum_ack = cum;
    /* lacunas confirmadas */
    for (uint16_t i = 0; i < n_lac; i++)
    {
        uint16_t a = wrtc_be16(v + 12 + 4 * i), b = wrtc_be16(v + 14 + 4 * i);
        if (!a || b < a) continue;
        for (uint32_t t = cum + a; tsn_smallest_equal(t, cum + b) && tsn_smallest(t, s->next_tsn); t++)
        {
            Chunk* p = chunk_at(s, t);
            if (p->state != 1) continue;
            if (!p->marked) s->em_flight -= p->n;
            p->marked = 0;
            p->state = 2;
            confirmed += p->n;
            if (!has_htna || tsn_smallest(htna, t)) { htna = t; has_htna = 1; }
        }
    }
    /* avisos de falta (7.2.4): so abaixo do que este SACK confirmou de novo (um SACK repetido nao conta) */
    int fast = 0;
    for (uint32_t t = cum + 1; has_htna && tsn_smallest(t, htna); t++)
    {
        Chunk* p = chunk_at(s, t);
        if (p->state != 1 || p->marked || p->fast) continue;
        if (++p->faltas >= 3)
        {
            p->fast = 1;
            p->marked = 1;
            s->em_flight -= p->n;
            fast = 1;
            s->ha_marked = 1;
        }
    }
    if (fast)
    {
        if (!s->fast)
        {
            s->ssthresh = s->cwnd / 2 > 4 * s->c.mtu ? s->cwnd / 2 : 4 * s->c.mtu;
            s->cwnd = s->ssthresh;
            s->partial = 0;
            s->fast = 1;
            s->recovery = s->next_tsn - 1;
        }
    }
    if (s->fast && tsn_smallest_equal(s->recovery, cum)) s->fast = 0;
    /* janela de congestionamento (7.2.1, 7.2.2) */
    if (advanced && !s->fast && confirmed)
    {
        int full = em_flight_before + confirmed >= s->cwnd;
        if (s->cwnd <= s->ssthresh) { if (full) s->cwnd += confirmed < s->c.mtu ? (uint32_t)confirmed : s->c.mtu; }
        else
        {
            s->partial += (uint32_t)confirmed;
            if (s->partial >= s->cwnd && full) { s->partial -= s->cwnd; s->cwnd += s->c.mtu; }
        }
    }
    s->rwnd_par = arwnd > s->em_flight ? arwnd - s->em_flight : 0;
    if (advanced) { s->errors = 0; s->t3 = s->em_flight || s->fwd_due ? now + s->rto : 0; }
    if (!s->em_flight) s->t3 = 0;
    advance_abandoned(s);
    if (!tsn_smallest(s->cum_ack, s->early)) s->fwd_due = 0;
}

/* ------------------------------------------------------------------ FORWARD TSN recebido */

static void receive_fwd(WrtcSctp* s, const uint8_t* v, size_t n)
{
    if (n < 4) return;
    uint32_t fresh = wrtc_be32(v);
    s->sack_due = 2;
    if (!tsn_smallest(s->cum_rec, fresh) || (uint32_t)(fresh - s->cum_rec) >= REC_WINDOW) return;   /* velho, ou longe demais */
    s->ct.forward_tsn++;
    for (uint32_t t = s->cum_rec + 1; tsn_smallest_equal(t, fresh); t++) s->rec[t % REC_WINDOW] = 0;
    s->cum_rec = fresh;
    if (tsn_smallest(s->largest_rec, fresh)) s->largest_rec = fresh;
    advance_cum(s);
    /* fragmentos de mensagens abandonadas */
    for (uint32_t i = 0; i < s->n_st; i++)
    {
        Frag** q = &s->st[i].frags;
        while (*q)
        {
            if (tsn_smallest_equal((*q)->tsn, fresh)) { Frag* x = *q; *q = x->next; s->used -= x->n; wrtc_free(x); }
            else q = &(*q)->next;
        }
    }
    for (size_t i = 4; i + 4 <= n; i += 4)
    {
        uint16_t id = wrtc_be16(v + i), ssn = wrtc_be16(v + i + 2);
        if (id >= s->c.streams) continue;
        Stream* st = stream(s, id);
        if (!st) continue;
        /* entrega o que estava antes do SSN pulado e segue dele */
        while (st->ready && ssn_smallest_equal(st->ready->ssn, ssn))
        {
            Ready* p = st->ready;
            st->ready = p->next;
            put_event(s, WRTC_SCTP_EV_MESSAGE, (uint16_t)id, p->ppid, 0, p->data, p->n);
            wrtc_free(p);
        }
        if (ssn_smallest_equal(st->ssn_input, ssn)) st->ssn_input = (uint16_t)(ssn + 1);
        deliver_ready(s, id, st);
    }
}

/* ------------------------------------------------------------------ RE-CONFIG (RFC 6525) */

static void response_build(WrtcSctp* s, uint32_t seq, uint32_t result)
{
    wrtc_put_be16(s->reconfig_resp, P_RESPONSE);
    wrtc_put_be16(s->reconfig_resp + 2, 12);
    wrtc_put_be32(s->reconfig_resp + 4, seq);
    wrtc_put_be32(s->reconfig_resp + 8, result);
    s->reconfig_resp_due = 1;
    s->resp_last_seq = seq;
    s->resp_last_res = result;
    s->has_resp_last = 1;
}

/* Executa o reset de entrada: zera o SSN esperado e avisa. */
static void reset_input(WrtcSctp* s, const uint16_t* ids, int n)
{
    for (int i = 0; i < n; i++)
    {
        Stream* st = stream(s, ids[i]);
        if (!st) continue;
        st->ssn_input = 0;
        put_event(s, WRTC_SCTP_EV_STREAM_RESET, ids[i], 0, 0, NULL, 0);
    }
    s->ct.resets++;
}

static void check_deferred(WrtcSctp* s)
{
    if (!s->has_deferred || tsn_smallest(s->cum_rec, s->deferred_tsn)) return;
    reset_input(s, s->deferred_streams, s->n_deferred);
    response_build(s, s->deferred_seq, 1);
    s->has_deferred = 0;
}

static void receive_reconfig(WrtcSctp* s, const uint8_t* v, size_t n, uint64_t now)
{
    for (size_t i = 0; i + 4 <= n;)
    {
        uint16_t type = wrtc_be16(v + i), t = wrtc_be16(v + i + 2);
        if (t < 4 || i + t > n) return;
        if (type == P_OUT_RESET && t >= 16)
        {
            uint32_t seq = wrtc_be32(v + i + 4), last = wrtc_be32(v + i + 12);
            if (seq == s->req_par)
            {
                s->req_par++;
                s->deferred_seq = seq;
                s->deferred_tsn = last;
                s->n_deferred = 0;
                for (size_t k = 16; k + 2 <= t && s->n_deferred < 64; k += 2) s->deferred_streams[s->n_deferred++] = wrtc_be16(v + i + k);
                s->has_deferred = 1;
                check_deferred(s);                            /* ou espera os dados ate 'ultimo' chegarem */
            }
            else if (s->has_deferred && seq == s->deferred_seq) response_build(s, seq, 6);   /* repetido, ainda esperando os dados: em andamento */
            else if (s->has_resp_last && seq == s->resp_last_seq) response_build(s, seq, s->resp_last_res);   /* repetido */
        }
        else if (type == P_RESPONSE && t >= 12 && s->n_reconfig_req)
        {
            uint32_t seq = wrtc_be32(v + i + 4), res = wrtc_be32(v + i + 8);
            if (seq == s->req_seq - 1)
            {
                if (res == 1 || res == 0)
                {
                    for (int k = 0; k < s->n_req_streams; k++)
                    {
                        Stream* st = stream(s, s->req_streams[k]);
                        if (st) { st->ssn_output = 0; st->reset_in_flight = 0; st->closed = 0; }
                        put_event(s, WRTC_SCTP_EV_RESET_DONE, s->req_streams[k], 0, 0, NULL, 0);
                    }
                    s->n_reconfig_req = 0;
                    s->t_reconfig = 0;
                }
                else if (res == 6) s->t_reconfig = now + s->rto;   /* em andamento: pergunta de novo */
                else
                {
                    /* negado: volta a deixar o stream como estava */
                    for (int k = 0; k < s->n_req_streams; k++) { Stream* st = stream(s, s->req_streams[k]); if (st) { st->reset_in_flight = 0; st->closed = 0; } }
                    s->n_reconfig_req = 0;
                    s->t_reconfig = 0;
                }
            }
        }
        i += ((size_t)t + 3) & ~(size_t)3;
    }
}

/* Monta o nosso pedido com os streams cuja fila ja esvaziou. */
static void try_request_reset(WrtcSctp* s, uint64_t now)
{
    if (!s->reset_a_request || s->n_reconfig_req || !s->par_reconfig || s->state != WRTC_SCTP_ESTABLISHED) return;
    s->n_req_streams = 0;
    int waiting = 0;
    for (uint32_t i = 0; i < s->n_st; i++)
    {
        if (!s->st[i].reset_request) continue;
        if (s->st[i].na_queue || s->n_req_streams == 64) { waiting = 1; continue; }
        s->req_streams[s->n_req_streams++] = (uint16_t)i;
        s->st[i].reset_request = 0;
        s->st[i].reset_in_flight = 1;
    }
    s->reset_a_request = waiting;
    if (!s->n_req_streams) return;
    size_t t = 16 + 2 * (size_t)s->n_req_streams;
    s->reconfig_req = s->reconfig_req ? s->reconfig_req : (uint8_t*)wrtc_alloc(16 + 2 * 64 + 4);
    if (!s->reconfig_req) return;
    WrtcWriter w;
    wrtc_writer_init(&w, s->reconfig_req, 16 + 2 * 64 + 4);
    wrtc_write_u16(&w, P_OUT_RESET);
    wrtc_write_u16(&w, (uint16_t)t);
    wrtc_write_u32(&w, s->req_seq++);
    wrtc_write_u32(&w, s->req_par - 1);                      /* resposta esperada: o ultimo pedido dele */
    wrtc_write_u32(&w, s->next_tsn - 1);                    /* o ultimo TSN que mandamos */
    for (int k = 0; k < s->n_req_streams; k++) wrtc_write_u16(&w, s->req_streams[k]);
    wrtc_write_zeros(&w, (4 - (t & 3)) & 3);
    s->n_reconfig_req = t;                                    /* o chunk leva o tamanho sem o preenchimento */
    s->t_reconfig = now;                                    /* sai ja */
}

int wrtc_sctp_reset(WrtcSctp* s, const uint16_t* ids, int n, uint64_t now_us)
{
    if (!s || (!ids && n)) return WRTC_ERROR_ARGUMENT;
    if (s->state != WRTC_SCTP_ESTABLISHED) return WRTC_ERROR_STATE;
    if (!s->par_reconfig) return WRTC_ERROR_SUPPORT;
    for (int i = 0; i < n; i++)
    {
        Stream* st = stream(s, ids[i]);
        if (!st) return WRTC_ERROR_MEMORY;
        st->reset_request = 1;
        st->closed = 1;
    }
    s->reset_a_request = 1;
    try_request_reset(s, now_us);
    return WRTC_OK;
}

/* ------------------------------------------------------------------ pacote recebido */

static void receive_hb(WrtcSctp* s, const uint8_t* v, size_t n)
{
    if (n < 4 || n > sizeof s->hb_eco) return;
    memcpy(s->hb_eco, v, n);
    s->n_hb_eco = n;
}

static void receive_hb_ack(WrtcSctp* s, const uint8_t* v, size_t n, uint64_t now)
{
    if (n < 4 + 16 || wrtc_be16(v) != P_HB_INFO) return;
    uint64_t nonce = 0, t = 0;
    for (int i = 0; i < 8; i++) { nonce = (nonce << 8) | v[4 + i]; t = (t << 8) | v[12 + i]; }
    if (!s->hb_waiting || nonce != s->hb_nonce) return;
    s->hb_waiting = 0;
    s->errors = 0;
    if (!s->em_flight && now > t) measure_rtt(s, now - t);
}

static void close_all(WrtcSctp* s, WrtcSctpState e, WrtcSctpEv ev)
{
    s->state = e;
    s->t1 = s->t2 = s->t3 = s->t_sack = s->t_hb = s->t_reconfig = 0;
    put_event(s, ev, 0, 0, 0, NULL, 0);
}

static void maybe_shutdown(WrtcSctp* s, uint64_t now)
{
    if (s->n_queue || s->pending) return;
    if (s->state == WRTC_SCTP_SHUTDOWN_PENDING) { s->state = WRTC_SCTP_SHUTDOWN_SENT; s->shutdown_due = 1; s->t2 = now + s->rto; }
    else if (s->state == WRTC_SCTP_SHUTDOWN_RECEIVED) { s->state = WRTC_SCTP_SHUTDOWN_ACK_SENT; s->shutdown_ack_due = 1; s->t2 = now + s->rto; }
}

int wrtc_sctp_receive(WrtcSctp* s, const uint8_t* p, size_t n, uint64_t now_us)
{
    if (!s || !p) return WRTC_ERROR_ARGUMENT;
    if (n < CAB_COMMON + 4 || (n & 3)) return WRTC_ERROR_FORMAT;
    uint32_t sum = (uint32_t)p[8] | ((uint32_t)p[9] << 8) | ((uint32_t)p[10] << 16) | ((uint32_t)p[11] << 24);
    uint8_t zero[4] = { 0, 0, 0, 0 };
    uint32_t crc = wrtc_crc32c(wrtc_crc32c(0, p, 8), zero, 4);
    crc = wrtc_crc32c(crc, p + 12, n - 12);
    if (crc != sum) { s->ct.sum_wrong++; return WRTC_ERROR_CRYPTO; }
    if (wrtc_be16(p) != s->c.port_remote || wrtc_be16(p + 2) != s->c.local_port) return WRTC_ERROR_FORMAT;
    if (s->state == WRTC_SCTP_ABORTED) return 0;
    uint32_t tag = wrtc_be32(p + 4);
    uint8_t first = p[12];
    /* etiqueta (8.5): INIT com 0; ABORT/SHUTDOWN COMPLETE podem vir com a do outro lado (T); o resto com a nossa */
    int ok_tag;
    if (first == CH_INIT) ok_tag = tag == 0;
    else if (first == CH_ABORT || first == CH_SHUTDOWN_COMPLETE) ok_tag = tag == s->my_tag || ((p[13] & 1) && tag == s->tag_par);
    else ok_tag = tag == s->my_tag;
    if (!ok_tag) { s->ct.tag_wrong++; return WRTC_ERROR_FORMAT; }
    s->ct.packets_received++;
    int had_data = 0;
    for (size_t i = CAB_COMMON; i + 4 <= n;)
    {
        uint8_t type = p[i], flags = p[i + 1];
        uint16_t t = wrtc_be16(p + i + 2);
        if (t < 4 || i + t > n) break;
        const uint8_t* v = p + i + 4;
        size_t nv = t - 4u;
        switch (type)
        {
            case CH_INIT:           if (s->state < WRTC_SCTP_SHUTDOWN_PENDING) receive_init(s, v, nv, now_us); break;
            case CH_INIT_ACK:       receive_init_ack(s, v, nv, now_us); break;
            case CH_COOKIE_ECHO:    receive_cookie_echo(s, v, nv, now_us); break;
            case CH_COOKIE_ACK:
                /* os parametros dele vieram no INIT ACK */
                if (s->state == WRTC_SCTP_COOKIE_ECHOED) establish(s, s->ack_tag, s->ack_rwnd, s->ack_tsn, s->ack_mis, s->ack_flags, now_us);
                break;
            case CH_DATA:
                if (s->state == WRTC_SCTP_ESTABLISHED || s->state == WRTC_SCTP_SHUTDOWN_PENDING || s->state == WRTC_SCTP_SHUTDOWN_SENT)
                {
                    receive_data(s, flags, v, nv);
                    had_data = 1;
                }
                break;
            case CH_SACK:           if (s->state >= WRTC_SCTP_ESTABLISHED) receive_sack(s, v, nv, now_us); break;
            case CH_FWD_TSN:        if (s->state >= WRTC_SCTP_ESTABLISHED) receive_fwd(s, v, nv); break;
            case CH_RECONFIG:       if (s->state == WRTC_SCTP_ESTABLISHED) receive_reconfig(s, v, nv, now_us); break;
            case CH_HB:             receive_hb(s, v, nv); break;
            case CH_ERROR:          break;                    /* aviso do outro lado (parametro desconhecido...): segue o pacote */
            case CH_HB_ACK:         receive_hb_ack(s, v, nv, now_us); break;
            case CH_ABORT:          close_all(s, WRTC_SCTP_ABORTED, WRTC_SCTP_EV_ABORTED); return 1;
            case CH_SHUTDOWN:
                if (s->state == WRTC_SCTP_ESTABLISHED || s->state == WRTC_SCTP_SHUTDOWN_PENDING)
                {
                    if (nv >= 4) { uint8_t sk[12]; memset(sk, 0, sizeof sk); memcpy(sk, v, 4); wrtc_put_be32(sk + 4, (uint32_t)(s->rwnd_par + s->em_flight)); receive_sack(s, sk, 12, now_us); }
                    s->state = WRTC_SCTP_SHUTDOWN_RECEIVED;
                    maybe_shutdown(s, now_us);
                }
                else if (s->state == WRTC_SCTP_SHUTDOWN_SENT)
                {
                    /* os dois pediram juntos (9.2): responde e espera o COMPLETE */
                    s->state = WRTC_SCTP_SHUTDOWN_ACK_SENT;
                    s->shutdown_ack_due = 1;
                    s->t2 = now_us + s->rto;
                }
                break;
            case CH_SHUTDOWN_ACK:
                if (s->state == WRTC_SCTP_CLOSED && s->tag_par)
                {
                    /* o COMPLETE se perdeu e o outro lado repete o ACK: responde com a etiqueta dele refletida */
                    s->shutdown_complete_due = 1;
                    s->complete_reflected = 1;
                }
                else if (s->state == WRTC_SCTP_SHUTDOWN_SENT || s->state == WRTC_SCTP_SHUTDOWN_ACK_SENT)
                {
                    s->shutdown_complete_due = 1;
                    close_all(s, WRTC_SCTP_CLOSED, WRTC_SCTP_EV_CLOSED);
                    s->state = WRTC_SCTP_CLOSED;
                }
                break;
            case CH_SHUTDOWN_COMPLETE:
                if (s->state == WRTC_SCTP_SHUTDOWN_ACK_SENT) close_all(s, WRTC_SCTP_CLOSED, WRTC_SCTP_EV_CLOSED);
                break;
            default:
                /* tipo desconhecido: os 2 bits altos dizem o que fazer (00 e 01 param; 10 e 11 pulam) */
                if (!(type & 0x80)) { i = n; continue; }
                break;
        }
        i += ((size_t)t + 3) & ~(size_t)3;
    }
    if (had_data)
    {
        check_deferred(s);
        if (s->sack_due < 2 && s->packets_without_sack >= 2) s->sack_due = 2;
        if (!s->sack_due) { s->sack_due = 1; s->t_sack = now_us + 200000; }
    }
    if (s->state == WRTC_SCTP_SHUTDOWN_PENDING || s->state == WRTC_SCTP_SHUTDOWN_RECEIVED) maybe_shutdown(s, now_us);
    if (had_data) s->last_activity = now_us;          /* so dado conta como atividade (o HEARTBEAT nao) */
    return 1;
}

/* ------------------------------------------------------------------ envio de mensagens */

/* ------------------------------------------------------------------ revezamento entre streams */

/* Anel dos streams com mensagem na fila, pelos ids (o vetor de streams muda de lugar quando cresce).
 * A vez e do seguinte da cauda. Sem I-DATA, a mensagem que comecou vai ate o fim (TSN seguidos);
 * quando ela termina, o stream dela vai para o fim do anel. Assim uma fila longa num stream nao
 * segura a mensagem curta de outro (no maximo uma mensagem de cada stream na frente). */
static void ring_put(WrtcSctp* s, uint16_t id)
{
    Stream* st = &s->st[id];
    if (st->no_ring) return;
    st->no_ring = 1;
    if (s->rr_tail < 0) { st->rr_next = id; s->rr_tail = id; return; }
    Stream* c = &s->st[s->rr_tail];
    st->rr_next = c->rr_next;                                 /* entra antes da vez: no fim da roda */
    c->rr_next = id;
    s->rr_tail = id;
}

static void ring_remove_time(WrtcSctp* s)
{
    Stream* c = &s->st[s->rr_tail];
    int32_t v = c->rr_next;
    s->st[v].no_ring = 0;
    if (v == s->rr_tail) s->rr_tail = -1;
    else c->rr_next = s->st[v].rr_next;
}

/* A primeira mensagem do stream da vez saiu inteira (ou foi abandonada): sai da fila e a vez passa. */
static void finish_msg(WrtcSctp* s)
{
    uint16_t id = (uint16_t)s->st[s->rr_tail].rr_next;
    Stream* st = &s->st[id];
    Msg* m = st->queue;
    st->queue = m->next;
    if (!st->queue) st->queue_tail = NULL;
    s->n_queue--;
    if (m->alive == 0) free_msg(s, m);
    if (st->queue) s->rr_tail = id;                           /* volta para o fim da roda */
    else ring_remove_time(s);
}

/* A mensagem que vai ser cortada agora (NULL = nada), limpando as vencidas e as abandonadas. */
static Msg* next_msg(WrtcSctp* s, uint64_t now)
{
    while (s->rr_tail >= 0)
    {
        Stream* st = &s->st[s->st[s->rr_tail].rr_next];
        Msg* m = st->queue;
        if (!m->abandoned && m->expire_us && now >= m->expire_us) { abandon(s, m); advance_abandoned(s); }   /* venceu na fila */
        if (m->abandoned || m->sent == m->n) { finish_msg(s); continue; }
        return m;
    }
    return NULL;
}

int wrtc_sctp_send(WrtcSctp* s, const WrtcSctpMessage* o, const void* data, size_t n, uint64_t now_us)
{
    if (!s || !o || (!data && n)) return WRTC_ERROR_ARGUMENT;
    if (!n) return WRTC_ERROR_ARGUMENT;                       /* DATA sem dado nao existe (o DataChannel usa os PPID de vazio) */
    if (n > s->c.max_message) return WRTC_ERROR_SUPPORT;
    if (s->state != WRTC_SCTP_ESTABLISHED) return WRTC_ERROR_STATE;
    if (o->stream >= s->par_streams) return WRTC_ERROR_ARGUMENT;
    Stream* st = stream(s, o->stream);
    if (!st) return WRTC_ERROR_MEMORY;
    if (st->closed) return WRTC_ERROR_STATE;
    Msg* m = (Msg*)wrtc_alloc_zero(sizeof *m);
    uint8_t* d = (uint8_t*)wrtc_alloc(n);
    if (!m || !d) { if (m) wrtc_free(m); if (d) wrtc_free(d); return WRTC_ERROR_MEMORY; }
    memcpy(d, data, n);
    m->data = d;
    m->n = n;
    m->stream = o->stream;
    m->ppid = o->ppid;
    m->is_unordered = (uint8_t)(o->is_unordered != 0);
    m->max_rtx = s->par_fwd ? o->max_retransmissions : -1;     /* sem FORWARD-TSN do outro lado, tudo e confiavel */
    m->expire_us = s->par_fwd && o->life_ms ? now_us + (uint64_t)o->life_ms * 1000u : 0;
    if (st->queue_tail) st->queue_tail->next = m;
    else st->queue = m;
    st->queue_tail = m;
    s->n_queue++;
    ring_put(s, o->stream);
    st->na_queue += n;
    st->pending += n;
    s->pending += n;
    return WRTC_OK;
}

/* Corta o proximo pedaco da fila (TSN novo). NULL se a fila acabou ou nao ha onde guardar. */
static Chunk* cut(WrtcSctp* s, uint64_t now)
{
    Msg* m = next_msg(s, now);
    if (m)
    {
        if ((uint32_t)(s->next_tsn - s->cum_ack) >= s->flight_cap - 1 && grow_flight(s) != WRTC_OK) return NULL;
        Stream* st = stream(s, m->stream);
        if (!m->has_ssn) { m->has_ssn = 1; m->ssn = m->is_unordered ? 0 : st->ssn_output++; }
        size_t k = m->n - m->sent;
        if (k > max_frag(s)) k = max_frag(s);
        Chunk* p = chunk_at(s, s->next_tsn);
        memset(p, 0, sizeof *p);
        p->tsn = s->next_tsn++;
        p->m = m;
        p->pos = (uint32_t)m->sent;
        p->n = (uint16_t)k;
        p->flags = (uint8_t)((m->sent == 0 ? F_B : 0) | (m->sent + k == m->n ? F_E : 0) | (m->is_unordered ? F_U : 0));
        p->state = 1;
        p->marked = 1;                                       /* ainda nao saiu */
        m->sent += k;
        m->alive++;
        st->na_queue -= k;
        if (m->sent == m->n) finish_msg(s);               /* inteira: a vez passa */
        return p;
    }
    return NULL;
}

/* Tamanho do proximo pedaco da fila (0 = nada), limpando as mensagens vencidas ou abandonadas da frente. */
static size_t next_size(WrtcSctp* s, uint64_t now)
{
    Msg* m = next_msg(s, now);
    if (!m) return 0;
    size_t k = m->n - m->sent;
    return k > max_frag(s) ? max_frag(s) : k;
}

static int put_data(Pac* pk, const Chunk* p)
{
    uint8_t* c = chunk(pk, CH_DATA, p->flags, 12 + p->n);
    if (!c) return 0;
    wrtc_put_be32(c, p->tsn);
    wrtc_put_be16(c + 4, p->m->stream);
    wrtc_put_be16(c + 6, p->m->ssn);
    wrtc_put_be32(c + 8, p->m->ppid);
    memcpy(c + 12, p->m->data + p->pos, p->n);
    return 1;
}

/* ------------------------------------------------------------------ saida */

static void put_sack(WrtcSctp* s, Pac* pk)
{
    uint16_t lac[MAX_GAPS][2];
    int n_lac = 0;
    /* lacunas acima do cumulativo */
    for (uint32_t t = s->cum_rec + 1; tsn_smallest_equal(t, s->largest_rec) && n_lac < MAX_GAPS; t++)
    {
        if (!bit(s, t)) continue;
        uint32_t a = t;
        while (tsn_smallest(t, s->largest_rec) && bit(s, t + 1)) t++;
        lac[n_lac][0] = (uint16_t)(a - s->cum_rec);
        lac[n_lac][1] = (uint16_t)(t - s->cum_rec);
        n_lac++;
    }
    size_t body = 12 + 4 * (size_t)n_lac + 4 * (size_t)s->n_dups;
    while (body + 4 > avail(pk) && (s->n_dups || n_lac)) { if (s->n_dups) s->n_dups--; else n_lac--; body = 12 + 4 * (size_t)n_lac + 4 * (size_t)s->n_dups; }
    uint8_t* c = chunk(pk, CH_SACK, 0, body);
    if (!c) return;
    uint32_t window = s->used < s->c.window ? s->c.window - (uint32_t)s->used : 0;
    wrtc_put_be32(c, s->cum_rec);
    wrtc_put_be32(c + 4, window);
    s->window_announced = window;
    wrtc_put_be16(c + 8, (uint16_t)n_lac);
    wrtc_put_be16(c + 10, (uint16_t)s->n_dups);
    for (int i = 0; i < n_lac; i++) { wrtc_put_be16(c + 12 + 4 * i, lac[i][0]); wrtc_put_be16(c + 14 + 4 * i, lac[i][1]); }
    for (int i = 0; i < s->n_dups; i++) wrtc_put_be32(c + 12 + 4 * n_lac + 4 * i, s->dups[i]);
    s->n_dups = 0;
    s->sack_due = 0;
    s->packets_without_sack = 0;
    s->t_sack = 0;
}

static void put_fwd(WrtcSctp* s, Pac* pk)
{
    /* novo cumulativo + o ultimo SSN pulado de cada stream ordenado */
    uint16_t ids[64], ssns[64];
    int k = 0;
    for (uint32_t t = s->cum_ack + 1; tsn_smallest_equal(t, s->early) && k < 64; t++)
    {
        Chunk* p = chunk_at(s, t);
        if (p->state != 3 || !p->m || p->m->is_unordered) continue;
        int j = 0;
        while (j < k && ids[j] != p->m->stream) j++;
        if (j == k) { ids[k] = p->m->stream; k++; }
        ssns[j] = p->m->ssn;
    }
    uint8_t* c = chunk(pk, CH_FWD_TSN, 0, 4 + 4 * (size_t)k);
    if (!c) return;
    wrtc_put_be32(c, s->early);
    for (int j = 0; j < k; j++) { wrtc_put_be16(c + 4 + 4 * j, ids[j]); wrtc_put_be16(c + 6 + 4 * j, ssns[j]); }
    s->fwd_due = 0;
    s->ct.forward_tsn++;
}

static size_t close_packet(WrtcSctp* s, Pac* pk, uint32_t tag)
{
    wrtc_put_be16(pk->b, s->c.local_port);
    wrtc_put_be16(pk->b + 2, s->c.port_remote);
    wrtc_put_be32(pk->b + 4, tag);
    memset(pk->b + 8, 0, 4);
    uint32_t crc = wrtc_crc32c(0, pk->b, pk->n);
    pk->b[8] = (uint8_t)crc;                                 /* little-endian (RFC 9260 apendice B) */
    pk->b[9] = (uint8_t)(crc >> 8);
    pk->b[10] = (uint8_t)(crc >> 16);
    pk->b[11] = (uint8_t)(crc >> 24);
    s->ct.packets_sent++;
    return pk->n;
}

int wrtc_sctp_next_send(WrtcSctp* s, uint8_t* buf, size_t cap, uint64_t now_us)
{
    if (!s || !buf) return WRTC_ERROR_ARGUMENT;
    if (cap < 64) return WRTC_ERROR_SHORT;
    Pac pk;
    pk.b = buf;
    pk.cap = cap < s->c.mtu ? cap : s->c.mtu;
    pk.n = CAB_COMMON;
    uint8_t* c;
    /* os que vao sozinhos no pacote */
    if (s->abort_due)
    {
        s->abort_due = 0;
        if (!chunk(&pk, CH_ABORT, 0, 0)) return 0;
        return (int)close_packet(s, &pk, s->tag_par);
    }
    if (s->n_init_ack)
    {
        uint32_t tag = s->tag_init_ack;
        c = chunk(&pk, CH_INIT_ACK, 0, s->n_init_ack);
        if (!c) return WRTC_ERROR_SHORT;
        memcpy(c, s->init_ack, s->n_init_ack);
        s->n_init_ack = 0;
        return (int)close_packet(s, &pk, tag);
    }
    if (s->init_due)
    {
        uint8_t tmp[64];
        size_t ni = init_build(s, tmp, NULL, 0);
        c = chunk(&pk, CH_INIT, 0, ni);
        if (!c) return WRTC_ERROR_SHORT;
        memcpy(c, tmp, ni);
        s->init_due = 0;
        return (int)close_packet(s, &pk, 0);
    }
    if (s->shutdown_complete_due)
    {
        int reflected = s->complete_reflected;
        s->shutdown_complete_due = s->complete_reflected = 0;
        chunk(&pk, CH_SHUTDOWN_COMPLETE, (uint8_t)(reflected ? 1 : 0), 0);   /* T: a etiqueta e a do proprio destino */
        return (int)close_packet(s, &pk, reflected ? s->my_tag : s->tag_par);
    }
    if (s->state == WRTC_SCTP_CLOSED || s->state == WRTC_SCTP_ABORTED || s->state == WRTC_SCTP_COOKIE_WAIT) return 0;
    /* controle que vai junto */
    if (s->cookie_echo_due)
    {
        c = chunk(&pk, CH_COOKIE_ECHO, 0, s->n_cookie);
        if (!c) return WRTC_ERROR_SHORT;
        memcpy(c, s->cookie, s->n_cookie);
        s->cookie_echo_due = 0;
    }
    if (s->cookie_ack_due && chunk(&pk, CH_COOKIE_ACK, 0, 0)) s->cookie_ack_due = 0;
    if (s->sack_due == 2 || (s->sack_due == 1 && now_us >= s->t_sack)) put_sack(s, &pk);
    if (s->n_hb_eco && (c = chunk(&pk, CH_HB_ACK, 0, s->n_hb_eco)) != NULL) { memcpy(c, s->hb_eco, s->n_hb_eco); s->n_hb_eco = 0; }
    if (s->hb_due && (c = chunk(&pk, CH_HB, 0, 20)) != NULL)
    {
        wrtc_put_be16(c, P_HB_INFO);
        wrtc_put_be16(c + 2, 20);
        for (int i = 0; i < 8; i++) { c[4 + i] = (uint8_t)(s->hb_nonce >> (56 - 8 * i)); c[12 + i] = (uint8_t)(now_us >> (56 - 8 * i)); }
        s->hb_due = 0;
        s->ct.heartbeats++;
    }
    if (s->shutdown_due && (c = chunk(&pk, CH_SHUTDOWN, 0, 4)) != NULL) { wrtc_put_be32(c, s->cum_rec); s->shutdown_due = 0; }
    if (s->shutdown_ack_due && chunk(&pk, CH_SHUTDOWN_ACK, 0, 0)) s->shutdown_ack_due = 0;
    if (s->reconfig_resp_due && (c = chunk(&pk, CH_RECONFIG, 0, 12)) != NULL) { memcpy(c, s->reconfig_resp, 12); s->reconfig_resp_due = 0; }
    try_request_reset(s, now_us);                           /* a fila do stream pode ter esvaziado no envio anterior */
    if (s->n_reconfig_req && s->t_reconfig && now_us >= s->t_reconfig && (c = chunk(&pk, CH_RECONFIG, 0, s->n_reconfig_req)) != NULL)
    {
        memcpy(c, s->reconfig_req, s->n_reconfig_req);
        s->t_reconfig = now_us + s->rto;
    }
    if (s->fwd_due) { put_fwd(s, &pk); if (!s->t3) s->t3 = now_us + s->rto; }
    /* dados: retransmissao primeiro, depois novos, dentro das janelas */
    int can_send_data = s->state == WRTC_SCTP_ESTABLISHED || s->state == WRTC_SCTP_SHUTDOWN_PENDING || s->state == WRTC_SCTP_SHUTDOWN_RECEIVED;
    int left_datum = 0;
    if (can_send_data)
    {
        int remain = 0;
        for (uint32_t t = s->cum_ack + 1; s->ha_marked && tsn_smallest(t, s->next_tsn); t++)
        {
            Chunk* p = chunk_at(s, t);
            if (p->state != 1 || !p->marked || p->sent_us == 0) continue;   /* so os que ja sairam uma vez */
            if (expired(p->m, p->rtx + 1, now_us)) { abandon(s, p->m); advance_abandoned(s); continue; }
            if (!p->fast && s->em_flight >= s->cwnd) { remain = 1; break; }
            if (avail(&pk) < CAB_DATA + (((size_t)p->n + 3) & ~(size_t)3)) { remain = 1; break; }
            put_data(&pk, p);
            if (p->fast) s->ct.retransmissions_fast++;   /* conta o que saiu de fato */
            p->marked = 0;
            p->rtx++;
            p->faltas = 0;
            p->fast = 0;
            p->sent_us = now_us;
            s->em_flight += p->n;
            left_datum = 1;
        }
        if (!remain) s->ha_marked = 0;                     /* passada inteira: nada mais esperando */
        if (s->fwd_due) put_fwd(s, &pk);
        if (tsn_smallest(s->cum_ack, s->early) && !s->t3) s->t3 = now_us + s->rto;   /* o FORWARD-TSN tambem se repete */
        for (;;)
        {
            /* dado novo: janela de congestionamento e a do outro lado (sem nada em voo, deixa sondar) */
            size_t k = next_size(s, now_us);
            if (!k || s->em_flight >= s->cwnd) break;
            if (s->em_flight && s->rwnd_par < k) break;
            if (avail(&pk) < CAB_DATA + ((k + 3) & ~(size_t)3)) break;   /* CAB_DATA ja inclui o cabecalho do chunk */
            Chunk* p = cut(s, now_us);
            if (!p) break;
            put_data(&pk, p);
            p->marked = 0;
            p->sent_us = now_us;
            s->em_flight += p->n;
            s->rwnd_par = s->rwnd_par > p->n ? s->rwnd_par - p->n : 0;
            s->ct.data_sent++;
            left_datum = 1;
        }
        if (left_datum && !s->t3) s->t3 = now_us + s->rto;
    }
    if (pk.n == CAB_COMMON) return 0;
    if (left_datum) s->last_activity = now_us;
    if (s->state == WRTC_SCTP_SHUTDOWN_PENDING || s->state == WRTC_SCTP_SHUTDOWN_RECEIVED) maybe_shutdown(s, now_us);
    return (int)close_packet(s, &pk, s->tag_par);
}

/* ------------------------------------------------------------------ temporizadores */

static void t3_expire(WrtcSctp* s, uint64_t now)
{
    /* 6.3.3: dobra o RTO, janela de 1 MTU, tudo o que esta em voo volta a sair */
    s->ct.retransmissions_t3++;
    s->rto = s->rto * 2 > (uint64_t)s->c.rto_max_ms * 1000u ? (uint64_t)s->c.rto_max_ms * 1000u : s->rto * 2;
    s->ssthresh = s->cwnd / 2 > 4 * s->c.mtu ? s->cwnd / 2 : 4 * s->c.mtu;
    s->cwnd = s->c.mtu;
    s->partial = 0;
    s->fast = 0;
    for (uint32_t t = s->cum_ack + 1; tsn_smallest(t, s->next_tsn); t++)
    {
        Chunk* p = chunk_at(s, t);
        if (p->state != 1 || p->marked || !p->sent_us) continue;
        p->marked = 1;
        s->em_flight -= p->n;
        s->ha_marked = 1;
    }
    if (tsn_smallest(s->cum_ack, s->early)) s->fwd_due = 1;
    if (++s->errors > (int)s->c.max_retransmissions) { s->abort_due = 1; close_all(s, WRTC_SCTP_ABORTED, WRTC_SCTP_EV_ABORTED); return; }
    s->t3 = now + s->rto;
}

void wrtc_sctp_tick(WrtcSctp* s, uint64_t now_us)
{
    if (!s) return;
    if (s->t1 && now_us >= s->t1)
    {
        if (++s->n_t1 > MAX_T1) { close_all(s, WRTC_SCTP_ABORTED, WRTC_SCTP_EV_ABORTED); return; }
        s->rto = s->rto * 2 > (uint64_t)s->c.rto_max_ms * 1000u ? (uint64_t)s->c.rto_max_ms * 1000u : s->rto * 2;
        if (s->state == WRTC_SCTP_COOKIE_WAIT) s->init_due = 1;
        else if (s->state == WRTC_SCTP_COOKIE_ECHOED) s->cookie_echo_due = 1;
        s->t1 = now_us + s->rto;
    }
    if (s->t3 && now_us >= s->t3) t3_expire(s, now_us);
    if (s->t2 && now_us >= s->t2)
    {
        if (++s->errors > (int)s->c.max_retransmissions) { s->abort_due = 1; close_all(s, WRTC_SCTP_ABORTED, WRTC_SCTP_EV_ABORTED); return; }
        if (s->state == WRTC_SCTP_SHUTDOWN_SENT) s->shutdown_due = 1;
        else if (s->state == WRTC_SCTP_SHUTDOWN_ACK_SENT) s->shutdown_ack_due = 1;
        s->t2 = now_us + s->rto;
    }
    if (s->sack_due == 1 && now_us >= s->t_sack) s->sack_due = 2;
    if (s->state == WRTC_SCTP_ESTABLISHED)
    {
        if (s->hb_waiting && now_us >= s->hb_sent + s->rto)
        {
            s->hb_waiting = 0;
            if (++s->errors > (int)s->c.max_retransmissions) { s->abort_due = 1; close_all(s, WRTC_SCTP_ABORTED, WRTC_SCTP_EV_ABORTED); return; }
            s->t_hb = now_us;                               /* tenta de novo ja */
        }
        if (!s->hb_waiting && s->t_hb && now_us >= s->t_hb)
        {
            if (now_us - s->last_activity >= (uint64_t)s->c.heartbeat_ms * 1000u)
            {
                wrtc_random(&s->hb_nonce, sizeof s->hb_nonce);
                s->hb_due = 1;
                s->hb_waiting = 1;
                s->hb_sent = now_us;
            }
            s->t_hb = now_us + (uint64_t)s->c.heartbeat_ms * 1000u;
        }
        try_request_reset(s, now_us);
    }
}

uint64_t wrtc_sctp_deadline(const WrtcSctp* s)
{
    uint64_t p = UINT64_MAX;
    if (!s) return p;
    if (s->t1 && s->t1 < p) p = s->t1;
    if (s->t2 && s->t2 < p) p = s->t2;
    if (s->t3 && s->t3 < p) p = s->t3;
    if (s->sack_due == 1 && s->t_sack < p) p = s->t_sack;
    if (s->state == WRTC_SCTP_ESTABLISHED)
    {
        if (s->t_hb && s->t_hb < p) p = s->t_hb;
        if (s->hb_waiting && s->hb_sent + s->rto < p) p = s->hb_sent + s->rto;
        if (s->n_reconfig_req && s->t_reconfig && s->t_reconfig < p) p = s->t_reconfig;
    }
    return p;
}

/* ------------------------------------------------------------------ eventos e fechamento */

int wrtc_sctp_next_event(WrtcSctp* s, WrtcSctpEvent* e)
{
    if (!s || !e) return WRTC_ERROR_ARGUMENT;
    if (s->ev_current) { wrtc_free(s->ev_current); s->ev_current = NULL; }
    memset(e, 0, sizeof *e);
    if (!s->ev_n) return 0;
    Ev* x = &s->ev[s->ev_ini];
    s->ev_ini = (s->ev_ini + 1) % s->ev_cap;
    s->ev_n--;
    e->type = x->type;
    e->stream = x->stream;
    e->ppid = x->ppid;
    e->is_unordered = x->is_unordered;
    e->data = x->data;
    e->n = x->n;
    if (x->data)
    {
        s->ev_current = x->data;
        if (s->used >= x->n) s->used -= x->n;
        /* a janela reabriu (passou da metade): avisa, senao o outro lado so sonda pelo T3 */
        uint32_t window = s->used < s->c.window ? s->c.window - (uint32_t)s->used : 0;
        if (s->window_announced < s->c.window / 2 && window >= s->c.window / 2 && s->state >= WRTC_SCTP_ESTABLISHED) s->sack_due = 2;
    }
    return 1;
}

int wrtc_sctp_close(WrtcSctp* s, uint64_t now_us)
{
    if (!s) return WRTC_ERROR_ARGUMENT;
    if (s->state != WRTC_SCTP_ESTABLISHED) return WRTC_ERROR_STATE;
    s->state = WRTC_SCTP_SHUTDOWN_PENDING;
    maybe_shutdown(s, now_us);
    return WRTC_OK;
}

int wrtc_sctp_aborta(WrtcSctp* s, uint64_t now_us)
{
    (void)now_us;
    if (!s) return WRTC_ERROR_ARGUMENT;
    if (s->state == WRTC_SCTP_CLOSED || s->state == WRTC_SCTP_ABORTED) return WRTC_ERROR_STATE;
    s->abort_due = s->tag_par != 0;
    close_all(s, WRTC_SCTP_ABORTED, WRTC_SCTP_EV_ABORTED);
    return WRTC_OK;
}

uint32_t wrtc_sctp_next_tsn(const WrtcSctp* s)
{
    return s ? s->next_tsn : 0;
}
