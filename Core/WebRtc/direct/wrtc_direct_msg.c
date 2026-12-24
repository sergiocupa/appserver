//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (direto): mensagens do canal de controle. Ver o .h.

#include "direct/wrtc_direct_msg.h"
#include "base/wrtc_bytes.h"
#include <string.h>

/* Abre a mensagem: cabecalho com o tamanho preenchido no fim. */
static void open_message(WrtcWriter* w, uint8_t* buf, size_t cap, uint8_t type)
{
    wrtc_writer_init(w, buf, cap);
    wrtc_write_u8(w, type);
    wrtc_write_u8(w, 0);
    wrtc_write_u16(w, 0);
}

static int do_close(WrtcWriter* w)
{
    if (w->error) return w->error;
    size_t body = w->pos - WRTC_DIRECT_HEADER;
    if (body > WRTC_DIRECT_BODY_MAX) return WRTC_ERROR_SUPPORT;
    wrtc_write_u16_at(w, 2, (uint16_t)body);
    return w->error ? w->error : (int)w->pos;
}

int wrtc_dmsg_hello(const WrtcDirectHello* m, uint8_t* buf, size_t cap)
{
    WrtcWriter w;
    if (!m || !buf || m->n_send < 0 || m->n_send > WRTC_DIRECT_MAX_FLOWS) return WRTC_ERROR_ARGUMENT;
    open_message(&w, buf, cap, WRTC_DMSG_HELLO);
    wrtc_write_u8(&w, m->version);
    wrtc_write_u8(&w, m->modes);
    wrtc_write_u8(&w, m->fec);
    wrtc_write_u16(&w, m->port_udp);
    wrtc_write_u32(&w, m->receive);
    wrtc_write_u8(&w, (uint8_t)m->n_send);
    for (int i = 0; i < m->n_send; i++)
    {
        wrtc_write_u8(&w, m->do_send[i].type);
        wrtc_write_u8(&w, m->do_send[i].format);
        wrtc_write_u8(&w, m->do_send[i].channels);
    }
    return do_close(&w);
}

int wrtc_dmsg_session(const WrtcDirectSessionMsg* m, uint8_t* buf, size_t cap)
{
    WrtcWriter w;
    if (!m || !buf || m->n_flows < 0 || m->n_flows > WRTC_DIRECT_MAX_FLOWS) return WRTC_ERROR_ARGUMENT;
    size_t ncname = 0;
    while (ncname < sizeof m->cname && m->cname[ncname]) ncname++;
    if (ncname > 32) return WRTC_ERROR_ARGUMENT;
    open_message(&w, buf, cap, WRTC_DMSG_SESSION);
    wrtc_write_u32(&w, m->id);
    wrtc_write_bytes(&w, m->secret, 16);
    wrtc_write_u8(&w, m->mode);
    wrtc_write_bytes(&w, m->server_key, 16);
    wrtc_write_bytes(&w, m->server_salt, 14);
    wrtc_write_bytes(&w, m->client_key, 16);
    wrtc_write_bytes(&w, m->client_salt, 14);
    wrtc_write_u16(&w, m->port_udp);
    wrtc_write_u8(&w, (uint8_t)ncname);
    wrtc_write_bytes(&w, m->cname, ncname);
    wrtc_write_u8(&w, m->ext_twcc);
    wrtc_write_u8(&w, m->ext_crc);
    wrtc_write_u8(&w, (uint8_t)m->n_flows);
    for (int i = 0; i < m->n_flows; i++)
    {
        const WrtcDirectFlow* f = &m->flows[i];
        wrtc_write_u8(&w, f->idx);
        wrtc_write_u8(&w, f->flow_dir);
        wrtc_write_u8(&w, f->type);
        wrtc_write_u8(&w, f->format);
        wrtc_write_u8(&w, f->pt);
        wrtc_write_u8(&w, f->channels);
        wrtc_write_u32(&w, f->ssrc);
        wrtc_write_u32(&w, f->clock_rate);
        wrtc_write_u8(&w, f->pt_rtx);
        wrtc_write_u32(&w, f->ssrc_rtx);
        wrtc_write_u8(&w, f->reference);
        wrtc_write_u8(&w, f->pt_fec);
        wrtc_write_u32(&w, f->ssrc_fec);
    }
    return do_close(&w);
}

int wrtc_dmsg_ready(uint8_t* buf, size_t cap)
{
    WrtcWriter w;
    if (!buf) return WRTC_ERROR_ARGUMENT;
    open_message(&w, buf, cap, WRTC_DMSG_READY);
    return do_close(&w);
}

int wrtc_dmsg_message(const void* data, size_t n, uint8_t* buf, size_t cap)
{
    WrtcWriter w;
    if (!buf || (n && !data)) return WRTC_ERROR_ARGUMENT;
    if (n > WRTC_DIRECT_BODY_MAX) return WRTC_ERROR_SUPPORT;
    open_message(&w, buf, cap, WRTC_DMSG_MESSAGE);
    wrtc_write_bytes(&w, data, n);
    return do_close(&w);
}

int wrtc_dmsg_resume(uint32_t id, const uint8_t secret[16], uint32_t received, uint8_t* buf, size_t cap)
{
    WrtcWriter w;
    if (!buf || !secret) return WRTC_ERROR_ARGUMENT;
    open_message(&w, buf, cap, WRTC_DMSG_RESUME);
    wrtc_write_u32(&w, id);
    wrtc_write_bytes(&w, secret, 16);
    wrtc_write_u32(&w, received);
    return do_close(&w);
}

int wrtc_dmsg_confirm(uint32_t received, uint8_t* buf, size_t cap)
{
    WrtcWriter w;
    if (!buf) return WRTC_ERROR_ARGUMENT;
    open_message(&w, buf, cap, WRTC_DMSG_CONFIRM);
    wrtc_write_u32(&w, received);
    return do_close(&w);
}

int wrtc_dmsg_end(uint8_t reason, uint8_t* buf, size_t cap)
{
    WrtcWriter w;
    if (!buf) return WRTC_ERROR_ARGUMENT;
    open_message(&w, buf, cap, WRTC_DMSG_END);
    wrtc_write_u8(&w, reason);
    return do_close(&w);
}

int wrtc_dmsg_next(const uint8_t* buf, size_t n, uint8_t* type, const uint8_t** body, size_t* n_body)
{
    if (!buf && n) return WRTC_ERROR_ARGUMENT;
    if (n < WRTC_DIRECT_HEADER) return 0;
    if (buf[0] < WRTC_DMSG_HELLO || buf[0] > WRTC_DMSG_CONFIRM || buf[1] != 0) return WRTC_ERROR_FORMAT;
    size_t c = wrtc_be16(buf + 2);
    if (n - WRTC_DIRECT_HEADER < c) return 0;
    if (type) *type = buf[0];
    if (body) *body = buf + WRTC_DIRECT_HEADER;
    if (n_body) *n_body = c;
    return (int)(WRTC_DIRECT_HEADER + c);
}

/* O leitor tem de terminar exatamente no fim do corpo. */
static int exact_end(const WrtcReader* l) { return l->error ? l->error : (wrtc_reader_remaining(l) ? WRTC_ERROR_FORMAT : WRTC_OK); }

int wrtc_dmsg_read_hello(const uint8_t* body, size_t n, WrtcDirectHello* m)
{
    WrtcReader l;
    if (!m || (!body && n)) return WRTC_ERROR_ARGUMENT;
    memset(m, 0, sizeof *m);
    wrtc_reader_init(&l, body, n);
    m->version = wrtc_read_u8(&l);
    if (!l.error && m->version != WRTC_DIRECT_VERSION) return WRTC_ERROR_SUPPORT;
    m->modes = wrtc_read_u8(&l);
    m->fec = wrtc_read_u8(&l);
    m->port_udp = wrtc_read_u16(&l);
    m->receive = wrtc_read_u32(&l);
    m->n_send = wrtc_read_u8(&l);
    if (l.error) return l.error;
    if (m->n_send > WRTC_DIRECT_MAX_FLOWS) return WRTC_ERROR_SUPPORT;
    for (int i = 0; i < m->n_send; i++)
    {
        m->do_send[i].type = wrtc_read_u8(&l);
        m->do_send[i].format = wrtc_read_u8(&l);
        m->do_send[i].channels = wrtc_read_u8(&l);
    }
    return exact_end(&l);
}

int wrtc_dmsg_read_session(const uint8_t* body, size_t n, WrtcDirectSessionMsg* m)
{
    WrtcReader l;
    if (!m || (!body && n)) return WRTC_ERROR_ARGUMENT;
    memset(m, 0, sizeof *m);
    wrtc_reader_init(&l, body, n);
    m->id = wrtc_read_u32(&l);
    wrtc_read_bytes(&l, m->secret, 16);
    m->mode = wrtc_read_u8(&l);
    wrtc_read_bytes(&l, m->server_key, 16);
    wrtc_read_bytes(&l, m->server_salt, 14);
    wrtc_read_bytes(&l, m->client_key, 16);
    wrtc_read_bytes(&l, m->client_salt, 14);
    m->port_udp = wrtc_read_u16(&l);
    uint8_t ncname = wrtc_read_u8(&l);
    if (!l.error && ncname > 32) return WRTC_ERROR_SUPPORT;
    wrtc_read_bytes(&l, m->cname, ncname);
    m->ext_twcc = wrtc_read_u8(&l);
    m->ext_crc = wrtc_read_u8(&l);
    m->n_flows = wrtc_read_u8(&l);
    if (l.error) return l.error;
    if (m->n_flows > WRTC_DIRECT_MAX_FLOWS) return WRTC_ERROR_SUPPORT;
    for (int i = 0; i < m->n_flows; i++)
    {
        WrtcDirectFlow* f = &m->flows[i];
        f->idx = wrtc_read_u8(&l);
        f->flow_dir = wrtc_read_u8(&l);
        f->type = wrtc_read_u8(&l);
        f->format = wrtc_read_u8(&l);
        f->pt = wrtc_read_u8(&l);
        f->channels = wrtc_read_u8(&l);
        f->ssrc = wrtc_read_u32(&l);
        f->clock_rate = wrtc_read_u32(&l);
        f->pt_rtx = wrtc_read_u8(&l);
        f->ssrc_rtx = wrtc_read_u32(&l);
        f->reference = wrtc_read_u8(&l);
        f->pt_fec = wrtc_read_u8(&l);
        f->ssrc_fec = wrtc_read_u32(&l);
        if (!l.error && (f->idx != i || f->flow_dir > 1 || f->type < WRTC_DIRECT_VIDEO || f->type > WRTC_DIRECT_OBJECT ||
                        !f->ssrc || f->pt > 127 || f->pt_rtx > 127 || f->pt_fec > 127)) return WRTC_ERROR_FORMAT;
    }
    return exact_end(&l);
}

int wrtc_dmsg_read_resume(const uint8_t* body, size_t n, uint32_t* id, uint8_t secret[16], uint32_t* received)
{
    WrtcReader l;
    if (!id || !secret || !received || (!body && n)) return WRTC_ERROR_ARGUMENT;
    wrtc_reader_init(&l, body, n);
    *id = wrtc_read_u32(&l);
    wrtc_read_bytes(&l, secret, 16);
    *received = wrtc_read_u32(&l);
    return exact_end(&l);
}

int wrtc_dmsg_read_confirm(const uint8_t* body, size_t n, uint32_t* received)
{
    WrtcReader l;
    if (!received || (!body && n)) return WRTC_ERROR_ARGUMENT;
    wrtc_reader_init(&l, body, n);
    *received = wrtc_read_u32(&l);
    return exact_end(&l);
}

int wrtc_dmsg_read_end(const uint8_t* body, size_t n, uint8_t* reason)
{
    WrtcReader l;
    if (!reason || (!body && n)) return WRTC_ERROR_ARGUMENT;
    wrtc_reader_init(&l, body, n);
    *reason = wrtc_read_u8(&l);
    return exact_end(&l);
}
