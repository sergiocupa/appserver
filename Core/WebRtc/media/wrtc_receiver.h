//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): recepcao de um fluxo RTP (um SSRC, e o RTX dele).
//
//  Os pacotes (ja abertos pelo SRTP) entram numa janela indexada pelo SEQ estendido e saem para
//  o desempacotador da 2.8 sempre em ordem, sem repetidos. Quem chama pede os quadros prontos
//  (wrtc_receiver_frame), em ordem de SEQ.
//
//  Lacuna na sequencia:
//    - com NACK negociado, o SEQ que falta e pedido depois de espera_reordem_ms (pode so estar
//      fora de ordem), de novo a cada 1,25 RTT (minimo 10 ms; o reenvio ainda passa pelo ritmo
//      do outro lado), ate 10 vezes;
//    - o pacote que nao chega em espera_max_ms (automatico: 4 RTT + espera_reordem, entre 200 ms
//      e 1 s; sem NACK, espera_reordem ou 50 ms) e dado por perdido: o desempacotador ve a
//      lacuna, descarta o quadro e espera um quadro-chave;
//    - perda grande demais para NACK (mais da metade da janela) vai direto para o pedido de
//      quadro-chave.
//  No comeco do fluxo, um pacote anterior ao primeiro que chegou (fora de ordem) ainda entra: a
//  janela recua enquanto nada foi entregue.
//  Pedido de quadro-chave: PLI (ou FIR, se so ele foi negociado), no maximo um a cada
//  intervalo_chave_ms enquanto o desempacotador estiver esperando.
//
//  RTX (RFC 4588): carga = SEQ original (2 bytes) + carga original. RTX so com padding (sonda de
//  banda do Chrome) e ignorado; RTX de pacote que ja chegou conta como repetido.
//  Estatistica do RFC 3550 so com os pacotes do SSRC de midia (o recuperado por RTX nao conta
//  na perda nem no jitter, como no libwebrtc). SR do remetente: LSR/DLSR do bloco de relatorio
//  e o instante de captura de cada quadro (wrtc_sync).

#ifndef WRTC_RECEIVER_H
#define WRTC_RECEIVER_H

#include "media/wrtc_format.h"
#include "media/wrtc_stats.h"
#include "media/wrtc_sync.h"
#include "rtp/wrtc_rtcp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_NACK_MAX_ATTEMPTS 10

typedef struct WrtcReceiverConfig
{
    WrtcFormat format;
    uint32_t    ssrc, clock_rate;
    uint8_t     pt;
    uint32_t    ssrc_rtx;             /* 0 = sem RTX */
    uint8_t     pt_rtx;
    uint32_t    local_ssrc;           /* remetente dos NACK, PLI e FIR */
    int         nack, pli, fir;       /* rtcp-fb negociado */
    uint32_t    wait_max_ms;        /* 0 = automatico */
    uint32_t    wait_reorder_ms;    /* espera antes do primeiro NACK */
    uint32_t    key_interval_ms;   /* 0 = 200 */
    size_t      capacity;           /* pacotes na janela, potencia de 2; 0 = 1024 */
    size_t      limit_frame;        /* 0 = 4 MB */
} WrtcReceiverConfig;

typedef struct WrtcReceiverCounters
{
    long long packets, rtx, probes, repeated, late_count, recovered, given_up, out_of_window,
              malformed, nacks, packets_nack, plis, firs, requests_large;
} WrtcReceiverCounters;

typedef struct WrtcReceiver WrtcReceiver;

WrtcReceiver* wrtc_receiver_create(const WrtcReceiverConfig* c);
void          wrtc_receiver_destroy(WrtcReceiver* r);
/* Um pacote RTP em claro (midia ou RTX). 1 se entrou na janela, 0 se ignorado (repetido,
 * sonda, de outro SSRC), erro se malformado. */
int           wrtc_receiver_rtp(WrtcReceiver* r, const uint8_t* p, size_t n, uint64_t now_us);
/* Proximo quadro pronto, em ordem: 1 com o quadro (valido ate a proxima chamada), 0 se nao ha. */
int           wrtc_receiver_frame(WrtcReceiver* r, uint64_t now_us, WrtcFrame* q);
/* Quando chamar de novo (NACK a repetir, pacote a dar por perdido, pedido de chave); UINT64_MAX = nada. */
uint64_t      wrtc_receiver_deadline(const WrtcReceiver* r, uint64_t now_us);
/* Acrescenta o feedback devido agora (NACK, PLI ou FIR). Devolve quantos pacotes RTCP poz. */
int           wrtc_receiver_rtcp(WrtcReceiver* r, uint64_t now_us, WrtcRtcpWriter* w);
/* Bloco de relatorio (RR/SR) sobre este SSRC. */
void          wrtc_receiver_block(WrtcReceiver* r, uint64_t now_us, WrtcRtcpBlock* b);
/* SR do remetente deste SSRC. */
void          wrtc_receiver_sr(WrtcReceiver* r, uint64_t ntp, uint32_t rtp_ts, uint64_t now_us);
/* RTT conhecido do transporte (do nosso SR/RR); padrao 100 ms. */
void          wrtc_receiver_rtt(WrtcReceiver* r, uint32_t rtt_us);
/* Instante NTP (us desde 1900) em que o quadro de timestamp 'ts' foi capturado. */
int           wrtc_receiver_instant(const WrtcReceiver* r, uint32_t ts, int64_t* ntp_us);
/* A aplicacao pede quadro-chave a quem manda (ex.: corte de segmento de uma gravacao, 8.5): PLI
 * (ou FIR) no proximo feedback, com o mesmo intervalo minimo dos pedidos por perda. 1 = pedido;
 * 0 = o remetente nao negociou PLI nem FIR. */
int           wrtc_receiver_request_keyframe(WrtcReceiver* r);

const WrtcReceiverCounters* wrtc_receiver_counters(const WrtcReceiver* r);
const WrtcDepacketizerCounters*   wrtc_receiver_frames(const WrtcReceiver* r);
const WrtcStatistic*        wrtc_receiver_statistic(const WrtcReceiver* r);

#ifdef __cplusplus
}
#endif

#endif
