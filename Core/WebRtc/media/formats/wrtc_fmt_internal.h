//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): partes internas dos formatos de carga (ver media/wrtc_format.h).

#ifndef WRTC_FMT_INTERNAL_H
#define WRTC_FMT_INTERNAL_H

#include "media/wrtc_format.h"

struct WrtcDepacketizer
{
    WrtcFormat          f;
    size_t               limit;
    uint8_t*             buf;          /* quadro em montagem */
    size_t               n, cap;
    uint8_t*             obu;          /* AV1: OBU fragmentado em montagem */
    size_t               n_obu, cap_obu;
    int                  assembling, broken, key;
    int                  is_open;       /* FU (H.26x) ou OBU (AV1) comecado e nao terminado */
    int                  fu_type;
    size_t               fu_ini;       /* onde a NAL do FU aberto comecou no quadro (codigo de inicio) */
    uint32_t             ts;
    int                  has_seq;
    uint16_t             next_seq;
    int                  wait_key, request;
    int                  last_marker;  /* o pacote anterior fechou um quadro */
    int                  start_ok;     /* o quadro em montagem comecou de verdade no primeiro pacote */
    WrtcDepacketizerCounters ct;
};

/* Acrescenta ao quadro (cresce o buffer do pool ate o limite). */
int wrtc_fmt_append(WrtcDepacketizer* d, const void* p, size_t n);
int wrtc_fmt_append_obu(WrtcDepacketizer* d, const void* p, size_t n);

int wrtc_fmt_nal_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n, int h265);
int wrtc_fmt_nal_frame(WrtcPacketizer* e, int input);
int wrtc_fmt_nal_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last);

int wrtc_fmt_vp8_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n);
int wrtc_fmt_vp9_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n);
int wrtc_fmt_vpx_frame(WrtcPacketizer* e);
int wrtc_fmt_vpx_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last);

int wrtc_fmt_av1_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n, int end_of_frame);
int wrtc_fmt_av1_frame(WrtcPacketizer* e);
int wrtc_fmt_av1_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last);

int wrtc_fmt_obj_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n);
int wrtc_fmt_obj_frame(WrtcPacketizer* e);
int wrtc_fmt_obj_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last);
int wrtc_fmt_obj_start(const uint8_t* c, size_t n);            /* a carga e o primeiro pedaco (S) */

/* Quantos pacotes de ate 'cap' bytes levam 'total'. Cada pacote leva ceil(resta / pacotes que
 * faltam): os tamanhos diferem de no maximo 1 byte (como o libwebrtc). */
size_t wrtc_fmt_packets(size_t total, size_t cap);

#endif
