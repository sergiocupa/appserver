//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): contadores que dao a volta.
//
//  Numero de sequencia RTP (16 bits) da a volta a cada 65536 pacotes (~2 min de video), o
//  timestamp RTP (32 bits a 90 kHz) a cada ~13,25 h, o TSN do SCTP (32 bits) idem. Comparar ou
//  subtrair esses valores direto quebra na volta -- defeito RTP-10 da auditoria de 20/10/2026.
//  Aqui eles viram contadores de 64 bits com sinal, que so crescem com o tempo (um pacote
//  atrasado de antes da volta cai no lugar certo, inclusive abaixo do primeiro valor visto).
//
//  Regra: o valor novo esta a menos de meia volta do ultimo visto (32768 para 16 bits).

#ifndef WRTC_SEQ_H
#define WRTC_SEQ_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcUnwrap
{
    int     started;
    int64_t last;
} WrtcUnwrap;

static inline void wrtc_unwrap_init(WrtcUnwrap* d) { d->started = 0; d->last = 0; }

int64_t wrtc_unwrap16(WrtcUnwrap* d, uint16_t v);
int64_t wrtc_unwrap32(WrtcUnwrap* d, uint32_t v);

/* a vem antes de b, em aritmetica de numeros de serie (RFC 1982). */
static inline int wrtc_seq16_before(uint16_t a, uint16_t b) { return (int16_t)(uint16_t)(a - b) < 0; }
static inline int wrtc_seq32_before(uint32_t a, uint32_t b) { return (int32_t)(uint32_t)(a - b) < 0; }

#ifdef __cplusplus
}
#endif

#endif
