//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (conexao): separacao dos protocolos que dividem a mesma porta UDP, pelo
//  primeiro byte (RFC 7983, com as faixas do RFC 9443):
//      0..3     STUN                     20..63    DTLS
//      16..19   ZRTP (descartado)        64..79    TURN ChannelData
//      128..191 RTP ou RTCP: o RTCP tem o tipo de carga (2o byte) entre 192 e 223 (RFC 5761 4)
//  O resto e descartado. Tamanho minimo de cada um (cabecalho), para nao entregar lixo curto.

#ifndef WRTC_MUX_H
#define WRTC_MUX_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum WrtcMuxClass
{
    WRTC_MUX_DROP = 0,
    WRTC_MUX_STUN,
    WRTC_MUX_ZRTP,
    WRTC_MUX_DTLS,
    WRTC_MUX_TURN_CHANNEL,
    WRTC_MUX_RTP,
    WRTC_MUX_RTCP
} WrtcMuxClass;

WrtcMuxClass wrtc_mux_class(const uint8_t* d, size_t n);
const char*   wrtc_mux_text(WrtcMuxClass c);

#ifdef __cplusplus
}
#endif

#endif
