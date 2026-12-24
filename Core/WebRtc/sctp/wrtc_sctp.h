//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (sctp): associacao SCTP sobre DTLS (RFC 9260, RFC 8261), com confiabilidade
//  parcial (RFC 3758) e reset de stream (RFC 6525), na medida do DataChannel.
//
//  Sem I/O: entram os pacotes SCTP que o DTLS abriu (wrtc_sctp_receive) e o relogio; saem os
//  pacotes a mandar pelo DTLS (wrtc_sctp_next_send) e os eventos (wrtc_sctp_next_event).
//  Uma porta so (a do SDP, a=sctp-port, 5000 por padrao), um caminho so (o do DTLS).
//
//  Abertura: INIT, INIT ACK (com cookie autenticado por HMAC), COOKIE ECHO, COOKIE ACK. Os dois
//  lados podem chamar wrtc_sctp_connect ao mesmo tempo (no WebRTC e o normal): os INIT cruzados
//  viram uma associacao so (RFC 9260 5.2).
//  Dados: mensagens por stream, ordenadas (por SSN) ou nao, fragmentadas no MTU e remontadas do
//  outro lado; os streams com fila revezam a cada mensagem; SACK com lacunas e repetidos, atrasado (200 ms ou a cada 2 pacotes) e na hora
//  quando ha lacuna; retransmissao pelo T3 (RTO de 6.3) e rapida (3 avisos de falta); janela de
//  congestionamento (7.2: partida lenta, prevencao, recuperacao rapida) e a janela do outro lado.
//  Confiabilidade parcial: por mensagem, um maximo de retransmissoes ou um tempo de vida; a
//  vencida e abandonada e o outro lado avanca pelo FORWARD-TSN (pulando o SSN dela).
//  Reset de stream: zera a sequencia de streams de saida; o outro lado sabe pelo pedido e avisa
//  (o DataChannel fecha assim). HEARTBEAT quando ocioso. SHUTDOWN em 3 passos, ABORT.
//  Soma de verificacao: CRC32c (base/wrtc_crc) em todo pacote, gravado em little-endian (RFC 9260
//  apendice B, como o kernel Linux); pacote com soma errada e descartado.
//
//  Uso: depois de cada wrtc_sctp_receive, esvazie wrtc_sctp_next_send (ate dar 0). Assim cada
//  pacote fora de ordem rende o seu SACK (6.7), e o outro lado junta os 3 avisos de falta da
//  retransmissao rapida; recebendo varios antes de esvaziar, sai um SACK so para todos.

#ifndef WRTC_SCTP_H
#define WRTC_SCTP_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcSctpConfig
{
    uint16_t local_port, port_remote;   /* 0 = 5000 */
    uint32_t mtu;                         /* tamanho maximo do pacote SCTP; 0 = 1200 */
    uint32_t window;                      /* a_rwnd anunciado; 0 = 1 MB */
    uint16_t streams;                     /* de saida e de entrada; 0 = 65535 */
    size_t   max_message;                /* 0 = 256 KB */
    uint32_t rto_initial_ms, rto_min_ms, rto_max_ms;   /* 0 = 1000, 200, 60000 */
    uint32_t heartbeat_ms;                /* 0 = 30000 */
    uint32_t max_retransmissions;          /* erros seguidos ate desistir da associacao; 0 = 10 */
    uint8_t  use_initial_tsn;             /* 1 = comeca em tsn_inicial (diagnostico: voltas do TSN); 0 = sorteado */
    uint32_t tsn_initial;
} WrtcSctpConfig;

typedef enum WrtcSctpState
{
    WRTC_SCTP_CLOSED = 0,
    WRTC_SCTP_COOKIE_WAIT,
    WRTC_SCTP_COOKIE_ECHOED,
    WRTC_SCTP_ESTABLISHED,
    WRTC_SCTP_SHUTDOWN_PENDING,
    WRTC_SCTP_SHUTDOWN_SENT,
    WRTC_SCTP_SHUTDOWN_RECEIVED,
    WRTC_SCTP_SHUTDOWN_ACK_SENT,
    WRTC_SCTP_ABORTED
} WrtcSctpState;

typedef enum WrtcSctpEv
{
    WRTC_SCTP_EV_NONE = 0,
    WRTC_SCTP_EV_CONNECTED,
    WRTC_SCTP_EV_MESSAGE,
    WRTC_SCTP_EV_STREAM_RESET,         /* o outro lado zerou a sequencia de saida dele (fecha o canal) */
    WRTC_SCTP_EV_RESET_DONE,             /* o nosso pedido de reset foi atendido */
    WRTC_SCTP_EV_CLOSED,
    WRTC_SCTP_EV_ABORTED
} WrtcSctpEv;

typedef struct WrtcSctpEvent
{
    WrtcSctpEv     type;
    uint16_t       stream;
    uint32_t       ppid;
    int            is_unordered;
    const uint8_t* data;                 /* MENSAGEM: valido ate a proxima chamada */
    size_t         n;
} WrtcSctpEvent;

typedef struct WrtcSctpMessage
{
    uint16_t stream;
    uint32_t ppid;
    int      is_unordered;
    int      max_retransmissions;          /* -1 = sem limite (confiavel) */
    uint32_t life_ms;                     /* 0 = sem limite */
} WrtcSctpMessage;

typedef struct WrtcSctpCounters
{
    long long packets_sent, packets_received, sum_wrong, tag_wrong,
              data_sent, data_received, repeated, retransmissions_t3, retransmissions_fast,
              abandoned_count, forward_tsn, sacks, heartbeats, resets,
              no_space;                 /* DATA descartado: buffer do receptor cheio ou TSN longe demais */
} WrtcSctpCounters;

typedef struct WrtcSctp WrtcSctp;

WrtcSctp*      wrtc_sctp_create(const WrtcSctpConfig* c, uint64_t now_us);
void           wrtc_sctp_destroy(WrtcSctp* s);
/* Manda o INIT (o outro lado pode estar fazendo o mesmo). */
int            wrtc_sctp_connect(WrtcSctp* s, uint64_t now_us);
/* Um pacote SCTP que chegou (dado de aplicacao do DTLS). */
int            wrtc_sctp_receive(WrtcSctp* s, const uint8_t* p, size_t n, uint64_t now_us);
/* Proximo pacote a mandar: tamanho, 0 se nada agora, erro se 'cap' nao cabe. */
int            wrtc_sctp_next_send(WrtcSctp* s, uint8_t* buf, size_t cap, uint64_t now_us);
void           wrtc_sctp_tick(WrtcSctp* s, uint64_t now_us);
/* Quando chamar wrtc_sctp_tick de novo (UINT64_MAX = sem temporizador). */
uint64_t       wrtc_sctp_deadline(const WrtcSctp* s);
/* Poe uma mensagem na fila (copia). WRTC_ERROR_STATE se nao da para mandar, _SUPORTE se grande demais. */
int            wrtc_sctp_send(WrtcSctp* s, const WrtcSctpMessage* m, const void* data, size_t n, uint64_t now_us);
/* 1 com um evento, 0 se nao ha. */
int            wrtc_sctp_next_event(WrtcSctp* s, WrtcSctpEvent* e);
/* Zera a sequencia de saida destes streams (RFC 6525), quando o que ja estava na fila deles sair. */
int            wrtc_sctp_reset(WrtcSctp* s, const uint16_t* streams, int n, uint64_t now_us);
/* SHUTDOWN: termina de mandar o que esta na fila e fecha. */
int            wrtc_sctp_close(WrtcSctp* s, uint64_t now_us);
/* ABORT: fecha na hora. */
int            wrtc_sctp_aborta(WrtcSctp* s, uint64_t now_us);

WrtcSctpState wrtc_sctp_state(const WrtcSctp* s);
size_t         wrtc_sctp_pending(const WrtcSctp* s);           /* bytes na fila e em voo (bufferedAmount) */
size_t         wrtc_sctp_stream_pending(const WrtcSctp* s, uint16_t stream);
size_t         wrtc_sctp_stream_queued(const WrtcSctp* s, uint16_t stream);   /* bytes que ainda nao sairam (sem TSN) */
uint32_t       wrtc_sctp_rto_us(const WrtcSctp* s);
uint32_t       wrtc_sctp_cwnd(const WrtcSctp* s);
const WrtcSctpCounters* wrtc_sctp_counters(const WrtcSctp* s);

/* Diagnostico: o proximo TSN que sai (para conferir a volta de 32 bits). */
uint32_t wrtc_sctp_next_tsn(const WrtcSctp* s);

#ifdef __cplusplus
}
#endif

#endif
