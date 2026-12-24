//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): formato "objeto" da sessao direta (fase 6). Ver media/wrtc_format.h.
//
//  Carga RTP: 1 byte de descritor (bit 7 = S, primeiro pedaco do objeto; os outros bits sao
//  reservados e vao zerados) e um pedaco do objeto. O ultimo pedaco leva o marcador; todos os
//  pedacos de um objeto tem o mesmo timestamp. Os pedacos saem de tamanho parecido (diferenca de
//  no maximo 1 byte), como no video. Varios objetos podem ter o mesmo timestamp (varios objetos
//  do mesmo quadro): o marcador separa um do outro, e um S no meio de um objeto em montagem
//  fecha o anterior como quebrado (o ultimo pedaco dele se perdeu) e comeca o novo.

#include "media/formats/wrtc_fmt_internal.h"
#include "base/wrtc_bytes.h"
#include <string.h>

#define S_BIT 0x80

int wrtc_fmt_obj_frame(WrtcPacketizer* e)
{
    if (!e->n) return WRTC_ERROR_ARGUMENT;                    /* tem pelo menos o cabecalho */
    e->remain = wrtc_fmt_packets(e->n, e->payload_max - 1);
    return WRTC_OK;
}

int wrtc_fmt_obj_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last)
{
    if (e->pos >= e->n || !e->remain) return 0;
    size_t remains = e->n - e->pos;
    size_t k = (remains + e->remain - 1) / e->remain;
    if (k + 1 > cap) return WRTC_ERROR_SHORT;
    c[0] = e->pos == 0 ? S_BIT : 0;
    memcpy(c + 1, e->q + e->pos, k);
    e->pos += k;
    e->remain--;
    *last = e->pos >= e->n;
    return (int)(k + 1);
}

int wrtc_fmt_obj_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n)
{
    if (n < 1 || (c[0] & 0x7F)) return WRTC_ERROR_FORMAT;    /* bits reservados ligados */
    if ((c[0] & S_BIT) && d->n) return WRTC_ERROR_FORMAT;    /* nao acontece: o S fecha o anterior antes */
    return wrtc_fmt_append(d, c + 1, n - 1);
}

int wrtc_fmt_obj_start(const uint8_t* c, size_t n) { return n >= 1 && (c[0] & S_BIT) != 0; }

int wrtc_object_build(uint8_t type, uint32_t ts_ref, const void* data, size_t n, uint8_t* output, size_t cap)
{
    if (!output || (n && !data)) return WRTC_ERROR_ARGUMENT;
    if (n > cap || cap - n < WRTC_OBJECT_HEADER || n > 0x7FFFFFFF - WRTC_OBJECT_HEADER) return WRTC_ERROR_SHORT;
    output[0] = type;
    output[1] = output[2] = output[3] = 0;
    wrtc_put_be32(output + 4, ts_ref);
    if (n) memmove(output + WRTC_OBJECT_HEADER, data, n);
    return (int)(n + WRTC_OBJECT_HEADER);
}

int wrtc_object_read(const uint8_t* q, size_t n, uint8_t* type, uint32_t* ts_ref, const uint8_t** data, size_t* n_data)
{
    if (!q) return WRTC_ERROR_ARGUMENT;
    if (n < WRTC_OBJECT_HEADER) return WRTC_ERROR_SHORT;
    if (type) *type = q[0];
    if (ts_ref) *ts_ref = wrtc_be32(q + 4);
    if (data) *data = q + WRTC_OBJECT_HEADER;
    if (n_data) *n_data = n - WRTC_OBJECT_HEADER;
    return WRTC_OK;
}
