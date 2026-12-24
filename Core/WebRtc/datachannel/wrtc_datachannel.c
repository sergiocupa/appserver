//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (datachannel): canais de dados e DCEP sobre o SCTP. Ver o .h.
//
//  Os eventos do SCTP sao lidos sob demanda, em wrtc_dc_next_event: o que e de protocolo
//  (DCEP, resets, abertura e fim da associacao) e tratado ali e pode virar eventos nossos numa
//  fila pequena (sem dados); a mensagem de dados vai direto para quem chamou, apontando para o
//  buffer do proprio SCTP (sem copia). Assim a janela de recepcao do SCTP continua refletindo o
//  quanto a aplicacao le.

#include "datachannel/wrtc_datachannel.h"
#include "base/wrtc_bytes.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcDc");

/* PPID (RFC 8831 8; RFC 8832 8.1) */
enum { PPID_DCEP = 50, PPID_TEXT = 51, PPID_BINARY = 53, PPID_TEXT_EMPTY = 56, PPID_BINARY_EMPTY = 57 };
/* DCEP (RFC 8832 5) */
enum { DCEP_ACK = 0x02, DCEP_OPEN = 0x03 };
#define TYPE_NOT_ORDERED 0x80
#define OPEN_FIXED 12

typedef struct Channel
{
    uint16_t             id;
    uint8_t              state;          /* WrtcDcState */
    uint8_t              our, negotiated, ack, unordered;
    uint8_t              output_cleared, input_cleared, above;
    WrtcDcReliability conf;
    uint32_t             parametro;
    uint16_t             priority;
    size_t               threshold;
    char*                label;
    char*                protocol;
    size_t               n_label, n_protocol;
} Channel;

typedef struct Ev { WrtcDcEv type; uint16_t channel; uint8_t fresh, aborted; } Ev;

struct WrtcDc
{
    WrtcDcConfig     c;
    WrtcSctp*        s;
    int              connected, closed;
    uint64_t         now;               /* o ultimo relogio recebido (os eventos sao tratados com ele) */
    Channel**          channels;              /* por id */
    uint32_t         n_channels;            /* tamanho do vetor */
    uint16_t*        above;               /* ids com a fila acima do limiar */
    int              n_above, cap_above;
    Ev*              ev;
    int              ev_ini, ev_n, ev_cap;
    WrtcDcCounters ct;
};

/* ------------------------------------------------------------------ utilitarios */

static int put_event(WrtcDc* d, WrtcDcEv type, uint16_t channel, int fresh, int aborted)
{
    if (d->ev_n == d->ev_cap)
    {
        int cap = d->ev_cap ? d->ev_cap * 2 : 16;
        Ev* v = (Ev*)wrtc_alloc(sizeof(Ev) * (size_t)cap);
        if (!v) return WRTC_ERROR_MEMORY;
        for (int i = 0; i < d->ev_n; i++) v[i] = d->ev[(d->ev_ini + i) % d->ev_cap];
        if (d->ev) wrtc_free(d->ev);
        d->ev = v;
        d->ev_cap = cap;
        d->ev_ini = 0;
    }
    Ev* e = &d->ev[(d->ev_ini + d->ev_n) % d->ev_cap];
    e->type = type;
    e->channel = channel;
    e->fresh = (uint8_t)fresh;
    e->aborted = (uint8_t)aborted;
    d->ev_n++;
    return WRTC_OK;
}

static Channel* channel(const WrtcDc* d, uint16_t id) { return id < d->n_channels ? d->channels[id] : NULL; }

static char* copy_text(const char* t, size_t n)
{
    char* c = (char*)wrtc_alloc(n + 1);
    if (!c) return NULL;
    if (n) memcpy(c, t, n);
    c[n] = 0;
    return c;
}

static Channel* new_channel(WrtcDc* d, uint16_t id, const char* label, size_t n_rot, const char* protocol, size_t n_prot)
{
    if (id >= d->n_channels)
    {
        uint32_t n = d->n_channels ? d->n_channels : 16;
        while (n <= id) n *= 2;
        if (n > 65536) n = 65536;
        Channel** v = (Channel**)wrtc_alloc_zero(sizeof(Channel*) * n);
        if (!v) return NULL;
        if (d->channels) { memcpy(v, d->channels, sizeof(Channel*) * d->n_channels); wrtc_free(d->channels); }
        d->channels = v;
        d->n_channels = n;
    }
    Channel* c = (Channel*)wrtc_alloc_zero(sizeof *c);
    if (!c) return NULL;
    c->label = copy_text(label, n_rot);
    c->protocol = copy_text(protocol, n_prot);
    if (!c->label || !c->protocol)
    {
        if (c->label) wrtc_free(c->label);
        if (c->protocol) wrtc_free(c->protocol);
        wrtc_free(c);
        return NULL;
    }
    c->id = id;
    c->n_label = n_rot;
    c->n_protocol = n_prot;
    c->priority = 256;
    d->channels[id] = c;
    return c;
}

static void remove_above(WrtcDc* d, uint16_t id)
{
    for (int i = 0; i < d->n_above; i++)
        if (d->above[i] == id) { d->above[i] = d->above[--d->n_above]; return; }
}

/* O canal some (o id fica livre) e avisa. */
static void channel_close(WrtcDc* d, Channel* c)
{
    uint16_t id = c->id;
    if (c->above) remove_above(d, id);
    d->channels[id] = NULL;
    wrtc_free(c->label);
    wrtc_free(c->protocol);
    wrtc_free(c);
    d->ct.closed_count++;
    put_event(d, WRTC_DC_EV_CLOSED, id, 0, 0);
}

/* Mensagem SCTP do canal (DCEP ou dado), com a confiabilidade dele. */
static int send_msg(WrtcDc* d, Channel* c, uint32_t ppid, int control, const void* data, size_t n, uint64_t now)
{
    WrtcSctpMessage m;
    memset(&m, 0, sizeof m);
    m.stream = c->id;
    m.ppid = ppid;
    m.max_retransmissions = -1;
    if (!control)
    {
        /* quem abriu manda ordenado ate o ACK (RFC 8832 6) */
        m.is_unordered = c->unordered && (c->ack || !c->our);
        if (c->conf == WRTC_DC_BY_RETRANSMISSIONS) m.max_retransmissions = (int)(c->parametro > 0x7FFFFFFF ? 0x7FFFFFFF : c->parametro);
        if (c->conf == WRTC_DC_BY_TIME) m.life_ms = c->parametro ? c->parametro : 1;
    }
    return wrtc_sctp_send(d->s, &m, data, n, now);
}

/* DATA_CHANNEL_OPEN (RFC 8832 5.1) do nosso canal. */
static int send_open(WrtcDc* d, Channel* c, uint64_t now)
{
    size_t n = OPEN_FIXED + c->n_label + c->n_protocol;
    uint8_t* b = (uint8_t*)wrtc_alloc(n);
    if (!b) return WRTC_ERROR_MEMORY;
    b[0] = DCEP_OPEN;
    b[1] = (uint8_t)((c->unordered ? TYPE_NOT_ORDERED : 0) | (uint8_t)c->conf);
    wrtc_put_be16(b + 2, c->priority);
    wrtc_put_be32(b + 4, c->conf == WRTC_DC_RELIABLE ? 0 : c->parametro);
    wrtc_put_be16(b + 8, (uint16_t)c->n_label);
    wrtc_put_be16(b + 10, (uint16_t)c->n_protocol);
    if (c->n_label) memcpy(b + OPEN_FIXED, c->label, c->n_label);
    if (c->n_protocol) memcpy(b + OPEN_FIXED + c->n_label, c->protocol, c->n_protocol);
    int r = send_msg(d, c, PPID_DCEP, 1, b, n, now);
    wrtc_free(b);
    return r;
}

/* O canal nosso fica aberto: com DCEP, o OPEN entra na fila (e o que vier depois vai atras dele). */
static void activated(WrtcDc* d, Channel* c, uint64_t now)
{
    if (!c->negotiated && send_open(d, c, now) != WRTC_OK)
    {
        channel_close(d, c);                                    /* id alem dos streams combinados, ou sem memoria */
        return;
    }
    c->state = WRTC_DC_OPEN;
    d->ct.abertos++;
    put_event(d, WRTC_DC_EV_OPEN, c->id, 0, 0);
}

/* ------------------------------------------------------------------ criacao */

WrtcDc* wrtc_dc_create(const WrtcDcConfig* c, uint64_t now_us)
{
    WrtcDc* d = (WrtcDc*)wrtc_alloc_zero(sizeof *d);
    if (!d) return NULL;
    wrtc_counter_add(&g_alive);
    if (c) d->c = *c;
    if (!d->c.max_message_remote) d->c.max_message_remote = 65536;
    d->s = wrtc_sctp_create(&d->c.sctp, now_us);
    if (!d->s) { wrtc_dc_destroy(d); return NULL; }
    return d;
}

void wrtc_dc_destroy(WrtcDc* d)
{
    if (!d) return;
    for (uint32_t i = 0; i < d->n_channels; i++)
        if (d->channels[i]) { wrtc_free(d->channels[i]->label); wrtc_free(d->channels[i]->protocol); wrtc_free(d->channels[i]); }
    if (d->channels) wrtc_free(d->channels);
    if (d->above) wrtc_free(d->above);
    if (d->ev) wrtc_free(d->ev);
    wrtc_sctp_destroy(d->s);
    wrtc_free(d);
    wrtc_counter_remove(&g_alive);
}

static void clock_rate(WrtcDc* d, uint64_t now) { if (now > d->now) d->now = now; }

int wrtc_dc_connect(WrtcDc* d, uint64_t now_us)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    clock_rate(d, now_us);
    return wrtc_sctp_connect(d->s, now_us);
}

int wrtc_dc_receive(WrtcDc* d, const uint8_t* p, size_t n, uint64_t now_us)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    clock_rate(d, now_us);
    return wrtc_sctp_receive(d->s, p, n, now_us);
}

void wrtc_dc_tick(WrtcDc* d, uint64_t now_us)
{
    if (!d) return;
    clock_rate(d, now_us);
    wrtc_sctp_tick(d->s, now_us);
}
uint64_t wrtc_dc_deadline(const WrtcDc* d) { return d ? wrtc_sctp_deadline(d->s) : UINT64_MAX; }
const WrtcDcCounters* wrtc_dc_counters(const WrtcDc* d) { return d ? &d->ct : NULL; }
const WrtcSctp* wrtc_dc_sctp(const WrtcDc* d) { return d ? d->s : NULL; }

int wrtc_dc_next_send(WrtcDc* d, uint8_t* buf, size_t cap, uint64_t now_us)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    clock_rate(d, now_us);
    int n = wrtc_sctp_next_send(d->s, buf, cap, now_us);
    /* bufferedamountlow: as filas so baixam quando o SCTP corta pedacos, aqui */
    for (int i = 0; i < d->n_above;)
    {
        Channel* c = channel(d, d->above[i]);
        if (c && wrtc_sctp_stream_queued(d->s, c->id) > c->threshold) { i++; continue; }
        if (c) { c->above = 0; put_event(d, WRTC_DC_EV_QUEUE_LOW, c->id, 0, 0); }
        d->above[i] = d->above[--d->n_above];
    }
    return n;
}

/* ------------------------------------------------------------------ canais */

static int id_free(const WrtcDc* d)
{
    uint32_t limit = d->c.sctp.streams ? d->c.sctp.streams : 65535;
    for (uint32_t id = d->c.dtls_client ? 0u : 1u; id < limit; id += 2)
        if (!channel(d, (uint16_t)id)) return (int)id;
    return WRTC_ERROR_MEMORY;
}

int wrtc_dc_open(WrtcDc* d, const WrtcDcChannelConfig* cc, uint64_t now_us)
{
    if (!d || !cc) return WRTC_ERROR_ARGUMENT;
    clock_rate(d, now_us);
    if (d->closed) return WRTC_ERROR_STATE;
    if ((unsigned)cc->reliability > WRTC_DC_BY_TIME) return WRTC_ERROR_ARGUMENT;
    const char* rot = cc->label ? cc->label : "";
    const char* prot = cc->protocol ? cc->protocol : "";
    size_t nr = strlen(rot), np = strlen(prot);
    if (nr > 0xFFFF || np > 0xFFFF) return WRTC_ERROR_ARGUMENT;
    int id;
    if (cc->negotiated)
    {
        if (channel(d, cc->id) || cc->id == 0xFFFF) return WRTC_ERROR_ARGUMENT;
        id = cc->id;
    }
    else if ((id = id_free(d)) < 0) return id;
    Channel* c = new_channel(d, (uint16_t)id, rot, nr, prot, np);
    if (!c) return WRTC_ERROR_MEMORY;
    c->state = WRTC_DC_OPENING;
    c->our = 1;
    c->negotiated = (uint8_t)(cc->negotiated != 0);
    c->ack = c->negotiated;                                    /* sem DCEP nao ha ACK a esperar */
    c->unordered = (uint8_t)(cc->unordered != 0);
    c->conf = cc->reliability;
    c->parametro = cc->reliability == WRTC_DC_RELIABLE ? 0 : cc->parametro;
    if (cc->priority) c->priority = cc->priority;
    if (d->connected) activated(d, c, now_us);
    return id;
}

int wrtc_dc_send(WrtcDc* d, uint16_t id, int binary, const void* data, size_t n, uint64_t now_us)
{
    if (!d || (!data && n)) return WRTC_ERROR_ARGUMENT;
    clock_rate(d, now_us);
    Channel* c = channel(d, id);
    if (!c || c->state != WRTC_DC_OPEN) return WRTC_ERROR_STATE;
    if (n > d->c.max_message_remote) return WRTC_ERROR_SUPPORT;
    static const uint8_t ZERO = 0;
    uint32_t ppid = binary ? (n ? PPID_BINARY : PPID_BINARY_EMPTY) : (n ? PPID_TEXT : PPID_TEXT_EMPTY);
    int r = send_msg(d, c, ppid, 0, n ? data : &ZERO, n ? n : 1, now_us);
    if (r != WRTC_OK) return r;
    d->ct.messages_sent++;
    d->ct.bytes_sent += (long long)n;
    if (!c->above && wrtc_sctp_stream_queued(d->s, id) > c->threshold)
    {
        if (d->n_above == d->cap_above)
        {
            int cap = d->cap_above ? d->cap_above * 2 : 8;
            uint16_t* v = (uint16_t*)wrtc_alloc(sizeof(uint16_t) * (size_t)cap);
            if (!v) return WRTC_OK;                           /* so o aviso deixa de vir */
            if (d->above) { memcpy(v, d->above, sizeof(uint16_t) * (size_t)d->n_above); wrtc_free(d->above); }
            d->above = v;
            d->cap_above = cap;
        }
        d->above[d->n_above++] = id;
        c->above = 1;
    }
    return WRTC_OK;
}

int wrtc_dc_close(WrtcDc* d, uint16_t id, uint64_t now_us)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    clock_rate(d, now_us);
    Channel* c = channel(d, id);
    if (!c) return WRTC_ERROR_STATE;
    if (c->state == WRTC_DC_CLOSING) return WRTC_OK;
    if (c->state == WRTC_DC_OPENING) { channel_close(d, c); return WRTC_OK; }   /* o OPEN nem saiu */
    c->state = WRTC_DC_CLOSING;
    int r = wrtc_sctp_reset(d->s, &id, 1, now_us);
    if (r == WRTC_ERROR_SUPPORT) channel_close(d, c);            /* o outro lado nao tem reset: fecha so aqui */
    return r == WRTC_ERROR_SUPPORT ? WRTC_OK : r;
}

int wrtc_dc_shutdown(WrtcDc* d, int do_abort, uint64_t now_us)
{
    if (!d) return WRTC_ERROR_ARGUMENT;
    clock_rate(d, now_us);
    return do_abort ? wrtc_sctp_aborta(d->s, now_us) : wrtc_sctp_close(d->s, now_us);
}

size_t wrtc_dc_queued(const WrtcDc* d, uint16_t id)
{
    return d && channel(d, id) ? wrtc_sctp_stream_queued(d->s, id) : 0;
}

int wrtc_dc_threshold(WrtcDc* d, uint16_t id, size_t bytes)
{
    Channel* c = d ? channel(d, id) : NULL;
    if (!c) return WRTC_ERROR_STATE;
    c->threshold = bytes;
    return WRTC_OK;
}

int wrtc_dc_info(const WrtcDc* d, uint16_t id, WrtcDcInfo* o)
{
    if (!d || !o) return WRTC_ERROR_ARGUMENT;
    memset(o, 0, sizeof *o);
    const Channel* c = channel(d, id);
    if (!c) return WRTC_ERROR_STATE;
    o->state = (WrtcDcState)c->state;
    o->our = c->our;
    o->ack = c->ack;
    o->unordered = c->unordered;
    o->negotiated = c->negotiated;
    o->reliability = c->conf;
    o->parametro = c->parametro;
    o->priority = c->priority;
    o->label = c->label;
    o->protocol = c->protocol;
    return WRTC_OK;
}

/* ------------------------------------------------------------------ eventos do SCTP */

/* DATA_CHANNEL_OPEN do outro lado: cria o canal e responde com o ACK. */
static void receive_open(WrtcDc* d, uint16_t id, const uint8_t* b, size_t n, uint64_t now)
{
    if (n < OPEN_FIXED) { d->ct.dcep_invalid++; return; }
    uint8_t type = b[1];
    uint16_t prio = wrtc_be16(b + 2), nr = wrtc_be16(b + 8), np = wrtc_be16(b + 10);
    uint32_t param = wrtc_be32(b + 4);
    WrtcDcReliability conf = (WrtcDcReliability)(type & 0x7F);
    if ((type & 0x7F) > WRTC_DC_BY_TIME || OPEN_FIXED + (size_t)nr + np > n || channel(d, id)) { d->ct.dcep_invalid++; return; }
    Channel* c = new_channel(d, id, (const char*)b + OPEN_FIXED, nr, (const char*)b + OPEN_FIXED + nr, np);
    if (!c) return;
    c->state = WRTC_DC_OPEN;
    c->unordered = (type & TYPE_NOT_ORDERED) != 0;
    c->conf = conf;
    c->parametro = conf == WRTC_DC_RELIABLE ? 0 : param;
    c->priority = prio;
    c->ack = 1;
    static const uint8_t ACK = DCEP_ACK;
    if (send_msg(d, c, PPID_DCEP, 1, &ACK, 1, now) != WRTC_OK) { channel_close(d, c); return; }
    d->ct.opened_by_peer++;
    put_event(d, WRTC_DC_EV_OPEN, id, 1, 0);
}

static void receive_dcep(WrtcDc* d, uint16_t id, const uint8_t* b, size_t n, uint64_t now)
{
    if (!n) { d->ct.dcep_invalid++; return; }
    if (b[0] == DCEP_OPEN) { receive_open(d, id, b, n, now); return; }
    Channel* c = channel(d, id);
    if (b[0] == DCEP_ACK && n == 1 && c && c->our && !c->negotiated) { c->ack = 1; return; }
    d->ct.dcep_invalid++;
}

/* Um sentido do canal foi zerado; com os dois, ele fecha. */
static void direction_reset(WrtcDc* d, uint16_t id, int input, uint64_t now)
{
    Channel* c = channel(d, id);
    if (!c) return;
    if (input)
    {
        c->input_cleared = 1;
        if (c->state != WRTC_DC_CLOSING)
        {
            /* o outro lado fechou: zera o nosso sentido tambem (RFC 8831 6.7) */
            c->state = WRTC_DC_CLOSING;
            put_event(d, WRTC_DC_EV_CLOSING, id, 0, 0);
            if (wrtc_sctp_reset(d->s, &id, 1, now) != WRTC_OK) c->output_cleared = 1;
        }
    }
    else c->output_cleared = 1;
    if (c->input_cleared && c->output_cleared) channel_close(d, c);
}

static void association_closed(WrtcDc* d, int aborted)
{
    if (d->closed) return;
    d->closed = 1;
    d->connected = 0;
    for (uint32_t i = 0; i < d->n_channels; i++) if (d->channels[i]) channel_close(d, d->channels[i]);
    put_event(d, WRTC_DC_EV_ASSOCIATION_CLOSED, 0, 0, aborted);
}

int wrtc_dc_next_event(WrtcDc* d, WrtcDcEvent* e)
{
    if (!d || !e) return WRTC_ERROR_ARGUMENT;
    memset(e, 0, sizeof *e);
    for (;;)
    {
        if (d->ev_n)
        {
            Ev* x = &d->ev[d->ev_ini];
            d->ev_ini = (d->ev_ini + 1) % d->ev_cap;
            d->ev_n--;
            e->type = x->type;
            e->channel = x->channel;
            e->fresh = x->fresh;
            e->aborted = x->aborted;
            return 1;
        }
        WrtcSctpEvent s;
        if (wrtc_sctp_next_event(d->s, &s) != 1) return 0;
        switch (s.type)
        {
            case WRTC_SCTP_EV_CONNECTED:
                d->connected = 1;
                put_event(d, WRTC_DC_EV_CONNECTED, 0, 0, 0);
                for (uint32_t i = 0; i < d->n_channels; i++)
                    if (d->channels[i] && d->channels[i]->state == WRTC_DC_OPENING) activated(d, d->channels[i], d->now);
                break;
            case WRTC_SCTP_EV_MESSAGE:
            {
                Channel* c = channel(d, s.stream);
                if (s.ppid == PPID_DCEP) { receive_dcep(d, s.stream, s.data, s.n, d->now); break; }
                int text = s.ppid == PPID_TEXT || s.ppid == PPID_TEXT_EMPTY;
                int empty = s.ppid == PPID_TEXT_EMPTY || s.ppid == PPID_BINARY_EMPTY;
                if (!c || c->state == WRTC_DC_OPENING || (!text && s.ppid != PPID_BINARY && s.ppid != PPID_BINARY_EMPTY)) { d->ct.discarded++; break; }
                if (c->our) c->ack = 1;                     /* dado do outro lado tambem confirma o OPEN */
                d->ct.messages_received++;
                d->ct.bytes_received += empty ? 0 : (long long)s.n;
                e->type = WRTC_DC_EV_MESSAGE;
                e->channel = s.stream;
                e->binary = !text;
                e->data = s.data;                           /* o buffer do SCTP vale ate a proxima leitura */
                e->n = empty ? 0 : s.n;
                return 1;
            }
            case WRTC_SCTP_EV_STREAM_RESET: direction_reset(d, s.stream, 1, d->now); break;
            case WRTC_SCTP_EV_RESET_DONE:     direction_reset(d, s.stream, 0, d->now); break;
            case WRTC_SCTP_EV_CLOSED:         association_closed(d, 0); break;
            case WRTC_SCTP_EV_ABORTED:        association_closed(d, 1); break;
            default: break;
        }
    }
}
