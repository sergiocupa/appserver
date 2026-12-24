//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 1 (cripto): TLS 1.3 sobre a BoringSSL, sem I/O proprio, para o canal de
//  controle da sessao direta (fase 6) nos modos com chave.
//
//  Quem chama passa os bytes que chegaram pelo TCP (wrtc_tls_feed), le o texto em claro
//  (wrtc_tls_read), escreve texto (wrtc_tls_write) e manda pelo TCP o que sair (wrtc_tls_drain).
//  O servidor usa o certificado autoassinado P-256 da camada; o cliente nao confia em CA:
//  confere a impressao SHA-256 do certificado do servidor, configurada no app (como o WebRTC
//  confere a do SDP).

#ifndef WRTC_TLS_H
#define WRTC_TLS_H

#include "base/wrtc_base.h"
#include "crypto/wrtc_crypto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcTls WrtcTls;

typedef enum WrtcTlsState
{
    WRTC_TLS_HANDSHAKE = 0,
    WRTC_TLS_READY,
    WRTC_TLS_CLOSED,                     /* close_notify recebido */
    WRTC_TLS_FAILED
} WrtcTlsState;

WrtcTls* wrtc_tls_server(const WrtcCertificate* cert);
/* 'impressao' = "AB:CD:..." (32 pares, maiusculas ou minusculas). */
WrtcTls* wrtc_tls_client(const char* fingerprint_server);
void     wrtc_tls_destroy(WrtcTls* t);
/* Bytes que chegaram pelo TCP. WRTC_OK, ou erro se o handshake falhou (estado FALHOU). */
int      wrtc_tls_feed(WrtcTls* t, const uint8_t* data, size_t n);
/* Texto em claro que chegou: bytes (>0), 0 se nada, WRTC_ERROR_CLOSED depois do close_notify. */
int      wrtc_tls_read(WrtcTls* t, uint8_t* buf, size_t cap);
/* Texto a mandar (so com o handshake pronto): WRTC_OK ou erro. */
int      wrtc_tls_write(WrtcTls* t, const void* data, size_t n);
/* Bytes a mandar pelo TCP (o ClientHello sai logo depois de criar o cliente): tamanho, 0 se nada. */
int      wrtc_tls_drain(WrtcTls* t, uint8_t* buf, size_t cap);
/* Manda o close_notify (sai em wrtc_tls_drain). */
int      wrtc_tls_close(WrtcTls* t);
WrtcTlsState wrtc_tls_state(const WrtcTls* t);
const char*   wrtc_tls_reason(const WrtcTls* t);       /* da falha */
const char*   wrtc_tls_version(const WrtcTls* t);       /* "TLSv1.3" */

#ifdef __cplusplus
}
#endif

#endif
