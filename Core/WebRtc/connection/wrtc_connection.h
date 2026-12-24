//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (conexao): a conexao WebRTC (o RTCPeerConnection, na medida do servidor de
//  video). Junta tudo: ICE (com STUN/TURN), DTLS, SRTP, RTP/RTCP com NACK, PLI/FIR, TWCC e ritmo,
//  e o canal de dados (SCTP + DCEP), num transporte so (BUNDLE, rtcp-mux, RFC 7983).
//
//  Uso:
//      conexao = wrtc_connection_create(motor, &cfg);             // sockets, ICE coletando (host ja pronto)
//      wrtc_connection_track(...) / wrtc_connection_data(...)      // o que vai na negociacao
//      quem oferece:  wrtc_connection_offer -> sinalizacao -> wrtc_connection_remote_answer
//      quem responde: wrtc_connection_remote_offer -> wrtc_connection_answer -> signaling
//      candidatos novos (trickle) chegam no evento CANDIDATO; os do outro lado, por
//      wrtc_connection_remote_candidate;
//      CONECTADA: wrtc_connection_send_frame, wrtc_connection_channel / _canal_envia ...
//      wrtc_connection_close(conexao).
//  Todas as funcoes podem ser chamadas de qualquer thread (uma trava por conexao). Os eventos
//  chegam no callback da configuracao, so dentro de wrtc_engine_events (na thread que a chama).
//  Uso fora de ordem (resposta sem oferta, quadro antes de conectar, trilha depois de negociar)
//  devolve WRTC_ERROR_STATE e nao muda nada.
//
//  Relogio: captura_us e o mesmo relogio de wrtc_now_us (monotonico, us).
//  Canal de dados: o id depende do papel DTLS, sabido so depois da negociacao; por isso
//  wrtc_connection_channel so vale depois dela (antes, wrtc_connection_data pede a secao m=application).

#ifndef WRTC_CONNECTION_H
#define WRTC_CONNECTION_H

#include "base/wrtc_base.h"
#include "base/wrtc_udp.h"
#include "sdp/wrtc_sdp.h"
#include "media/wrtc_format.h"
#include "datachannel/wrtc_datachannel.h"
#include "engine/wrtc_engine.h"
#include "ice/wrtc_ice.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcConnection WrtcConnection;

typedef enum WrtcConnectionState
{
    WRTC_CONNECTION_NEW = 0,
    WRTC_CONNECTION_CONNECTING,              /* ICE verificando ou DTLS no handshake */
    WRTC_CONNECTION_CONNECTED,               /* ICE e DTLS prontos */
    WRTC_CONNECTION_DISCONNECTED,            /* ICE sem consentimento ha mais de 10 s (pode voltar) */
    WRTC_CONNECTION_FAILED,
    WRTC_CONNECTION_CLOSED                  /* o outro lado encerrou o DTLS, ou fechamos */
} WrtcConnectionState;

typedef enum WrtcConnectionEv
{
    WRTC_CONNECTION_EV_STATE = 1,           /* e.estado */
    WRTC_CONNECTION_EV_CANDIDATE,            /* e.texto: "candidate:..." para mandar ao outro lado */
    WRTC_CONNECTION_EV_END_OF_CANDIDATES,
    WRTC_CONNECTION_EV_TRACK,               /* trilha nova da oferta do outro lado (so recebe): e.trilha */
    WRTC_CONNECTION_EV_FRAME,               /* e.trilha, e.dados/e.n, e.ts, e.chave, e.captura_ntp_us */
    WRTC_CONNECTION_EV_REQUEST_KEYFRAME,           /* o outro lado pediu quadro-chave (PLI ou FIR): e.trilha */
    WRTC_CONNECTION_EV_RATE,                 /* taxa alvo para quem codifica: e.taxa_bps */
    WRTC_CONNECTION_EV_CHANNEL_OPEN,         /* e.canal, e.novo (aberto pelo outro lado) */
    WRTC_CONNECTION_EV_CHANNEL_MESSAGE,       /* e.canal, e.binario, e.dados/e.n */
    WRTC_CONNECTION_EV_CHANNEL_QUEUE_LOW,  /* e.canal */
    WRTC_CONNECTION_EV_CHANNEL_CLOSED         /* e.canal */
} WrtcConnectionEv;

typedef struct WrtcConnectionEvent
{
    WrtcConnectionEv     type;
    WrtcConnectionState state;
    int               track, channel, fresh, binary, key;
    const uint8_t*    data;              /* valido durante o callback */
    size_t            n;
    const char*       text;
    uint32_t          ts;
    int64_t           capture_ntp_us;     /* instante de captura no relogio de parede do outro lado (pelo SR); -1 = ainda sem SR */
    uint32_t          rate_bps;
} WrtcConnectionEvent;

typedef void (*WrtcConnectionFn)(WrtcConnection* c, const WrtcConnectionEvent* e, void* user);

typedef struct WrtcIceServer
{
    WrtcAddress address;
    const char*  user;                 /* NULL = STUN; com usuario e senha, TURN */
    const char*  password;
} WrtcIceServer;

typedef struct WrtcConnectionConfig
{
    WrtcConnectionFn          callback;
    void*                  user;
    const WrtcAddress*    locais;        /* IPs dos candidatos host (porta ignorada); n_locais 0 = os das interfaces */
    int                    n_locais;
    int                    loopback;      /* com n_locais 0: inclui 127.0.0.1 e ::1 */
    const WrtcIceServer* servers;
    int                    n_servers;
    int                    so_relay;      /* 1 = so usa candidatos relay (iceTransportPolicy "relay") */
    uint32_t               rate_initial, rate_min, rate_max;   /* bps do controle de congestionamento; 0 = padroes */
    /* Rede de radio (6.8); 0 = os padroes. ICE: intervalo do consentimento (5 s), sem resposta ate
     * DESCONECTADA (10 s) e ate FALHOU (30 s, RFC 7675). SCTP: teto do RTO (60 s) e retransmissoes
     * seguidas ate desistir da associacao (10). Controle de banda: perdidos seguidos por esse
     * tempo, sem nada recebido no meio, sao o enlace caido e nao entram na perda (0 = conta tudo,
     * como o libwebrtc). wrtc_connection_config_radio preenche os de radio. */
    uint32_t               ice_consent_ms, ice_disconnected_ms, ice_failure_ms;
    uint32_t               sctp_rto_max_ms, sctp_max_retransmissions;
    uint32_t               ignore_blackout_ms;
    /* 1 = quem manda atende o pedido de quadro-chave (PLI, FIR, NACK do que ja saiu do historico)
     * com um quadro-chave logo (ao vivo, 8.4): ai os reenvios do que veio antes sao cortados, o
     * outro lado vai esperar a chave e eles so ocupariam a banda na frente dela. 0 = arquivo: o
     * pedido nao e atendido (o proximo IDR do arquivo resolve) e os reenvios continuam, porque
     * consertam os quadros que ainda vao ser decodificados, inclusive esse IDR */
    int                    keyframe_on_request;
} WrtcConnectionConfig;

/* Perfil de radio (quedas momentaneas de ate ~1 min): consentimento a cada 2 s (a queda e vista
 * antes), DESCONECTADA em 3 s, FALHOU so depois de 90 s; SCTP com RTO de no maximo 2 s (o que
 * ficou parado sai logo que a rede volta, em vez de esperar o RTO dobrado ate 60 s) e 60
 * retransmissoes antes de desistir (~2 min); a queda de 500 ms ou mais nao corta a taxa pela
 * perda. Do outro lado, o Chrome mantem o dele: ele fecha a conexao depois de 30 s sem
 * consentimento. */
void wrtc_connection_config_radio(WrtcConnectionConfig* c);

typedef struct WrtcTrackConfig
{
    WrtcSdpType        type;              /* WRTC_SDP_AUDIO ou WRTC_SDP_VIDEO */
    WrtcSdpDirection     direction;           /* SENDRECV, SENDONLY ou RECVONLY */
    const WrtcFormat* formats;          /* preferencia; NULL = padrao */
    int                n_formats;
    const char*        stream;             /* msid (NULL = "wrtc") */
    const char*        id;
    /* Variantes dentro do formato (0 = o padrao): perfil do H.264 pelo profile_idc (0x42
     * Baseline, 0x4D Main, 0x64 High; 0 = Constrained Baseline 42e01f), Opus estereo
     * (stereo=1;sprop-stereo=1) e G.711 lei A (PCMA no lugar do PCMU). */
    uint8_t            h264_profile;
    uint8_t            opus_stereo;
    uint8_t            g711_lei_a;
} WrtcTrackConfig;

typedef struct WrtcTrackStats
{
    WrtcSdpType type;
    char        mid[32], codec[24];
    int         do_send, receive;
    long long   frames_sent, packets_sent, bytes_sent, resends, nacks_received, plis_received;
    long long   packets_received, frames_received, lost_count, nacks_sent, plis_sent;
    uint32_t    jitter;                   /* unidades do relogio do codec */
} WrtcTrackStats;

typedef struct WrtcConnectionStats
{
    WrtcConnectionState      state;
    int                    ice_state, dtls_state, dtls_client, controlando, restarts_ice;
    WrtcIceCounters      ice;           /* contadores do agente ICE (diagnostico) */
    WrtcAddress           local, remote;  /* do par escolhido */
    int                    via_relay;
    long long              datagrams_sent, datagrams_received, bytes_sent, bytes_received;
    long long              failures_srtp, dropped;
    long long              byes_sent, byes_received;   /* RTCP BYE (4.5): no fechamento, e o do outro lado */
    uint32_t               rtt_us, rate_bps, received_bps;
    long long              channel_messages_sent, channel_messages_received;
    int                    n_tracks;
    WrtcTrackStats tracks[8];
} WrtcConnectionStats;

WrtcConnection* wrtc_connection_create(WrtcEngine* m, const WrtcConnectionConfig* c);
/* Fecha e libera: ao voltar nada mais roda desta conexao e o ponteiro deixa de valer (eventos
 * dela ainda na fila nao sao entregues). Pode ser chamada de dentro do callback de outra conexao. */
void         wrtc_connection_close(WrtcConnection* c);

int          wrtc_connection_track(WrtcConnection* c, const WrtcTrackConfig* t);    /* indice da trilha */
int          wrtc_connection_data(WrtcConnection* c);                                /* pede a secao do canal de dados */
/* SDP para a sinalizacao: tamanho escrito (com '\0') ou erro (WRTC_ERROR_SHORT se 'cap' nao cabe). */
int          wrtc_connection_offer(WrtcConnection* c, char* buf, size_t cap);
int          wrtc_connection_remote_offer(WrtcConnection* c, const char* sdp, size_t n);
int          wrtc_connection_answer(WrtcConnection* c, char* buf, size_t cap);
int          wrtc_connection_remote_answer(WrtcConnection* c, const char* sdp, size_t n);
/* Candidato do outro lado ("candidate:..."); NULL ou "" = fim dos candidatos. */
int          wrtc_connection_remote_candidate(WrtcConnection* c, const char* line);
/* Reinicio do ICE na sessao aberta: gera novas credenciais locais e permite nova wrtc_connection_offer
 * sem refazer DTLS, SRTP nem SCTP/DataChannel. */
int          wrtc_connection_restart_ice(WrtcConnection* c);
/* Troca os sockets locais (mudanca de interface/rede) e prepara reinicio do ICE (n_locais 0 = interfaces). */
int          wrtc_connection_change_network(WrtcConnection* c, const WrtcAddress* locais, int n_locais);

/* Quadro codificado de uma trilha que envia. entrada: H.264/H.265 Annex-B (0) ou AVCC/HVCC (1). */
int          wrtc_connection_send_frame(WrtcConnection* c, int track, const uint8_t* q, size_t n, int input, uint64_t capture_us);
/* Timestamp RTP que o quadro capturado em 'captura_us' leva na trilha (o PTS que vai junto nos
 * metadados pelo canal, para quem recebe casar com o quadro). Vale depois da negociacao. */
int          wrtc_connection_rtp_ts(WrtcConnection* c, int track, uint64_t capture_us, uint32_t* ts);
/* Pede quadro-chave ao outro lado numa trilha que recebe (PLI, ou FIR): para quem grava cortar
 * segmento num quadro-chave (8.5). WRTC_ERROR_STATE: a trilha nao recebe ou ainda nao chegou
 * midia (SSRC desconhecido); WRTC_ERROR_SUPPORT: o outro lado nao negociou PLI nem FIR. */
int          wrtc_connection_request_keyframe(WrtcConnection* c, int track);
/* Canal de dados (depois da negociacao): id >= 0; o ABERTO vem pelo evento. */
int          wrtc_connection_channel(WrtcConnection* c, const WrtcDcChannelConfig* cc);
int          wrtc_connection_channel_send(WrtcConnection* c, uint16_t channel, int binary, const void* data, size_t n);
int          wrtc_connection_channel_close(WrtcConnection* c, uint16_t channel);

WrtcConnectionState wrtc_connection_state(WrtcConnection* c);
int          wrtc_connection_stats(WrtcConnection* c, WrtcConnectionStats* s);
const char*  wrtc_connection_state_text(WrtcConnectionState e);

#ifdef __cplusplus
}
#endif

#endif
