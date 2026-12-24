//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (conexao): negociacao oferta/resposta (JSEP, RFC 8829), sem threads e sem I/O.
//
//  Guarda o que a conexao precisa da negociacao, ja resolvido: por trilha (audio ou video), o
//  codec escolhido (e o RTX dele), o feedback RTCP e as extensoes combinados, a direcao, os SSRC
//  dos dois lados; o canal de dados (porta SCTP e tamanho maximo do outro lado); ICE e DTLS do
//  outro lado e o papel DTLS.
//
//  Escolhas (na medida do servidor de video):
//    - BUNDLE sempre: um transporte so para todas as secoes (a primeira secao leva os candidatos);
//    - um codec por trilha, o mesmo nos dois sentidos. Quem responde escolhe pela preferencia da
//      trilha (ou, sem ela, pela ordem de quem ofereceu) e responde so com ele e o RTX dele;
//    - quem oferece e ICE controlling e DTLS actpass; quem responde e active (cliente DTLS),
//      a nao ser que a oferta tenha dito active;
//    - uma secao de audio ou video sem codec em comum e recusada (porta 0); uma secao oferecida
//      sem trilha nossa do mesmo tipo vira trilha so de recepcao (nova = 1).
//  Depois da primeira troca, aceita reinicio do ICE (credenciais novas, mesmas secoes e mesmo
//  certificado DTLS); renegociacao de trilhas ou codecs devolve WRTC_ERROR_STATE.

#ifndef WRTC_NEGOTIATION_H
#define WRTC_NEGOTIATION_H

#include "base/wrtc_base.h"
#include "sdp/wrtc_sdp.h"
#include "media/wrtc_format.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_NEG_MAX_TRACKS   8
#define WRTC_NEG_MAX_FORMATS  8
#define WRTC_EXT_MID           "urn:ietf:params:rtp-hdrext:sdes:mid"
#define WRTC_EXT_TWCC          "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"

typedef enum WrtcJsep
{
    WRTC_JSEP_STABLE = 0,
    WRTC_JSEP_LOCAL_OFFER,               /* mandamos a oferta, esperando a resposta */
    WRTC_JSEP_REMOTE_OFFER               /* recebemos a oferta, falta responder */
} WrtcJsep;

typedef struct WrtcCodecNeg
{
    WrtcFormat format;
    char        name[24];
    uint8_t     pt, pt_rtx;               /* pt_rtx 0 = sem RTX */
    uint32_t    clock_rate;
    uint8_t     channels;
    char        fmtp[160];
    int         nack, pli, fir, twcc, remb;
} WrtcCodecNeg;

typedef struct WrtcNegTrack
{
    WrtcSdpType    type;                  /* WRTC_SDP_AUDIO ou WRTC_SDP_VIDEO */
    int            is_new;                  /* criada pela oferta do outro lado (so recebe) */
    WrtcSdpDirection wanted;                  /* o que a aplicacao pediu */
    WrtcSdpDirection direction;               /* o negociado, do nosso ponto de vista */
    int            do_send, receive;         /* da direcao negociada */
    int            refused;              /* porta 0 */
    char           mid[32];
    int            n_formats;            /* preferencia (0 = a ordem padrao) */
    WrtcFormat    formats[WRTC_NEG_MAX_FORMATS];
    WrtcCodecNeg   codec;
    uint8_t        h264_profile, opus_stereo, g711_lei_a;   /* variantes (ver WrtcTrackConfig) */
    uint8_t        ext_mid, ext_twcc;     /* ids combinados (0 = sem) */
    uint32_t       ssrc, ssrc_rtx;        /* nossos */
    uint32_t       ssrc_remote, ssrc_rtx_remote;   /* do outro lado (0 = nao anunciado: aprende pelo mid) */
    char           stream[64], id[64];     /* msid nosso */
} WrtcNegTrack;

/* Uma secao m= da troca, na ordem (a resposta repete a ordem da oferta). */
typedef struct WrtcNegSection
{
    int         track;                   /* indice da trilha; -1 = recusada; -2 = canal de dados */
    WrtcSdpType type;
    char        type_text[16], protocol[32], format_app[32], mid[32];
    uint8_t     pt;                       /* um tipo de carga oferecido (a secao recusada repete) */
} WrtcNegSection;

typedef struct WrtcNegotiation
{
    WrtcJsep       state;
    int            n_sections;
    WrtcNegSection   sections[WRTC_SDP_MAX_MEDIAS];
    int            negotiated;             /* ja houve oferta e resposta */
    int            restart_ice;          /* credenciais locais novas prontas para a proxima oferta */
    int            missing_local_cred;      /* oferta remota de reinicio recebida: falta renovar local antes da resposta */
    int            controlando;           /* ICE: 1 se fomos nos que oferecemos */
    int            dtls_client;          /* -1 ate a negociacao terminar */
    uint64_t       session;
    uint64_t       version;
    char           ufrag[64], pwd[257], fp[100], cname[32];
    int            n_tracks;
    WrtcNegTrack  tracks[WRTC_NEG_MAX_TRACKS];
    int            wants_data;            /* a aplicacao quer canal de dados */
    int            data;                 /* combinado */
    char           mid_data[32];
    uint16_t       sctp_port_remote;
    uint32_t       max_message_remote;   /* 0 = o outro lado nao disse (RFC 8841: 64 KB) */
    /* do outro lado */
    char           ufrag_remote[64], pwd_remote[257], fp_alg_remote[16], fp_remote[100];
    WrtcSdpSetup   setup_remote;
    int            n_candidates_remotes, remote_end_of_candidates;
    WrtcSdpCandidate candidates_remotes[WRTC_SDP_MAX_CANDIDATES];
    int            candidates_remotes_ignored;   /* alem do limite (no SDP ou aqui); vao para o ICE */
} WrtcNegotiation;

/* Credenciais ICE e impressao do certificado nossas; cname dos nossos SSRC. */
void wrtc_neg_init(WrtcNegotiation* n, const char* ufrag, const char* pwd, const char* fingerprint, const char* cname);
/* Trilha nossa (antes da primeira troca). formatos: preferencia (NULL/0 = padrao). Devolve o indice. */
int  wrtc_neg_track(WrtcNegotiation* n, WrtcSdpType type, WrtcSdpDirection wanted, const WrtcFormat* formats, int n_formats,
                     const char* stream, const char* id);
/* Variantes da trilha k, antes da primeira troca (ver WrtcTrackConfig): perfil do H.264 pelo
 * profile_idc (0 = Constrained Baseline), Opus estereo e G.711 lei A. */
int  wrtc_neg_track_variant(WrtcNegotiation* n, int k, uint8_t h264_profile, uint8_t opus_stereo, uint8_t g711_lei_a);
/* Canal de dados (m=application). */
int  wrtc_neg_data(WrtcNegotiation* n);

/* Oferta: os candidatos locais ja conhecidos vao na primeira secao (fim = coleta terminou). */
int  wrtc_neg_offer(WrtcNegotiation* n, const WrtcSdpCandidate* cand, int n_cand, int end, WrtcSdp* output);
int  wrtc_neg_remote_offer(WrtcNegotiation* n, const WrtcSdp* offer);
int  wrtc_neg_answer(WrtcNegotiation* n, const WrtcSdpCandidate* cand, int n_cand, int end, WrtcSdp* output);
int  wrtc_neg_remote_answer(WrtcNegotiation* n, const WrtcSdp* answer);
/* Renova as credenciais ICE locais (para iniciar reinicio em ESTAVEL, ou responder em OFERTA_REMOTA). */
int  wrtc_neg_restart_ice(WrtcNegotiation* n, const char* ufrag, const char* pwd);

/* Trilha pelo mid (indice) ou -1. */
int  wrtc_neg_track_by_mid(const WrtcNegotiation* n, const char* mid);
/* Formato pelo nome do codec ("VP8", "h264", "opus", "PCMU"...); 0 se nao suportamos. */
WrtcFormat wrtc_neg_format(const char* name);

#ifdef __cplusplus
}
#endif

#endif
