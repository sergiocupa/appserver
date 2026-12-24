//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): leitura e escrita de bytes em ordem de rede (ver wrtc_bytes.h).

#include "base/wrtc_bytes.h"
#include <string.h>

/* ---- leitura ---- */

void wrtc_reader_init(WrtcReader* l, const void* data, size_t n)
{
    l->p = (const uint8_t*)data;
    l->n = data ? n : 0;
    l->pos = 0;
    l->error = WRTC_OK;
}

size_t wrtc_reader_remaining(const WrtcReader* l)
{
    return l->error ? 0 : l->n - l->pos;
}

/* Reserva n bytes para leitura: devolve o ponteiro ou NULL (e marca erro). */
static const uint8_t* reserve(WrtcReader* l, size_t n)
{
    if (l->error || n > l->n - l->pos)
    {
        l->error = WRTC_ERROR_SHORT;
        return NULL;
    }
    const uint8_t* q = l->p + l->pos;
    l->pos += n;
    return q;
}

uint8_t wrtc_read_u8(WrtcReader* l)
{
    const uint8_t* q = reserve(l, 1);
    return q ? q[0] : 0;
}

uint16_t wrtc_read_u16(WrtcReader* l)
{
    const uint8_t* q = reserve(l, 2);
    return q ? wrtc_be16(q) : 0;
}

uint32_t wrtc_read_u24(WrtcReader* l)
{
    const uint8_t* q = reserve(l, 3);
    return q ? ((uint32_t)q[0] << 16) | ((uint32_t)q[1] << 8) | q[2] : 0;
}

uint32_t wrtc_read_u32(WrtcReader* l)
{
    const uint8_t* q = reserve(l, 4);
    return q ? wrtc_be32(q) : 0;
}

uint64_t wrtc_read_u48(WrtcReader* l)
{
    const uint8_t* q = reserve(l, 6);
    return q ? ((uint64_t)wrtc_be16(q) << 32) | wrtc_be32(q + 2) : 0;
}

uint64_t wrtc_read_u64(WrtcReader* l)
{
    const uint8_t* q = reserve(l, 8);
    return q ? ((uint64_t)wrtc_be32(q) << 32) | wrtc_be32(q + 4) : 0;
}

int wrtc_read_bytes(WrtcReader* l, void* destination, size_t n)
{
    const uint8_t* q = reserve(l, n);
    if (!q) return WRTC_ERROR_SHORT;
    if (n) memcpy(destination, q, n);
    return WRTC_OK;
}

const uint8_t* wrtc_read_ref(WrtcReader* l, size_t n)
{
    return reserve(l, n);
}

int wrtc_reader_skip(WrtcReader* l, size_t n)
{
    return reserve(l, n) ? WRTC_OK : WRTC_ERROR_SHORT;
}

/* ---- escrita ---- */

void wrtc_writer_init(WrtcWriter* e, void* buffer, size_t cap)
{
    e->p = (uint8_t*)buffer;
    e->cap = buffer ? cap : 0;
    e->pos = 0;
    e->error = WRTC_OK;
}

static uint8_t* reserve_writer(WrtcWriter* e, size_t n)
{
    if (e->error || n > e->cap - e->pos)
    {
        e->error = WRTC_ERROR_SHORT;
        return NULL;
    }
    uint8_t* q = e->p + e->pos;
    e->pos += n;
    return q;
}

void wrtc_write_u8(WrtcWriter* e, uint8_t v)
{
    uint8_t* q = reserve_writer(e, 1);
    if (q) q[0] = v;
}

void wrtc_write_u16(WrtcWriter* e, uint16_t v)
{
    uint8_t* q = reserve_writer(e, 2);
    if (q) wrtc_put_be16(q, v);
}

void wrtc_write_u24(WrtcWriter* e, uint32_t v)
{
    uint8_t* q = reserve_writer(e, 3);
    if (q) { q[0] = (uint8_t)(v >> 16); q[1] = (uint8_t)(v >> 8); q[2] = (uint8_t)v; }
}

void wrtc_write_u32(WrtcWriter* e, uint32_t v)
{
    uint8_t* q = reserve_writer(e, 4);
    if (q) wrtc_put_be32(q, v);
}

void wrtc_write_u48(WrtcWriter* e, uint64_t v)
{
    uint8_t* q = reserve_writer(e, 6);
    if (q) { wrtc_put_be16(q, (uint16_t)(v >> 32)); wrtc_put_be32(q + 2, (uint32_t)v); }
}

void wrtc_write_u64(WrtcWriter* e, uint64_t v)
{
    uint8_t* q = reserve_writer(e, 8);
    if (q) { wrtc_put_be32(q, (uint32_t)(v >> 32)); wrtc_put_be32(q + 4, (uint32_t)v); }
}

void wrtc_write_bytes(WrtcWriter* e, const void* data, size_t n)
{
    uint8_t* q = reserve_writer(e, n);
    if (q && n) memcpy(q, data, n);
}

void wrtc_write_zeros(WrtcWriter* e, size_t n)
{
    uint8_t* q = reserve_writer(e, n);
    if (q && n) memset(q, 0, n);
}

void wrtc_write_u16_at(WrtcWriter* e, size_t pos, uint16_t v)
{
    if (e->error || pos > e->pos || e->pos - pos < 2) { e->error = WRTC_ERROR_SHORT; return; }
    wrtc_put_be16(e->p + pos, v);
}

void wrtc_write_u32_at(WrtcWriter* e, size_t pos, uint32_t v)
{
    if (e->error || pos > e->pos || e->pos - pos < 4) { e->error = WRTC_ERROR_SHORT; return; }
    wrtc_put_be32(e->p + pos, v);
}
