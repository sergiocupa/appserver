//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (srtp): protecao do pacote escolhida por sessao (sessao direta, fase 6):
//    - CIFRADO:     SRTP/SRTCP AEAD_AES_128_GCM (carga cifrada e autenticada; +16 RTP, +20 RTCP);
//    - AUTENTICADO: SRTP/SRTCP com cifra nula e HMAC-SHA1 de 80 bits (carga legivel, adulteracao
//                   recusada; +10 RTP, +14 RTCP);
//    - VERIFICADO:  CRC32c sem chave (rtp/wrtc_rtp_crc.h): corrupcao vira perda (+12 RTP no
//                   maximo, +16 RTCP);
//    - ABERTO:      nada.
//  Nos modos com chave, a chave mestra e o sal sao de cada sentido ("local" protege o que sai,
//  "remota" confere o que chega), sorteados a cada sessao: a mesma chave nunca serve a duas.
//  Tudo no lugar e sem alocar por pacote.

#ifndef WRTC_PROTECTION_H
#define WRTC_PROTECTION_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Os valores sao as mascaras da especificacao (mensagem OLA). */
#define WRTC_PROTECTION_CIPHERED      1
#define WRTC_PROTECTION_AUTHENTICATED  2
#define WRTC_PROTECTION_VERIFIED   4
#define WRTC_PROTECTION_OPEN       8
#define WRTC_PROTECTION_OVERHEAD_MAX    20     /* o maximo que proteger acrescenta a um pacote */
#define WRTC_PROTECTION_KEY        16     /* chave mestra dos modos com chave */
#define WRTC_PROTECTION_SALT_MAX      14

typedef struct WrtcProtectionConfig
{
    int            mode;                  /* um dos WRTC_PROTECTION_* */
    const uint8_t* local_key;           /* modos com chave: 16 bytes */
    const uint8_t* local_salt;             /* wrtc_protection_salt(modo) bytes */
    const uint8_t* remote_key;
    const uint8_t* remote_salt;
    uint8_t        ext_crc;               /* VERIFICADO: id do elemento de extensao (1..14) */
} WrtcProtectionConfig;

typedef struct WrtcProtectionCounters
{
    long long rtp_outputs, rtp_inputs, rtcp_outputs, rtcp_inputs;
    long long refused_count,                  /* nao autenticou ou o CRC nao conferiu */
              repeated,                  /* janela anti-repeticao (modos com chave) */
              malformed;
} WrtcProtectionCounters;

typedef struct WrtcProtection WrtcProtection;

WrtcProtection* wrtc_protection_create(const WrtcProtectionConfig* c);
void          wrtc_protection_destroy(WrtcProtection* p);
int           wrtc_protection_mode(const WrtcProtection* p);
/* Tamanho do sal do modo (12 no cifrado, 14 no autenticado, 0 sem chave); "texto" para o log. */
size_t        wrtc_protection_salt(int mode);
const char*   wrtc_protection_text(int mode);

/* RTP que sai: no lugar ('cap' >= n + WRTC_PROTECTION_OVERHEAD_MAX). Devolve o novo tamanho ou erro. */
int  wrtc_protection_rtp(WrtcProtection* p, uint8_t* packet, size_t n, size_t cap);
/* RTP que chega: devolve o tamanho do RTP pronto para ler, ou erro (CRIPTO: nao autenticou ou
 * nao conferiu; REPETIDO; FORMATO/CURTO). */
int  wrtc_protection_rtp_open(WrtcProtection* p, uint8_t* packet, size_t n);
int  wrtc_protection_rtcp(WrtcProtection* p, uint8_t* packet, size_t n, size_t cap);
int  wrtc_protection_rtcp_open(WrtcProtection* p, uint8_t* packet, size_t n);
const WrtcProtectionCounters* wrtc_protection_counters(const WrtcProtection* p);

#ifdef __cplusplus
}
#endif

#endif
