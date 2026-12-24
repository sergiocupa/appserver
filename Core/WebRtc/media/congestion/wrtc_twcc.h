//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): feedback TWCC do lado que recebe
//  (draft-holmer-rmcat-transport-wide-cc-extensions-01).
//
//  Cada pacote RTP que chega com a extensao transport-cc tem a chegada guardada pelo SEQ de
//  transporte (comum a todos os fluxos da conexao). A cada intervalo (100 ms) sai um feedback
//  que cobre do inicio da janela ate o maior SEQ recebido, como o libwebrtc
//  (RemoteEstimatorProxy + TransportFeedback):
//    - tempo de referencia = chegada do primeiro recebido, em multiplos de 64 ms (24 bits);
//    - cada recebido leva o delta desde o anterior em 250 us, arredondado como no libwebrtc;
//      0..255 vai em 1 byte, o resto em 2 bytes com sinal; delta que nao cabe em 16 bits abre
//      outro feedback;
//    - o feedback termina num recebido (os perdidos do fim ficam para o proximo), menos quando a
//      janela comeca com mais perdidos do que cabem num feedback (depois de um corte): esses vao em
//      feedbacks so de perdidos;
//    - pacote que chega atrasado, com SEQ antes da janela, puxa a janela para tras: o proximo
//      feedback o informa como recebido.
//  Sem o feedback, o Chrome nao sobe a taxa do que manda (a estimativa de banda dele vive dele).

#ifndef WRTC_TWCC_H
#define WRTC_TWCC_H

#include "base/wrtc_base.h"
#include "rtp/wrtc_rtcp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_TWCC_URI "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01"

typedef struct WrtcTwccReceiverConfig
{
    uint32_t local_ssrc;                  /* remetente do feedback */
    uint32_t ssrc_media;                  /* um SSRC que o outro lado manda; 0 = o do ultimo pacote recebido,
                                           * como o libwebrtc (ele ignora feedback sobre SSRC que nao e dele) */
    uint32_t interval_ms;                /* 0 = 100 */
    int      max_per_packet;              /* estados por feedback; 0 = 400 */
    uint8_t  fb_initial;                  /* contagem do primeiro feedback */
} WrtcTwccReceiverConfig;

typedef struct WrtcTwccReceiverCounters
{
    long long arrivals, repeated, old, feedbacks, window_backed_off;
} WrtcTwccReceiverCounters;

typedef struct WrtcTwccReceiver WrtcTwccReceiver;

WrtcTwccReceiver* wrtc_twcc_receiver_create(const WrtcTwccReceiverConfig* c);
void              wrtc_twcc_receiver_destroy(WrtcTwccReceiver* r);
/* Pacote RTP (em claro) que chegou: le a extensao 'ext_id'. 1 se tinha, 0 se nao, erro se malformado. */
int               wrtc_twcc_receiver_packet(WrtcTwccReceiver* r, const uint8_t* p, size_t n, uint8_t ext_id, uint64_t arrival_us);
/* A mesma coisa, para quem ja leu o SEQ de transporte. */
void              wrtc_twcc_receiver_arrival(WrtcTwccReceiver* r, uint16_t seq, uint64_t arrival_us);
/* Quando o proximo feedback e devido (UINT64_MAX se nao ha nada a informar). */
uint64_t          wrtc_twcc_receiver_deadline(const WrtcTwccReceiver* r, uint64_t now_us);
/* Escreve o feedback devido (ou ja, com 'forca'): devolve quantos pacotes TWCC poz. */
int               wrtc_twcc_receiver_rtcp(WrtcTwccReceiver* r, uint64_t now_us, WrtcRtcpWriter* w, int force);
const WrtcTwccReceiverCounters* wrtc_twcc_receiver_counters(const WrtcTwccReceiver* r);

/* Delta de chegada em unidades de 250 us, com o arredondamento do libwebrtc; 0 se nao cabe em 16 bits. */
int               wrtc_twcc_delta(int64_t de_us, int64_t ate_us, int16_t* delta);

#ifdef __cplusplus
}
#endif

#endif
