//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (sdp): leitura e escrita do SDP do WebRTC (RFC 8866, JSEP RFC 8829,
//  BUNDLE RFC 9143, rtcp-mux RFC 5761, ICE RFC 8839, SCTP RFC 8841).
//
//  So o subconjunto que o WebRTC usa: sessao, BUNDLE, midias de audio/video/aplicacao, ICE
//  (ufrag, pwd, opcoes, candidatos), DTLS (fingerprint, setup), RTP (rtpmap, fmtp, rtcp-fb,
//  extmap, ssrc, ssrc-group, msid, direcao, rtcp-mux/rsize) e SCTP (porta, tamanho maximo).
//  Atributos desconhecidos sao ignorados na leitura e nao voltam na escrita.
//
//  Na leitura, valores de sessao (ice-ufrag/pwd, fingerprint, setup, ice-options) sao copiados
//  para as midias que nao os trazem: quem usa olha sempre a midia.
//
//  Limites fixos (excedeu = WRTC_ERROR_SUPPORT, nunca corte silencioso): ver WRTC_SDP_MAX_*.

#ifndef WRTC_SDP_H
#define WRTC_SDP_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_SDP_MAX_MEDIAS     16
#define WRTC_SDP_MAX_CODECS     48
#define WRTC_SDP_MAX_FB         10
#define WRTC_SDP_MAX_EXT        24
#define WRTC_SDP_MAX_SSRC       8
#define WRTC_SDP_MAX_GROUPS     4
#define WRTC_SDP_MAX_CANDIDATES 24
#define WRTC_SDP_MAX_LINE      4096

typedef enum WrtcSdpType { WRTC_SDP_OTHER = 0, WRTC_SDP_AUDIO, WRTC_SDP_VIDEO, WRTC_SDP_APPLICATION } WrtcSdpType;
typedef enum WrtcSdpDirection { WRTC_SDP_SENDRECV = 0, WRTC_SDP_SENDONLY, WRTC_SDP_RECVONLY, WRTC_SDP_INACTIVE } WrtcSdpDirection;
typedef enum WrtcSdpSetup { WRTC_SDP_SETUP_NONE = 0, WRTC_SDP_ACTPASS, WRTC_SDP_ACTIVE, WRTC_SDP_PASSIVE } WrtcSdpSetup;

typedef struct WrtcSdpCodec
{
    uint8_t  pt;
    char     name[24];          /* "opus", "VP8", "H264", "rtx", ... (como veio) */
    uint32_t clock_rate;           /* Hz */
    uint8_t  channels;            /* 0 = nao informado */
    char     fmtp[160];
    int      n_fb;
    char     fb[WRTC_SDP_MAX_FB][24];   /* "nack", "nack pli", "ccm fir", "transport-cc", "goog-remb" */
} WrtcSdpCodec;

typedef struct WrtcSdpExt
{
    uint8_t id;
    char    uri[112];
} WrtcSdpExt;

typedef struct WrtcSdpSsrc
{
    uint32_t ssrc;
    char     cname[64];
    char     msid[96];
} WrtcSdpSsrc;

typedef struct WrtcSdpSsrcGroup
{
    char     semantics[8];      /* "FID" (RTX), "SIM", "FEC-FR" */
    int      n;
    uint32_t ssrcs[4];
} WrtcSdpSsrcGroup;

typedef struct WrtcSdpCandidate
{
    char     foundation[33];
    uint16_t component;        /* 1 = RTP (com rtcp-mux, o unico) */
    char     transport[8];     /* "udp" */
    uint32_t priority;
    char     address[80];      /* IP ou nome mDNS "xxxx.local" */
    uint16_t port;
    char     type[8];           /* host, srflx, prflx, relay */
    char     raddr[64];
    uint16_t rport;
    int      generation;           /* -1 = nao informado */
} WrtcSdpCandidate;

typedef struct WrtcSdpMedia
{
    WrtcSdpType    type;
    char           type_text[16];  /* "audio", "video", "application" */
    uint16_t       port;           /* 0 = rejeitada */
    char           protocol[32];   /* "UDP/TLS/RTP/SAVPF", "UDP/DTLS/SCTP" */
    char           format_app[32]; /* "webrtc-datachannel" */

    char           mid[32];
    WrtcSdpDirection direction;
    int            rtcp_mux, rtcp_rsize, bundle_only;

    char           ice_ufrag[64];
    char           ice_pwd[257];
    int            ice_trickle;
    char           fp_alg[16];      /* "sha-256" */
    char           fp[100];         /* "AB:CD:..." */
    WrtcSdpSetup   setup;

    int            n_codecs;        /* na ordem da linha m= (preferencia) */
    WrtcSdpCodec   codecs[WRTC_SDP_MAX_CODECS];
    int            n_ext;
    WrtcSdpExt     ext[WRTC_SDP_MAX_EXT];
    char           msid[128];
    int            n_ssrc;
    WrtcSdpSsrc    ssrc[WRTC_SDP_MAX_SSRC];
    int            n_groups;
    WrtcSdpSsrcGroup groups[WRTC_SDP_MAX_GROUPS];

    uint16_t       sctp_port;
    uint32_t       max_message;

    int            n_candidates;
    WrtcSdpCandidate candidates[WRTC_SDP_MAX_CANDIDATES];
    int            end_of_candidates;
    /* Candidatos validos alem de WRTC_SDP_MAX_CANDIDATES: contados e descartados, sem recusar a
     * oferta. Uma maquina com muitas interfaces (VPN, Docker, WSL, varios IPv6) passa do limite
     * facil, e recusar o SDP inteiro deixava a conexao sem nenhum candidato. */
    int            candidates_ignored;
    /* Codecs com fmtp maior que WrtcSdpCodec.fmtp (A14, pendencia 4.3): tirados da lista e
     * contados, como os candidatos. Antes o SDP inteiro era recusado -- um codec exotico com
     * parametros longos derrubava a negociacao de todos os outros. Truncar nao serve: o parametro
     * cortado mudaria o significado (um profile-level-id ou um sprop-parameter-sets pela metade). */
    int            codecs_ignored;
} WrtcSdpMedia;

typedef struct WrtcSdp
{
    uint64_t session_id;
    uint64_t session_version;
    int      ice_lite;
    int      extmap_allow_mixed;
    int      n_bundle;
    char     bundle[WRTC_SDP_MAX_MEDIAS][32];
    /* padroes de sessao (copiados para as midias na leitura) */
    char     ice_ufrag[64];
    char     ice_pwd[257];
    int      ice_trickle;
    char     fp_alg[16];
    char     fp[100];
    WrtcSdpSetup setup;

    int           n_medias;
    WrtcSdpMedia* medias;         /* WRTC_SDP_MAX_MEDIAS posicoes, no pool */
} WrtcSdp;

WrtcSdp* wrtc_sdp_create(void);
void     wrtc_sdp_destroy(WrtcSdp* s);
void     wrtc_sdp_clear(WrtcSdp* s);

/* Le o texto (CRLF ou LF). Em erro o conteudo de s e indefinido (limpe ou descarte). */
int      wrtc_sdp_read(WrtcSdp* s, const char* text, size_t n);
/* Escreve com CRLF. Devolve o tamanho (sem o '\0' final, que tambem e escrito) ou erro. */
int      wrtc_sdp_write(const WrtcSdp* s, char* buf, size_t cap);

/* Montagem (gerar oferta/resposta). NULL se passou do limite. */
WrtcSdpMedia* wrtc_sdp_new_media(WrtcSdp* s, WrtcSdpType type);
WrtcSdpCodec* wrtc_sdp_new_codec(WrtcSdpMedia* m, uint8_t pt, const char* name, uint32_t clock_rate, uint8_t channels);

/* Consultas. */
const WrtcSdpMedia* wrtc_sdp_media_by_mid(const WrtcSdp* s, const char* mid);
const WrtcSdpCodec* wrtc_sdp_codec_by_pt(const WrtcSdpMedia* m, uint8_t pt);
/* PT do RTX associado (fmtp apt=pt), ou -1. */
int      wrtc_sdp_rtx_for(const WrtcSdpMedia* m, uint8_t pt);
int      wrtc_sdp_codec_has_fb(const WrtcSdpCodec* c, const char* fb);
/* Valor de um parametro do fmtp ("profile-level-id" em "a=1;profile-level-id=42e01f"). */
int      wrtc_sdp_fmtp_value(const char* fmtp, const char* name, char* value, size_t cap);

/* Uma linha de candidato ("candidate:..." com ou sem "a="), como vem no trickle ICE. */
int      wrtc_sdp_candidate_read(const char* line, WrtcSdpCandidate* c);
int      wrtc_sdp_candidate_write(const WrtcSdpCandidate* c, char* buf, size_t cap);   /* sem "a=" */

/* H.264 (RFC 6184): profile-level-id e packetization-mode do fmtp. */
typedef struct WrtcH264Profile
{
    uint8_t profile_idc;
    uint8_t profile_iop;
    uint8_t level_idc;
    int     packetization_mode;     /* 0 se ausente */
    int     level_asymmetry;        /* level-asymmetry-allowed=1 */
} WrtcH264Profile;
int      wrtc_sdp_h264_profile(const char* fmtp, WrtcH264Profile* p);
/* Mesmo perfil (o nivel pode diferir) e mesmo packetization-mode: um decodifica o outro. */
int      wrtc_h264_compatible(const WrtcH264Profile* a, const WrtcH264Profile* b);
/* Constrained Baseline: o perfil que todo navegador decodifica. */
int      wrtc_h264_constrained_baseline(const WrtcH264Profile* p);

#ifdef __cplusplus
}
#endif

#endif
