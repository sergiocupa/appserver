//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): ritmo de envio (pacer) de um transporte.
//
//  Quadro grande de video sai de uma vez do empacotador; mandado de uma vez, vira rajada que
//  enche fila de roteador e perde pacote. O ritmo solta os pacotes na taxa alvo vezes um fator
//  (2,5, como o libwebrtc), por um balde furado: cada pacote que sai poe seus bytes no balde, que
//  esvazia na taxa; o proximo so sai com o balde vazio.
//
//  Classes, nesta ordem de prioridade: audio (nao espera o balde, mas conta nele), objeto (sessao
//  direta: pequenos e valem quando chegam no tempo do quadro), reenvio, video, sonda. Dentro da classe, ordem de chegada. Se o pacote mais velho da fila passa de
//  fila_max_ms, a taxa sobe o que for preciso para esvaziar a fila no tempo que resta. Taxa 0 =
//  sem ritmo (tudo sai na hora).
//
//  Modo radio (sessao direta, 6.8): quando a fonte gera mais do que a taxa e nao se adapta (camera
//  com quadro-chave grande, audio de taxa fixa), o 2,5 x deixaria a media passar da banda e o
//  gargalo perderia de tudo, inclusive o audio; e acelerar so despejaria a fila na rede. Entao:
//  nada de acelerar; o que espera mais que fila_max_ms (menos o audio) e descartado (video e
//  reenvio velhos nao servem mais ao vivo); e, enquanto o que entra no ritmo (media de ~3 s) passa
//  de 1,5 x a taxa (na mesma media; ate cair abaixo de 1,2 x), um segundo balde segura a media em
//  1,0 x a taxa,
//  com no maximo 500 ms de rajada acima dela. Fonte que acompanha a taxa sai como no WebRTC
//  (rajadas a 2,5 x): segurar a media nela so criaria fila aqui dentro. O audio sai na hora e
//  conta nos dois baldes.
//
//  Sem I/O: quem chama pergunta o proximo pacote e o prazo. Os pacotes sao copiados para
//  buffers que ficam (nao aloca por pacote depois de aquecido).

#ifndef WRTC_PACER_H
#define WRTC_PACER_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_PACER_AUDIO   0
#define WRTC_PACER_OBJECT  1
#define WRTC_PACER_RETRANSMISSION 2
#define WRTC_PACER_VIDEO   3
#define WRTC_PACER_PROBE   4
#define WRTC_PACER_CLASSES 5

typedef struct WrtcPacerConfig
{
    uint32_t rate_bps;        /* taxa alvo (a do controle de congestionamento) */
    uint32_t factor_x10;       /* 0 = 25 (2,5 x a taxa alvo) */
    uint32_t queue_max_ms;     /* 0 = 2000 */
    size_t   max_packets;     /* 0 = 4096 */
    int      radio;           /* 1 = modo radio (ver acima) */
} WrtcPacerConfig;

typedef struct WrtcPacerCounters
{
    long long entered, left, bytes, dropped, accelerations;
    long long dropped_by_class[WRTC_PACER_CLASSES];
    uint64_t  largest_wait_us;
    int       limited;               /* modo radio: a media esta presa em 1,0 x a taxa */
    uint32_t  input_bps;            /* modo radio: o que entra no ritmo (media de ~3 s) */
} WrtcPacerCounters;

typedef struct WrtcPacer WrtcPacer;

WrtcPacer* wrtc_pacer_create(const WrtcPacerConfig* c);
void       wrtc_pacer_destroy(WrtcPacer* r);
void       wrtc_pacer_rate(WrtcPacer* r, uint32_t rate_bps);
/* Copia o pacote para a fila. WRTC_ERROR_SUPPORT se a fila esta cheia (descartado). */
int        wrtc_pacer_put(WrtcPacer* r, const uint8_t* p, size_t n, int cls, uint64_t now_us);
/* Proximo pacote que pode sair agora: tamanho, 0 se nenhum, WRTC_ERROR_SHORT se 'cap' nao cabe. */
int        wrtc_pacer_next(WrtcPacer* r, uint64_t now_us, uint8_t* buf, size_t cap, int* cls);
/* Quando o proximo pode sair (UINT64_MAX com a fila vazia). */
uint64_t   wrtc_pacer_deadline(const WrtcPacer* r, uint64_t now_us);
/* Tira da fila tudo o que e da classe (conta em descartados). Devolve quantos. */
int        wrtc_pacer_drop(WrtcPacer* r, int cls);
size_t     wrtc_pacer_queue_bytes(const WrtcPacer* r);
const WrtcPacerCounters* wrtc_pacer_counters(const WrtcPacer* r);

#ifdef __cplusplus
}
#endif

#endif
