//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): formatos de carga RTP do WebRTC.
//
//    H.264  RFC 6184 (modo 1: NAL unico, STAP-A, FU-A)     H.265  RFC 7798 (NAL unico, AP, FU)
//    VP8    RFC 7741                                          VP9    RFC 9628
//    AV1    especificacao RTP do AV1 (AOMedia)                Opus   RFC 7587      G.711  RFC 3551
//    Objeto (sessao direta, fase 6): 1 byte de descritor (S) + pedaco; marcador no ultimo
//
//  Empacotador: um quadro inteiro vira cargas RTP de ate 'carga_max' bytes; o ultimo pacote
//  leva o marcador. H.264/H.265 aceitam Annex-B (codigos de inicio) ou AVCC/HVCC (prefixo de
//  tamanho de 4 bytes). Os pedacos saem de tamanho parecido (como o libwebrtc), e NALs pequenos
//  seguidos vao juntos (STAP-A, AP).
//
//  Desempacotador: recebe as cargas em ordem (a ordenacao e da 2.9) e devolve quadros inteiros:
//  H.264/H.265 em Annex-B (codigo de inicio de 4 bytes), AV1 como unidade temporal de baixa
//  sobrecarga (com delimitador e obu_size), VP8/VP9/audio como vieram. Pedaco perdido (lacuna na
//  sequencia, fragmento sem inicio, carga malformada) descarta o quadro inteiro, e tambem o quadro
//  cujo comeco nao e certo (o primeiro do fluxo, sem prova de inicio na carga: S do VP8, B do
//  VP9, N do AV1, AUD ou conjunto de parametros na frente no H.264/H.265); no video, os
//  quadros seguintes ficam retidos ate o proximo quadro-chave e o desempacotador pede um
//  (wrtc_depacketizer_request_keyframe -> PLI). Nunca entrega quadro corrompido.
//
//  Nada aloca por pacote: o desempacotador tem um buffer do quadro (pool) que cresce ate o limite.

#ifndef WRTC_FORMAT_H
#define WRTC_FORMAT_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum WrtcFormat
{
    WRTC_FMT_H264 = 1,
    WRTC_FMT_H265,
    WRTC_FMT_VP8,
    WRTC_FMT_VP9,
    WRTC_FMT_AV1,
    WRTC_FMT_OPUS,
    WRTC_FMT_G711,
    WRTC_FMT_OBJECT                      /* objetos sincronizados com o video (sessao direta) */
} WrtcFormat;

#define WRTC_INPUT_ANNEX_B  0     /* 00 00 01 / 00 00 00 01 antes de cada NAL */
#define WRTC_INPUT_SIZE  1     /* AVCC/HVCC: tamanho de 4 bytes antes de cada NAL */

#define WRTC_PACKETIZER_MAX_UNITS 512   /* NALs ou OBUs por quadro */

int wrtc_format_video(WrtcFormat f);
/* O quadro pode ocupar varios pacotes (video e objeto): o marcador fecha o quadro. */
int wrtc_format_fragment(WrtcFormat f);
/* Relogio RTP padrao do formato (90000 no video e no objeto, 48000 no Opus, 8000 no G.711). */
uint32_t wrtc_format_clock(WrtcFormat f);

/* ------------------------------------------------------------------ empacotador */

/* Uma NAL ou OBU dentro do quadro. 'pulo' (so AV1): bytes do obu_size logo depois do cabecalho. */
typedef struct WrtcUnit { size_t pos, n; uint8_t skip; } WrtcUnit;

typedef struct WrtcPacketizer
{
    WrtcFormat    f;
    size_t         payload_max;
    uint16_t       picture_id;              /* VP8/VP9: 15 bits, sobe a cada quadro */
    /* quadro atual */
    const uint8_t* q;
    size_t         n;
    int            key;
    int            n_unid;
    WrtcUnit    unid[WRTC_PACKETIZER_MAX_UNITS];
    int            u;                       /* proxima unidade */
    size_t         inside;                  /* bytes ja enviados da unidade atual (fragmentando) */
    size_t         remain;                  /* pacotes que faltam da unidade fragmentada (VP8/VP9: do quadro) */
    int            packets;                 /* pacotes ja gerados neste quadro */
    size_t         pos;                     /* VP8/VP9/audio: bytes ja enviados */
    uint16_t       width, height;         /* VP9: do cabecalho do quadro-chave (SS) */
    int            split;                  /* H.26x: unidade que comeca pacote novo (0 = nenhuma) */
} WrtcPacketizer;

void wrtc_packetizer_init(WrtcPacketizer* e, WrtcFormat f, size_t payload_max);
/* Comeca um quadro (o buffer tem de durar ate o ultimo wrtc_packetizer_next). */
int  wrtc_packetizer_frame(WrtcPacketizer* e, const uint8_t* frame, size_t n, int input);
/* Proxima carga: tamanho (> 0), 0 se o quadro acabou, ou erro. '*ultimo' = ultimo pacote do
 * quadro: no video leva o marcador; no audio o marcador e outro (comeco de fala, RFC 3551) e
 * fica com quem manda. */
int  wrtc_packetizer_next(WrtcPacketizer* e, uint8_t* payload, size_t cap, int* last);
int  wrtc_packetizer_is_keyframe(const WrtcPacketizer* e);      /* o quadro atual e quadro-chave */

/* ------------------------------------------------------------------ desempacotador */

typedef struct WrtcFrame
{
    const uint8_t* data;                   /* valido ate a proxima chamada */
    size_t         n;
    uint32_t       ts;
    int            key;
} WrtcFrame;

typedef struct WrtcDepacketizerCounters
{
    long long packets, frames, keys, losses, broken_count, held, malformed, key_requests;
    long long late_count;                    /* repetidos ou fora de ordem: descartados (ordenar e da 2.9) */
    long long parameters_repeated;         /* H.26x: SPS/PPS/VPS igual a um ja posto no quadro (descartado) */
} WrtcDepacketizerCounters;

typedef struct WrtcDepacketizer WrtcDepacketizer;

WrtcDepacketizer* wrtc_depacketizer_create(WrtcFormat f, size_t limit_frame);   /* 0 = 4 MB */
void                wrtc_depacketizer_destroy(WrtcDepacketizer* d);
/* Uma carga RTP (sem o padding). Devolve 1 com um quadro em 'q', 0 se ainda nao ha quadro, ou
 * erro (carga malformada, sem suporte ou quadro acima do limite: o quadro em montagem e
 * descartado). Carga vazia (pacote so de padding) so ocupa o numero de sequencia; pacote
 * repetido ou atrasado (sequencia para tras) e ignorado. */
int  wrtc_depacketizer_put(WrtcDepacketizer* d, uint16_t seq, uint32_t ts, int marker, const uint8_t* payload, size_t n, WrtcFrame* q);
/* 1 se e hora de pedir quadro-chave (PLI); zera o pedido. */
int  wrtc_depacketizer_request_keyframe(WrtcDepacketizer* d);
const WrtcDepacketizerCounters* wrtc_depacketizer_counters(const WrtcDepacketizer* d);

/* ------------------------------------------------------------------ objeto (sessao direta) */

/* O quadro de um objeto: tipo (1 byte), 3 reservados (zero) e o timestamp RTP do quadro de video
 * a que ele se refere (4 bytes, big-endian), seguidos dos dados. */
#define WRTC_OBJECT_HEADER 8
enum { WRTC_OBJECT_BINARY = 0, WRTC_OBJECT_TEXT = 1, WRTC_OBJECT_JSON = 2, WRTC_OBJECT_KLV = 3 };
/* Monta cabecalho + dados em 'saida' (dados podem estar no proprio buffer). Tamanho ou erro. */
int  wrtc_object_build(uint8_t type, uint32_t ts_ref, const void* data, size_t n, uint8_t* output, size_t cap);
/* Le o cabecalho de um objeto entregue pelo desempacotador. */
int  wrtc_object_read(const uint8_t* q, size_t n, uint8_t* type, uint32_t* ts_ref, const uint8_t** data, size_t* n_data);

/* ------------------------------------------------------------------ utilitarios de bitstream */

/* Unidades de um quadro H.264/H.265 (sem o codigo de inicio / prefixo). Devolve quantas. */
int  wrtc_nal_units(const uint8_t* q, size_t n, int input, WrtcUnit* v, int max);
/* OBUs de uma unidade temporal AV1 (cada uma com cabecalho; obu_size incluido se havia). */
int  wrtc_av1_obus(const uint8_t* q, size_t n, WrtcUnit* v, int max);
int  wrtc_leb128_read(const uint8_t* p, size_t n, uint64_t* v);              /* bytes usados ou erro */
int  wrtc_leb128_write(uint64_t v, uint8_t* p, size_t cap);              /* bytes escritos */
/* VP9: quadro-chave e tamanho, do cabecalho nao comprimido. */
int  wrtc_vp9_header(const uint8_t* q, size_t n, int* key, uint16_t* width, uint16_t* height);

#ifdef __cplusplus
}
#endif

#endif
