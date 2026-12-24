//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (rtp): verificacao de integridade sem chave, por CRC32c (Castagnoli, com
//  instrucao do processador quando ha), para o modo "verificado" da sessao direta (fase 6).
//  Pega corrupcao, nao adulteracao: quem quer prova de origem usa o SRTP autenticado.
//
//  RTP: elemento de extensao de 4 bytes (id combinado na sessao) com o CRC32c do pacote inteiro,
//  calculado com esses 4 bytes zerados. Sem extensao, entra um bloco de 1 byte (+12 bytes); com
//  bloco de 1 ou 2 bytes, o elemento entra nele (usa o preenchimento que sobrar, ou cresce o bloco
//  em palavras de 4 bytes). Quem le e nao conhece o id ignora o elemento (RFC 8285).
//  RTCP: pacote APP (PT 204, nome "WCRC", 16 bytes) no fim do composto, com o CRC32c de tudo
//  antes do proprio CRC. Quem nao conhece ignora o APP.

#ifndef WRTC_RTP_CRC_H
#define WRTC_RTP_CRC_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Poe (ou preenche, se o elemento ja existe com 4 bytes) o CRC no pacote RTP. Devolve o novo
 * tamanho ou erro (CURTO se nao cabe em 'cap'; SUPORTE se a extensao nao e de 1 nem 2 bytes). */
int wrtc_rtp_crc_put(uint8_t* packet, size_t n, size_t cap, uint8_t id);
/* WRTC_OK se confere; WRTC_ERROR_CRYPTO se nao; WRTC_ERROR_FORMAT se nao tem o elemento. O
 * pacote volta como chegou (o elemento continua nele). */
int wrtc_rtp_crc_check(uint8_t* packet, size_t n, uint8_t id);
/* RTCP composto: acrescenta o APP com o CRC (+16 bytes). Devolve o novo tamanho ou erro. */
int wrtc_rtcp_crc_put(uint8_t* packet, size_t n, size_t cap);
/* Confere e devolve o tamanho sem o APP; WRTC_ERROR_CRYPTO se nao confere; FORMATO se falta. */
int wrtc_rtcp_crc_check(const uint8_t* packet, size_t n);

#ifdef __cplusplus
}
#endif

#endif
