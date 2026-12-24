//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (direto): sessao RTP direta entre o servidor e um app (fase 6), sem SDP, ICE,
//  DTLS nem SCTP. Especificacao no plano (6.1).
//
//  Uso (servidor):
//      motor = wrtc_engine_create(NULL);
//      srv = wrtc_direct_server_create(motor, &escuta, tls, &cfg);   // cfg.callback recebe as sessoes
//      ... wrtc_engine_events(motor, -1) ...                          // EV_SESSAO_NOVA traz a sessao
//  Uso (cliente):
//      d = wrtc_direct_connect(motor, &servidor, &cfg);               // cfg.impressao_servidor = TLS
//      ... EV_FLUXOS: a tabela esta pronta (wrtc_direct_flows, wrtc_direct_my_flow) ...
//      wrtc_direct_send_frame(d, fluxo, ...); wrtc_direct_send_object(d, fluxo, ...);
//
//  Um canal de controle em TCP (TLS 1.3 nos modos com chave) abre a sessao, leva comandos que
//  precisam chegar sempre (wrtc_direct_message) e encerra. Video, audio e objetos vao por
//  RTP/RTCP numa porta UDP por sessao em cada lado, separados por SSRC, com a protecao escolhida
//  na sessao (srtp/wrtc_protection.h), retransmissao, FEC (media/fec), controle de banda (TWCC) e
//  sincronia pelo SR.
//
//  Vida: CONECTANDO -> ATIVA; SEM_TRAFEGO depois de 'sem_trafego_ms' sem pacote valido do outro
//  lado (volta a ATIVA sozinha); a queda do canal de controle nao derruba a midia: o cliente o
//  religa sozinho (RETOMA, espera de 0,5 s a 8 s) e o servidor espera 'retoma_ms'; FECHADA por FIM
//  do outro lado ou sem canal por 'retoma_ms'; FALHOU se a abertura falhar.
//
//  Mesmo modelo de threads da conexao WebRTC: a API pode ser chamada de qualquer thread; os
//  callbacks so rodam dentro de wrtc_engine_events, na thread que a chamou.

#ifndef WRTC_DIRECT_H
#define WRTC_DIRECT_H

#include "base/wrtc_base.h"
#include "base/wrtc_udp.h"
#include "engine/wrtc_engine.h"
#include "direct/wrtc_direct_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcDirect WrtcDirect;
typedef struct WrtcDirectServer WrtcDirectServer;

typedef enum WrtcDirectState
{
    WRTC_DIRECT_CONNECTING = 1,
    WRTC_DIRECT_ACTIVE,
    WRTC_DIRECT_NO_TRAFFIC,
    WRTC_DIRECT_CLOSED,
    WRTC_DIRECT_FAILED
} WrtcDirectState;

typedef enum WrtcDirectEv
{
    WRTC_DIRECT_EV_STATE = 1,            /* e.estado (e.motivo no FIM recebido) */
    WRTC_DIRECT_EV_SESSION_NEW,           /* servidor: sessao aceita (e.sessao) */
    WRTC_DIRECT_EV_FLOWS,                /* a tabela de fluxos esta pronta */
    WRTC_DIRECT_EV_FRAME,                /* e.fluxo, e.dados/e.n, e.ts, e.chave, e.captura_ntp_us */
    WRTC_DIRECT_EV_OBJECT,                /* e.fluxo, e.objeto_tipo, e.ts_ref, e.dados/e.n, e.ts */
    WRTC_DIRECT_EV_MESSAGE,              /* e.dados/e.n: comando do outro lado (pelo canal) */
    WRTC_DIRECT_EV_REQUEST_KEYFRAME,            /* e.fluxo: o outro lado pediu quadro-chave */
    WRTC_DIRECT_EV_RATE,                  /* e.taxa_bps: taxa alvo para quem codifica */
    WRTC_DIRECT_EV_CHANNEL                  /* e.canal_ok: o canal de controle caiu (0) ou voltou (1) */
} WrtcDirectEv;

typedef struct WrtcDirectEvent
{
    WrtcDirectEv     type;
    WrtcDirectState state;
    WrtcDirect*      session;
    int              flow;               /* indice na tabela; -1 = nenhum */
    const uint8_t*   data;
    size_t           n;
    uint32_t         ts;
    int              key;
    int64_t          capture_ntp_us;      /* -1 = ainda sem SR */
    uint8_t          object_type;
    uint32_t         ts_ref;              /* objeto: timestamp RTP do quadro de video de referencia */
    uint32_t         rate_bps;
    int              reason;              /* FIM: codigo do outro lado */
    int              channel_ok;
} WrtcDirectEvent;

typedef void (*WrtcDirectFn)(WrtcDirect* d, const WrtcDirectEvent* e, void* user);

/* FEC (WrtcDirectConfig.fec_fixo): 0 = pela perda medida (spec 6.1); 1 = linhas sempre; 2 = linhas e
 * colunas sempre; 3 = desligado. */
enum { WRTC_DIRECT_FEC_AUTO = 0, WRTC_DIRECT_FEC_ROWS_ONLY, WRTC_DIRECT_FEC_ALWAYS_2D, WRTC_DIRECT_FEC_NEVER };

typedef struct WrtcDirectConfig
{
    WrtcDirectFn            callback;
    void*                   user;
    int                     modes;        /* servidor: permitidos; cliente: aceitos (WRTC_PROTECTION_*); 0 = todos */
    int                     fec;          /* WRTC_DIRECT_FEC_ROWS | _2D aceitos; 0 = sem FEC */
    int                     fec_fixed;     /* WRTC_DIRECT_FEC_AUTO etc. (quem manda decide) */
    const WrtcDirectRequest* do_send;        /* fluxos que este lado manda */
    int                     n_send;
    uint32_t                receive;       /* formatos que aceita receber (1 << formato); 0 = todos */
    uint32_t                rate_initial, rate_min, rate_max;   /* bps; 0 = padroes do controle */
    uint32_t                no_traffic_ms;   /* 0 = 3000 */
    uint32_t                resume_ms;        /* sem canal ate fechar; 0 = 120000; UINT32_MAX = sempre */
    const char*             fingerprint_server;   /* cliente: TLS conferindo esta impressao; NULL = TCP simples */
    uint32_t                object_max;       /* bytes; 0 = 1 MB */
} WrtcDirectConfig;

typedef struct WrtcDirectFlowStats
{
    long long frames_env, packets_env, resends, repairs_env, nacks_rx, plis_rx;
    long long keys_requested;             /* dos PLI/FIR, os passados a aplicacao (no maximo 1 a cada 300 ms ou 1,2 RTT) */
    long long frames_rec, packets_rec, lost_count, recovered_fec, repairs_rec, nacks_tx, plis_tx;
    long long fec_bad;                  /* recuperados que nao conferiram (modo verificado: CRC) e foram descartados */
    int       level_fec;                  /* 0 desligado, 1 linhas, 2 linhas e colunas */
} WrtcDirectFlowStats;

typedef struct WrtcDirectStats
{
    WrtcDirectState     state;
    uint32_t             id;              /* da sessao (0 antes da tabela) */
    int                  mode;            /* WRTC_PROTECTION_* (0 antes da tabela) */
    int                  stored;       /* comandos mandados que o outro lado ainda nao confirmou */
    int                  channel_ok, tls, resumptions;
    uint32_t             rate_bps, rtt_us;
    long long            dg_env, dg_rec, bytes_env, bytes_rec, refused_count, messages_env, messages_rec;
    long long            dropped_pacer;   /* video, objeto ou reenvio que esperou demais no ritmo (rede de radio) */
    long long            dropped_video;   /* destes, os de video */
    int                  pacer_limited;      /* o ritmo segura a media em 1,0 x a taxa (a fonte passa dela) */
    uint32_t             pacer_input_bps;   /* o que entra no ritmo (media de ~3 s) */
    long long            probes, probes_rose;  /* pacotes de sonda de banda mandados (depois de queda grande), e as sondas que subiram a taxa */
    int                  n_flows;
    WrtcDirectFlowStats flows[WRTC_DIRECT_MAX_FLOWS];
} WrtcDirectStats;

/* ------------------------------------------------------------------ servidor */

/* Escuta TCP em 'escuta' (porta 0 = efemera). tls = 1: TLS 1.3 com um certificado gerado aqui
 * (impressao em wrtc_direct_server_fingerprint, para configurar nos apps); sem TLS, so os modos
 * verificado e aberto (a chave dos outros iria em claro). */
WrtcDirectServer* wrtc_direct_server_create(WrtcEngine* m, const WrtcAddress* listener, int tls, const WrtcDirectConfig* cfg);
/* Para de aceitar conexoes. As sessoes ja abertas continuam (cada uma e fechada pela aplicacao). */
void        wrtc_direct_server_close(WrtcDirectServer* s);
int         wrtc_direct_server_local(const WrtcDirectServer* s, WrtcAddress* local);
const char* wrtc_direct_server_fingerprint(const WrtcDirectServer* s);    /* NULL sem TLS */

/* ------------------------------------------------------------------ sessao */

WrtcDirect* wrtc_direct_connect(WrtcEngine* m, const WrtcAddress* server, const WrtcDirectConfig* cfg);
/* Manda o FIM (se o canal estiver de pe) e libera tudo. O ponteiro deixa de valer. */
void        wrtc_direct_close(WrtcDirect* d);
/* A tabela (depois de EV_FLUXOS): quantos fluxos copiou. */
int         wrtc_direct_flows(WrtcDirect* d, WrtcDirectFlow* v, int max);
/* Indice na tabela do k-esimo fluxo que este lado pediu para mandar (cfg.envia); -1 se recusado. */
int         wrtc_direct_my_flow(WrtcDirect* d, int k);
int         wrtc_direct_send_frame(WrtcDirect* d, int flow, const uint8_t* q, size_t n, int input_avcc, uint64_t capture_us);
/* Objeto do quadro de video capturado em 'captura_quadro_us' (o video de referencia do fluxo). */
int         wrtc_direct_send_object(WrtcDirect* d, int flow, uint8_t type, uint64_t capture_frame_us, const void* data, size_t n);
int         wrtc_direct_rtp_ts(WrtcDirect* d, int flow, uint64_t capture_us, uint32_t* ts);
/* Comando pelo canal de controle: chega sempre e em ordem (com o canal caido, espera na fila). */
int         wrtc_direct_message(WrtcDirect* d, const void* data, size_t n);
int         wrtc_direct_stats(WrtcDirect* d, WrtcDirectStats* s);
const char* wrtc_direct_state_text(WrtcDirectState e);

#ifdef __cplusplus
}
#endif

#endif
