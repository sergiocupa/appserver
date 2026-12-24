//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 1 (cripto): motor DTLS sobre a BoringSSL, sem I/O proprio.
//
//  So a ligacao com a BoringSSL (SSL_CTX, SSL, BIO, relogio, exportacao de chaves). A semantica
//  do WebRTC -- papel pelo setup do SDP, impressao digital, divisao das chaves SRTP -- fica em
//  dtls/ (nivel 3).
//
//  Sem I/O: o motor gera os datagramas a enviar e consome os que chegam; quem chama passa o
//  relogio. Um BIO proprio guarda a fronteira de cada datagrama (o BIO de memoria comum juntaria
//  tudo num fluxo). O relogio da BoringSSL (temporizadores de retransmissao do DTLS) e o 'agora'
//  de cada chamada: o callback de relogio dela vale para o contexto inteiro e nao diz de qual
//  conexao e, entao cada chamada poe o seu 'agora' numa variavel local da thread durante a
//  chamada. Com isso os testes rodam com relogio virtual e a retransmissao e deterministica.
//
//  DTLS 1.2, perfis SRTP AEAD_AES_128_GCM (preferido) e AES_CM_128_HMAC_SHA1_80, certificado
//  autoassinado P-256, verificacao do certificado do outro lado entregue a quem chama.

#ifndef WRTC_DTLS_ENGINE_H
#define WRTC_DTLS_ENGINE_H

#include "base/wrtc_base.h"
#include "crypto/wrtc_crypto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_DTLS_PROFILE_AES_CM_80  0x0001    /* SRTP_AES128_CM_HMAC_SHA1_80 (RFC 5764) */
#define WRTC_DTLS_PROFILE_AEAD_GCM   0x0007    /* SRTP_AEAD_AES_128_GCM (RFC 7714) */

typedef struct WrtcDtlsContext WrtcDtlsContext;
typedef struct WrtcDtlsEngine WrtcDtlsEngine;

/* Contexto: certificado e configuracao, compartilhavel por varias conexoes. O certificado pode
 * ser destruido depois (o contexto guarda referencia propria dele). */
WrtcDtlsContext* wrtc_dtls_context_create(const WrtcCertificate* cert);
void              wrtc_dtls_context_destroy(WrtcDtlsContext* c);
/* Perfis SRTP oferecidos, em ordem de preferencia (padrao: GCM, AES-CM). Vale para as conexoes
 * criadas depois. */
int               wrtc_dtls_context_profiles(WrtcDtlsContext* c, const int* profiles, int n);

typedef enum WrtcDtlsEngineState
{
    WRTC_DTLS_M_NEW = 0,
    WRTC_DTLS_M_HANDSHAKE,
    WRTC_DTLS_M_CONNECTED,
    WRTC_DTLS_M_CLOSED,       /* close_notify mandado ou recebido */
    WRTC_DTLS_M_FAILED
} WrtcDtlsEngineState;

/* Verificacao do certificado do outro lado (DER da folha). Devolve 1 para aceitar. */
typedef int (*WrtcDtlsVerify)(void* ctx, const uint8_t* der, size_t n);

typedef struct WrtcDtlsEngineConfig
{
    int              client;              /* 1 = manda o ClientHello */
    uint16_t         mtu;                  /* 0 = 1200 */
    uint32_t         timeout_initial_ms;   /* 0 = 400 (RFC 9147) */
    WrtcDtlsVerify verify;             /* obrigatorio */
    void*            ctx;
} WrtcDtlsEngineConfig;

WrtcDtlsEngine* wrtc_dtls_engine_create(WrtcDtlsContext* c, const WrtcDtlsEngineConfig* cfg);
void           wrtc_dtls_engine_destroy(WrtcDtlsEngine* m);

int      wrtc_dtls_engine_init(WrtcDtlsEngine* m, uint64_t now_us);
/* Datagrama que chegou. Dado da aplicacao do primeiro registro vai para 'saida' (devolve o
 * tamanho); 0 se nao havia; erro negativo se falhou. Mais registros no mesmo datagrama:
 * wrtc_dtls_engine_read ate dar 0. */
int      wrtc_dtls_engine_receive(WrtcDtlsEngine* m, const uint8_t* data, size_t n, uint64_t now_us, uint8_t* output, size_t cap);
int      wrtc_dtls_engine_read(WrtcDtlsEngine* m, uint8_t* output, size_t cap, uint64_t now_us);
int      wrtc_dtls_engine_tick(WrtcDtlsEngine* m, uint64_t now_us);
uint64_t wrtc_dtls_engine_deadline(const WrtcDtlsEngine* m);
int      wrtc_dtls_engine_next_send(WrtcDtlsEngine* m, uint8_t* buf, size_t cap);
int      wrtc_dtls_engine_send(WrtcDtlsEngine* m, const void* data, size_t n, uint64_t now_us);
int      wrtc_dtls_engine_close(WrtcDtlsEngine* m, uint64_t now_us);

WrtcDtlsEngineState wrtc_dtls_engine_state(const WrtcDtlsEngine* m);
const char* wrtc_dtls_engine_reason(const WrtcDtlsEngine* m);       /* da falha (texto da BoringSSL) */
const char* wrtc_dtls_engine_version(const WrtcDtlsEngine* m);       /* "DTLSv1.2" */
int      wrtc_dtls_engine_srtp_profile(const WrtcDtlsEngine* m);     /* WRTC_DTLS_PROFILE_* ou 0 */
/* Material de chave do SRTP (RFC 5764 4.2, rotulo "EXTRACTOR-dtls_srtp"). */
int      wrtc_dtls_engine_export_srtp(const WrtcDtlsEngine* m, uint8_t* output, size_t n);
int      wrtc_dtls_engine_retransmissions(const WrtcDtlsEngine* m);

#ifdef __cplusplus
}
#endif

#endif
