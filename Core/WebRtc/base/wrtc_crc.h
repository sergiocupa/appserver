//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): CRC32 (FINGERPRINT do STUN) e CRC32c (SCTP).
//  Encadeavel: passe 0 no primeiro pedaco e o resultado anterior nos seguintes.

#ifndef WRTC_CRC_H
#define WRTC_CRC_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

uint32_t wrtc_crc32(uint32_t crc, const void* data, size_t n);
/* Pela instrucao do processador quando ha (SSE4.2, ARMv8 CRC); senao pela tabela. */
uint32_t wrtc_crc32c(uint32_t crc, const void* data, size_t n);
/* Sempre pela tabela (a referencia que o teste compara com a do processador). */
uint32_t wrtc_crc32c_table(uint32_t crc, const void* data, size_t n);
/* 1 se wrtc_crc32c usa a instrucao do processador. */
int      wrtc_crc32c_by_hardware(void);

#ifdef __cplusplus
}
#endif

#endif
