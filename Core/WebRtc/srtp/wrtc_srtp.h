//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (srtp): SRTP e SRTCP (RFC 3711) nos dois perfis do WebRTC:
//  AES_CM_128_HMAC_SHA1_80 e AEAD_AES_128_GCM (RFC 7714); e, para a sessao direta (fase 6),
//  NULL_HMAC_SHA1_80 (RFC 3711 cifra nula, RFC 5764 0x0005): carga em claro, autenticada como no
//  AES-CM (mesma chave de autenticacao, mesma tag de 10 bytes; SRTCP com E = 0).
//
//  Uma sessao por conexao, criada com as chaves MESTRAS que o DTLS exporta (wrtc_dtls_srtp_keys):
//  "local" protege o que mandamos, "remota" confere o que chega. Daqui saem as chaves de sessao
//  (RFC 3711 4.3, rotulos 0..5, kdr = 0) para RTP e RTCP de cada sentido.
//
//  Por SSRC (ate WRTC_SRTP_MAX_SSRC por sentido): contador de voltas (ROC) estimado como no
//  apendice A do RFC 3711, janela anti-repeticao de 128 pacotes (o RFC pede no minimo 64)
//  atualizada so depois da autenticacao, e o indice SRTCP de 31 bits.
//
//  Tudo no lugar: protege acrescenta no fim (AES-CM: 10 bytes no RTP, 14 no RTCP; GCM: 16 no RTP,
//  20 no RTCP), desprotege tira. O cabecalho RTP (com CSRC e extensao) fica em claro: AES-CM o
//  autentica, GCM o usa como dado associado. Nada aloca por pacote.

#ifndef WRTC_SRTP_H
#define WRTC_SRTP_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_SRTP_PROFILE_AES_CM_80  0x0001
#define WRTC_SRTP_PROFILE_AEAD_GCM   0x0007
#define WRTC_SRTP_PROFILE_NULL_80    0x0005   /* so autenticado (sessao direta) */
#define WRTC_SRTP_MAX_SSRC          32
#define WRTC_SRTP_WINDOW            128
#define WRTC_SRTP_OVERHEAD_MAX         20       /* o maximo que protege acrescenta (SRTCP GCM) */

typedef struct WrtcSrtpCounters
{
    long long rtp_protected, rtp_unprotected, rtcp_protected, rtcp_unprotected;
    long long failures_authentication, repeated, old_count, malformed, ssrc_refused;
    long long ssrc_reused;   /* entradas encerradas dadas a um SSRC novo (tabela cheia) */
} WrtcSrtpCounters;

typedef struct WrtcSrtp WrtcSrtp;

/* Chaves mestras: 16 bytes; sal de 14 (AES-CM e nulo) ou 12 (GCM). */
WrtcSrtp* wrtc_srtp_create(int profile, const uint8_t* local_key, const uint8_t* local_salt,
                         const uint8_t* remote_key, const uint8_t* remote_salt);
void      wrtc_srtp_destroy(WrtcSrtp* s);

/* RTP -> SRTP no lugar ('cap' >= n + 16). Devolve o novo tamanho ou erro. */
int  wrtc_srtp_protect(WrtcSrtp* s, uint8_t* packet, size_t n, size_t cap);
/* SRTP -> RTP no lugar. Devolve o tamanho do RTP; WRTC_ERROR_CRYPTO se nao autentica;
 * WRTC_ERROR_REPEATED se ja chegou ou ficou atras da janela; FORMATO/CURTO se malformado. */
int  wrtc_srtp_unprotect(WrtcSrtp* s, uint8_t* packet, size_t n);
int  wrtc_srtcp_protect(WrtcSrtp* s, uint8_t* packet, size_t n, size_t cap);
int  wrtc_srtcp_unprotect(WrtcSrtp* s, uint8_t* packet, size_t n);

const WrtcSrtpCounters* wrtc_srtp_counters(const WrtcSrtp* s);
/* A trilha do SSRC acabou (BYE autenticado, ou a trilha saiu da negociacao): a entrada dele no
 * sentido pedido (envio 1, recepcao 0) pode ser dada a um SSRC novo quando a tabela encher. Antes
 * nada liberava, e depois de WRTC_SRTP_MAX_SSRC SSRC distintos um novo autenticava e era recusado
 * (A13, pendencia 4.2). A entrada NAO some: a janela anti-repeticao continua valendo para o SSRC
 * encerrado ate a vaga ser reaproveitada -- sumir na hora abriria a porta para repetir pacotes
 * antigos dele. Se o mesmo SSRC volta, segue de onde estava. 1 = encerrou; 0 = nao conhecido. */
int  wrtc_srtp_shutdown(WrtcSrtp* s, uint32_t ssrc, int sender);
/* ROC atual do SSRC no envio (1) ou na recepcao (0); -1 se o SSRC nao e conhecido. */
long long wrtc_srtp_roc(const WrtcSrtp* s, uint32_t ssrc, int sender);

/* Para os vetores de teste: KDF do RFC 3711 4.3.3 (sal de 12 alinhado a esquerda com zeros,
 * como o libsrtp faz no GCM), sessao com chaves de SESSAO prontas (os dois sentidos iguais) e
 * o indice do proximo SRTCP de um SSRC. */
int       wrtc_srtp_derive(const uint8_t master_key[16], const uint8_t* master_salt, size_t n_salt, uint8_t label, uint8_t* output, size_t n);
WrtcSrtp* wrtc_srtp_create_session(int profile, const uint8_t* ke, const uint8_t* ks, const uint8_t* ka,
                                const uint8_t* rtcp_ke, const uint8_t* rtcp_ks, const uint8_t* rtcp_ka);
int       wrtc_srtcp_define_index(WrtcSrtp* s, uint32_t ssrc, uint32_t idx);

#ifdef __cplusplus
}
#endif

#endif
