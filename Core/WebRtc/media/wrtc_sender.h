//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): envio de um fluxo RTP (um SSRC).
//
//  Um quadro capturado no instante t vira pacotes RTP: o formato da 2.8 corta a carga, o envio
//  poe SEQ, timestamp (ts_inicial + t no relogio do codec), marcador, SSRC e a extensao mid, e
//  entrega ao ritmo (wrtc_pacer). Cada pacote fica no historico para reenvio.
//
//  Feedback recebido:
//    NACK  reenvia o que ainda esta no historico (ate historico_ms), nao repetindo o mesmo
//          pacote antes de 3/4 de RTT (o pedido repetido do outro lado vem um RTT depois, as
//          vezes um pouco antes). Com RTX (RFC 4588) vai no SSRC e tipo de carga do RTX, SEQ
//          proprio, e a carga comeca pelo SEQ original (OSN); sem RTX, o pacote original de novo.
//    PLI/FIR  pedem quadro-chave a quem codifica (wrtc_sender_request_keyframe). FIR repetido (mesmo
//          numero de sequencia do comando) nao conta de novo (RFC 5104 4.3.1.2).
//    NACK de pacote que ja saiu do historico tambem pede quadro-chave: o outro lado nunca vai
//          recebe-lo, e sem a chave so se recupera quando pedir por conta propria (o Chrome espera
//          3 s sem quadro). Um pedido por queda: pacote mandado antes do ultimo pedido de chave
//          (por NACK, PLI ou FIR) ja e coberto pela chave que vem depois.
//    RR    o bloco sobre este SSRC da o RTT (agora - LSR - DLSR) e a perda vista pelo outro lado.
//
//  O SR liga o NTP ao RTP pelo mesmo relogio injetado que deu o timestamp dos quadros: o NTP do
//  instante t e ntp_zero + t; o RTP e ts_inicial + t. Fluxos da mesma conexao (audio e video)
//  devem ter o mesmo ntp_zero: e isso que permite a sincronia labial do outro lado.

#ifndef WRTC_SENDER_H
#define WRTC_SENDER_H

#include "media/wrtc_format.h"
#include "media/wrtc_pacer.h"
#include "rtp/wrtc_rtcp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcSenderConfig
{
    WrtcFormat format;
    uint32_t    ssrc, clock_rate;
    uint8_t     pt;
    uint32_t    ssrc_rtx;            /* 0 = sem RTX: o reenvio repete o pacote original */
    uint8_t     pt_rtx;
    size_t      payload_max;           /* carga RTP maxima; 0 = 1100 */
    uint8_t     ext_mid;             /* id da extensao mid (0 = sem) */
    uint8_t     ext_twcc;            /* id da transport-cc: o envio deixa 2 bytes que o controle preenche na saida */
    char        mid[16];
    uint32_t    history_ms;        /* 0 = 1000 */
    size_t      history_packets;   /* potencia de 2; 0 = 1024; audio sem NACK pode usar 1 */
    uint64_t    ntp_zero;            /* NTP do instante 0 do relogio injetado; 0 = do relogio do sistema */
    int         seq_ts_fixed;        /* 1 = usa seq_inicial e ts_inicial (testes); 0 = sorteados */
    uint16_t    seq_initial;
    uint32_t    ts_initial;
    char        cname[32];
} WrtcSenderConfig;

typedef struct WrtcSenderCounters
{
    long long frames, packets, octets, resends, resends_denied, nacks, plis, firs, rrs, probes;
    long long keyframes_by_nack;           /* pedidos de quadro-chave por NACK de pacote que ja saiu do historico */
} WrtcSenderCounters;

typedef struct WrtcSender WrtcSender;

WrtcSender* wrtc_sender_create(const WrtcSenderConfig* c, uint64_t now_us);
void       wrtc_sender_destroy(WrtcSender* e);
/* Um quadro capturado em 'captura_us': os pacotes vao para o ritmo. Devolve quantos pacotes. */
int        wrtc_sender_frame(WrtcSender* e, WrtcPacer* r, const uint8_t* q, size_t n, int input, uint64_t capture_us, uint64_t now_us);
/* NACK recebido: devolve quantos pacotes foram reenviados. */
int        wrtc_sender_nack(WrtcSender* e, WrtcPacer* r, const uint16_t* seqs, int n, uint64_t now_us);
/* Pacote de sonda de banda (wrtc_control_probe): o maior dos ultimos 16 pacotes do historico de
 * novo, pelo RTX (o outro lado conta como repetido e descarta). Escreve em 'saida' e devolve o
 * tamanho; WRTC_ERROR_SUPPORT sem RTX, 0 com o historico vazio. Nao passa pelo ritmo: a sonda sai
 * de uma vez. */
int        wrtc_sender_probe(WrtcSender* e, uint8_t* output, size_t cap);
void       wrtc_sender_pli(WrtcSender* e);
void       wrtc_sender_fir(WrtcSender* e, uint8_t seq_command);
/* 1 se pediram quadro-chave desde a ultima consulta (zera o pedido). */
int        wrtc_sender_request_keyframe(WrtcSender* e);
/* Pacotes mandados antes de 'agora_us' nao sao mais reenviados (NACK negado): depois de um pedido de
 * quadro-chave, o outro lado vai esperar o quadro-chave e os pacotes velhos so ocupariam a banda. */
void       wrtc_sender_cut_retransmission(WrtcSender* e, uint64_t now_us);
/* Bloco de RR recebido (ignora os de outro SSRC). */
void       wrtc_sender_rr(WrtcSender* e, const WrtcRtcpBlock* b, uint64_t now_us);
/* Escreve o SR deste fluxo (com os blocos dados) e o SDES com o CNAME. */
int        wrtc_sender_sr(WrtcSender* e, uint64_t now_us, WrtcRtcpWriter* w, const WrtcRtcpBlock* blocks, int n);

uint64_t   wrtc_sender_ntp(const WrtcSender* e, uint64_t now_us);          /* NTP de 64 bits do instante */
uint32_t   wrtc_sender_ts(const WrtcSender* e, uint64_t capture_us);         /* timestamp RTP do instante */
uint32_t   wrtc_sender_rtt_us(const WrtcSender* e);                         /* 0 = ainda sem RR */
uint8_t    wrtc_sender_loss(const WrtcSender* e);                          /* fracao do ultimo RR (x/256) */
uint16_t   wrtc_sender_seq(const WrtcSender* e);                            /* proximo SEQ */
const WrtcSenderCounters* wrtc_sender_counters(const WrtcSender* e);

#ifdef __cplusplus
}
#endif

#endif
