//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (dtls): DTLS-SRTP do WebRTC (RFC 5763, 5764, 8842), sobre o motor da
//  crypto/ e sem I/O proprio.
//
//  O que esta camada acrescenta ao motor:
//    - papel (cliente ou servidor do DTLS) pelo atributo setup das duas pontas do SDP;
//    - conferencia do certificado do outro lado contra a impressao digital do SDP dele
//      (sha-256): nao conferiu, o handshake falha com alerta bad_certificate;
//    - chaves SRTP: o material exportado dividido em chave e sal de cada sentido (RFC 5764 4.2),
//      ja na ordem "local" (para proteger o que mandamos) e "remoto" (para conferir o que chega);
//    - limite do handshake: sem terminar em limite_ms, FALHOU.
//
//  Laco de quem usa, como nas outras camadas:
//      wrtc_dtls_tick(d, agora);
//      while ((n = wrtc_dtls_next_send(d, buf, cap)) > 0) enviar pelo par escolhido do ICE;
//      datagrama DTLS que chegou (primeiro byte 20..63): n = wrtc_dtls_receive(d, dg, len, agora, app, cap);
//          n > 0 e dado da aplicacao (SCTP); depois wrtc_dtls_read ate dar 0;
//      wrtc_dtls_state(d) == WRTC_DTLS_CONNECTED -> wrtc_dtls_srtp_keys(d, &chaves).

#ifndef WRTC_DTLS_H
#define WRTC_DTLS_H

#include "base/wrtc_base.h"
#include "crypto/wrtc_dtls_engine.h"
#include "sdp/wrtc_sdp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum WrtcDtlsState
{
    WRTC_DTLS_NEW = 0,
    WRTC_DTLS_CONNECTING,
    WRTC_DTLS_CONNECTED,
    WRTC_DTLS_CLOSED,
    WRTC_DTLS_FAILED
} WrtcDtlsState;

/* Papel pelo setup (RFC 8842 5): active = cliente, passive = servidor; quem ofereceu actpass
 * fica com o contrario do que a resposta escolheu. Setup ausente vale active (RFC 4145).
 * Os dois iguais, ou resposta actpass, e erro de formato. */
int wrtc_dtls_role(WrtcSdpSetup local, WrtcSdpSetup remote, int* client);

typedef struct WrtcSrtpKeys
{
    int     profile;                   /* WRTC_DTLS_PROFILE_* */
    size_t  n_key, n_salt;           /* 16/14 (AES-CM) ou 16/12 (GCM) */
    uint8_t local_key[16], local_salt[14];
    uint8_t remote_key[16], remote_salt[14];
} WrtcSrtpKeys;

/* Divide o material exportado (client_key | server_key | client_salt | server_salt). */
int wrtc_srtp_divide(int profile, int client, const uint8_t* material, size_t n, WrtcSrtpKeys* output);
size_t wrtc_srtp_material_size(int profile);   /* 60 (AES-CM), 56 (GCM), 0 desconhecido */

typedef struct WrtcDtlsConfig
{
    int         client;              /* de wrtc_dtls_role */
    const char* alg_remote;           /* fp_alg do SDP do outro lado: "sha-256" */
    const char* fingerprint_remote;     /* fp do SDP do outro lado: "AB:CD:..." */
    uint16_t    mtu;                  /* 0 = 1200 */
    uint32_t    timeout_initial_ms;   /* 0 = 400 */
    uint32_t    limit_ms;            /* 0 = 30000 */
} WrtcDtlsConfig;

typedef struct WrtcDtls WrtcDtls;

WrtcDtls* wrtc_dtls_create(WrtcDtlsContext* context, const WrtcDtlsConfig* cfg);
void      wrtc_dtls_destroy(WrtcDtls* d);

int       wrtc_dtls_init(WrtcDtls* d, uint64_t now_us);
int       wrtc_dtls_receive(WrtcDtls* d, const uint8_t* data, size_t n, uint64_t now_us, uint8_t* output, size_t cap);
int       wrtc_dtls_read(WrtcDtls* d, uint8_t* output, size_t cap, uint64_t now_us);
int       wrtc_dtls_tick(WrtcDtls* d, uint64_t now_us);
uint64_t  wrtc_dtls_deadline(const WrtcDtls* d);
int       wrtc_dtls_next_send(WrtcDtls* d, uint8_t* buf, size_t cap);
int       wrtc_dtls_send(WrtcDtls* d, const void* data, size_t n, uint64_t now_us);
int       wrtc_dtls_close(WrtcDtls* d, uint64_t now_us);

WrtcDtlsState wrtc_dtls_state(const WrtcDtls* d);
const char*    wrtc_dtls_reason(const WrtcDtls* d);
int            wrtc_dtls_srtp_keys(const WrtcDtls* d, WrtcSrtpKeys* output);
const WrtcDtlsEngine* wrtc_dtls_get_engine(const WrtcDtls* d);

/* Separacao pelo primeiro byte (RFC 7983): 20..63 e DTLS. */
int wrtc_dtls_looks_like(const uint8_t* d, size_t n);

#ifdef __cplusplus
}
#endif

#endif
