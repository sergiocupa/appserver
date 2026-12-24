//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (datachannel): canais de dados do WebRTC (RFC 8831) com a abertura em banda
//  pelo DCEP (RFC 8832), sobre uma associacao SCTP nossa (sctp/), de que este objeto e o dono.
//
//  Sem I/O, como as camadas de baixo: entram os pacotes SCTP que o DTLS abriu (wrtc_dc_receive) e
//  o relogio; saem os pacotes SCTP a mandar pelo DTLS (wrtc_dc_next_send) e os eventos.
//  Depois de cada recebe: esvazie os eventos e depois o envio (o ACK de um OPEN, a resposta a um
//  fechamento e os OPEN guardados saem quando os eventos sao lidos).
//
//  Canal = um stream SCTP nos dois sentidos, com o mesmo id. O cliente DTLS usa ids pares e o
//  servidor impares (RFC 8832 6), entao os dois lados abrem ao mesmo tempo sem colidir.
//  Abertura em banda: DATA_CHANNEL_OPEN (tipo de confiabilidade, prioridade, rotulo, protocolo) e
//  DATA_CHANNEL_ACK, com o PPID 50, ordenados e confiaveis. Ate o ACK (ou o primeiro dado do
//  outro lado) chegar, o que quem abriu manda vai ordenado, para nao passar na frente do OPEN.
//  Canal negociado fora (negotiated do W3C): os dois lados criam com o mesmo id, sem DCEP.
//  Mensagens: texto (PPID 51) e binario (53). As vazias vao com os PPID 56 e 57 e um byte que o
//  outro lado descarta, porque o SCTP nao tem DATA vazio.
//  Fechamento: cada lado zera o proprio stream de saida (reset do RFC 6525), depois de mandar o
//  que estava na fila; quem recebe o reset responde com o seu. O canal fecha quando os dois
//  sentidos foram zerados, e o id fica livre de novo.
//  bufferedAmount: bytes do canal que ainda nao sairam para a rede (wrtc_dc_queued), com o aviso
//  de que baixaram ate o limiar (bufferedamountlow).

#ifndef WRTC_DATACHANNEL_H
#define WRTC_DATACHANNEL_H

#include "base/wrtc_base.h"
#include "sctp/wrtc_sctp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcDcConfig
{
    int            dtls_client;          /* 1: nossos ids sao pares; 0: impares */
    size_t         max_message_remote;   /* a=max-message-size do outro lado; 0 = 65536 (RFC 8841 sem o atributo); sem limite: SIZE_MAX */
    WrtcSctpConfig sctp;                  /* portas (a=sctp-port), MTU, janela, max_mensagem que aceitamos... */
} WrtcDcConfig;

/* Os tipos de canal do DCEP (RFC 8832 5.1). Zerado = confiavel. */
typedef enum WrtcDcReliability
{
    WRTC_DC_RELIABLE = 0,
    WRTC_DC_BY_RETRANSMISSIONS,           /* maxRetransmits: 'parametro' retransmissoes no maximo (0 = nenhuma) */
    WRTC_DC_BY_TIME                     /* maxPacketLifeTime: 'parametro' ms de vida */
} WrtcDcReliability;

typedef struct WrtcDcChannelConfig
{
    const char*          label;          /* label; NULL = "" */
    const char*          protocol;       /* NULL = "" */
    int                  unordered;    /* ordered: false */
    WrtcDcReliability reliability;
    uint32_t             parametro;
    uint16_t             priority;      /* 0 = 256 */
    int                  negotiated;       /* 1: id combinado fora (sem DCEP) */
    uint16_t             id;              /* so com negociado */
} WrtcDcChannelConfig;

typedef enum WrtcDcState
{
    WRTC_DC_NONE = 0,                   /* id sem canal */
    WRTC_DC_OPENING,                      /* nosso, esperando a associacao abrir */
    WRTC_DC_OPEN,
    WRTC_DC_CLOSING
} WrtcDcState;

typedef struct WrtcDcInfo
{
    WrtcDcState         state;
    int                  our;           /* aberto deste lado */
    int                  ack;             /* nosso: o outro lado ja confirmou (dai pode ir nao ordenado) */
    int                  unordered, negotiated;
    WrtcDcReliability reliability;
    uint32_t             parametro;
    uint16_t             priority;
    const char*          label;          /* do objeto: validos enquanto o canal existir */
    const char*          protocol;
} WrtcDcInfo;

typedef enum WrtcDcEv
{
    WRTC_DC_EV_NONE = 0,
    WRTC_DC_EV_CONNECTED,                 /* a associacao SCTP abriu */
    WRTC_DC_EV_OPEN,                    /* canal pronto; 'novo' = aberto pelo outro lado (o ondatachannel do W3C) */
    WRTC_DC_EV_MESSAGE,
    WRTC_DC_EV_QUEUE_LOW,             /* a fila do canal baixou ate o limiar (bufferedamountlow) */
    WRTC_DC_EV_CLOSING,                  /* o outro lado comecou a fechar o canal */
    WRTC_DC_EV_CLOSED,                   /* os dois sentidos fechados: o id fica livre */
    WRTC_DC_EV_ASSOCIATION_CLOSED         /* SHUTDOWN ou ABORT ('abortado'); os canais fecharam antes */
} WrtcDcEv;

typedef struct WrtcDcEvent
{
    WrtcDcEv       type;
    uint16_t       channel;
    int            fresh;
    int            binary;               /* MENSAGEM */
    const uint8_t* data;                 /* MENSAGEM: valido ate a proxima chamada de proximo_evento */
    size_t         n;
    int            aborted;
} WrtcDcEvent;

typedef struct WrtcDcCounters
{
    long long abertos, opened_by_peer, closed_count, messages_sent, messages_received,
              bytes_sent, bytes_received,
              discarded,                /* dado sem canal ou com PPID desconhecido */
              dcep_invalid;             /* OPEN/ACK malformado, de tipo desconhecido ou para id em uso */
} WrtcDcCounters;

typedef struct WrtcDc WrtcDc;

WrtcDc*  wrtc_dc_create(const WrtcDcConfig* c, uint64_t now_us);
void     wrtc_dc_destroy(WrtcDc* d);
/* INIT da associacao (no WebRTC os dois lados chamam). */
int      wrtc_dc_connect(WrtcDc* d, uint64_t now_us);
int      wrtc_dc_receive(WrtcDc* d, const uint8_t* p, size_t n, uint64_t now_us);
int      wrtc_dc_next_send(WrtcDc* d, uint8_t* buf, size_t cap, uint64_t now_us);
void     wrtc_dc_tick(WrtcDc* d, uint64_t now_us);
uint64_t wrtc_dc_deadline(const WrtcDc* d);
/* 1 com um evento, 0 se nao ha. */
int      wrtc_dc_next_event(WrtcDc* d, WrtcDcEvent* e);

/* Abre um canal: devolve o id (>= 0) ou erro. Pode ser antes de a associacao abrir (o OPEN sai
 * quando ela abrir, e o ABERTO vem entao). WRTC_ERROR_STATE com a associacao fechada; negociado
 * com id em uso: WRTC_ERROR_ARGUMENT; sem id livre: WRTC_ERROR_MEMORY. */
int      wrtc_dc_open(WrtcDc* d, const WrtcDcChannelConfig* c, uint64_t now_us);
/* Mensagem de 0 a max_mensagem_remota bytes. WRTC_ERROR_STATE se o canal nao esta aberto,
 * WRTC_ERROR_SUPPORT se grande demais. */
int      wrtc_dc_send(WrtcDc* d, uint16_t channel, int binary, const void* data, size_t n, uint64_t now_us);
/* Fecha o canal: o que ja estava na fila sai antes. */
int      wrtc_dc_close(WrtcDc* d, uint16_t channel, uint64_t now_us);
/* SHUTDOWN (termina a fila) ou ABORT da associacao inteira. */
int      wrtc_dc_shutdown(WrtcDc* d, int do_abort, uint64_t now_us);

size_t   wrtc_dc_queued(const WrtcDc* d, uint16_t channel);
/* bufferedAmountLowThreshold: POUCO_NA_FILA quando a fila, que passou dele, baixar ate ele. */
int      wrtc_dc_threshold(WrtcDc* d, uint16_t channel, size_t bytes);
int      wrtc_dc_info(const WrtcDc* d, uint16_t channel, WrtcDcInfo* output);
const WrtcDcCounters* wrtc_dc_counters(const WrtcDc* d);
const WrtcSctp*         wrtc_dc_sctp(const WrtcDc* d);

#ifdef __cplusplus
}
#endif

#endif
