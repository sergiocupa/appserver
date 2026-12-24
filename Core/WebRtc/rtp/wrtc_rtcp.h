//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (rtp): RTCP composto (RFC 3550) e reduzido (RFC 5506), com o feedback do
//  WebRTC: NACK e PLI (RFC 4585), FIR (RFC 5104), REMB (draft-alvestrand-rmcat-remb) e TWCC
//  (draft-holmer-rmcat-transport-wide-cc-extensions-01).
//
//  Leitura: um leitor percorre o composto pacote a pacote, conferindo cabecalho, tamanho e as
//  contagens de cada tipo (o que nao fecha e recusado, nunca lido pela metade). Campos fixos
//  saem prontos; NACK, FIR, REMB e TWCC sao decodificados sob demanda. Tipos que o WebRTC nao
//  usa aqui (XR, APP, outros) passam crus.
//  Escrita: um escritor acrescenta pacotes ao composto. NACK e TWCC sao codificados como o
//  libwebrtc faz, para a regravacao de pacotes do Chrome sair igual.

#ifndef WRTC_RTCP_H
#define WRTC_RTCP_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_RTCP_SR     200
#define WRTC_RTCP_RR     201
#define WRTC_RTCP_SDES   202
#define WRTC_RTCP_BYE    203
#define WRTC_RTCP_APP    204
#define WRTC_RTCP_RTPFB  205        /* FMT 1 NACK, 15 TWCC */
#define WRTC_RTCP_PSFB   206        /* FMT 1 PLI, 4 FIR, 15 AFB (REMB) */
#define WRTC_RTCP_XR     207

#define WRTC_RTCP_MAX_BLOCKS   31
#define WRTC_RTCP_MAX_CHUNKS  8
#define WRTC_RTCP_MAX_ITEMS    8

typedef struct WrtcRtcpBlock
{
    uint32_t ssrc;
    uint8_t  fraction;          /* fracao perdida (x/256) */
    int32_t  lost_count;        /* acumulado, 24 bits com sinal */
    uint32_t largest_seq;       /* ciclos << 16 | maior SEQ */
    uint32_t jitter, lsr, dlsr;
} WrtcRtcpBlock;

typedef struct WrtcRtcpSdesItem { uint8_t type; uint8_t n; const uint8_t* text; } WrtcRtcpSdesItem;
typedef struct WrtcRtcpSdesChunk { uint32_t ssrc; int n_items; WrtcRtcpSdesItem items[WRTC_RTCP_MAX_ITEMS]; } WrtcRtcpSdesChunk;

typedef struct WrtcRtcpPacket
{
    uint8_t        type;              /* PT */
    uint8_t        fmt;               /* RC ou FMT (5 bits) */
    uint8_t        n_padding;   /* bytes de preenchimento no fim (P), contagem incluida */
    const uint8_t* bytes;             /* o pacote inteiro, dentro do composto */
    size_t         n;
    uint32_t       ssrc;              /* remetente (SR, RR, feedback); primeiro pedaco no SDES */
    /* SR */
    uint64_t       ntp;
    uint32_t       rtp_ts, packets, octets;
    /* SR e RR */
    int            n_blocks;
    WrtcRtcpBlock  blocks[WRTC_RTCP_MAX_BLOCKS];
    const uint8_t* extension;          /* extensao de perfil depois dos blocos (SR/RR), crua */
    size_t         n_extension;
    /* SDES */
    int                n_chunks;
    WrtcRtcpSdesChunk chunks[WRTC_RTCP_MAX_CHUNKS];
    /* BYE */
    int            n_bye;
    uint32_t       bye[WRTC_RTCP_MAX_BLOCKS];
    const uint8_t* reason;
    uint8_t        n_reason;
    /* feedback (RTPFB/PSFB) */
    uint32_t       ssrc_media;
    const uint8_t* fci;
    size_t         n_fci;
} WrtcRtcpPacket;

typedef struct WrtcRtcpReader { const uint8_t* d; size_t n, pos; } WrtcRtcpReader;

void wrtc_rtcp_reader(WrtcRtcpReader* l, const uint8_t* d, size_t n);
/* 1 = leu um pacote; 0 = fim do composto; negativo = malformado (e o leitor para). */
int  wrtc_rtcp_next(WrtcRtcpReader* l, WrtcRtcpPacket* p);
/* Confere o composto inteiro; devolve quantos pacotes ou erro. */
int  wrtc_rtcp_validate(const uint8_t* d, size_t n);

/* Decodificacao sob demanda do feedback. */
int  wrtc_rtcp_nack(const WrtcRtcpPacket* p, uint16_t* seqs, int max);           /* SEQs perdidos */
/* O mesmo NACK em pedacos: a partir do byte *pos do FCI, ate 'max' SEQs (max >= 17, o que um par
 * PID/BLP rende), sem cortar um par no meio; avanca *pos. Devolve quantos (0 = acabou). Para
 * NACK grande (o Chrome manda ate 1000 SEQs depois de uma queda): wrtc_rtcp_nack com um vetor
 * menor recusa o NACK inteiro. */
int  wrtc_rtcp_nack_from(const WrtcRtcpPacket* p, size_t* pos, uint16_t* seqs, int max);
typedef struct WrtcRtcpFir { uint32_t ssrc; uint8_t seq; } WrtcRtcpFir;
int  wrtc_rtcp_fir(const WrtcRtcpPacket* p, WrtcRtcpFir* v, int max);
int  wrtc_rtcp_remb(const WrtcRtcpPacket* p, uint64_t* bps, uint32_t* ssrcs, int max);   /* devolve quantos SSRC */

typedef struct WrtcTwcc
{
    uint32_t ssrc, ssrc_media;
    uint16_t base_seq, n_status;
    int32_t  ref_time;               /* 24 bits com sinal, em unidades de 64 ms */
    uint8_t  fb_count;
} WrtcTwcc;
typedef struct WrtcTwccPacket
{
    uint16_t seq;
    uint8_t  symbol;                 /* 0 nao chegou, 1 delta pequeno, 2 delta grande */
    int16_t  delta;                   /* unidades de 250 us (so se chegou) */
} WrtcTwccPacket;
/* Devolve n_status ou erro (inclusive se 'max' nao comporta). */
int  wrtc_rtcp_twcc(const WrtcRtcpPacket* p, WrtcTwcc* cab, WrtcTwccPacket* v, int max);

/* ------------------------------------------------------------------ escrita */

typedef struct WrtcRtcpWriter { uint8_t* buf; size_t cap, n; int error; } WrtcRtcpWriter;

void wrtc_rtcp_writer(WrtcRtcpWriter* w, uint8_t* buf, size_t cap);
int  wrtc_rtcp_put_sr(WrtcRtcpWriter* w, uint32_t ssrc, uint64_t ntp, uint32_t rtp_ts, uint32_t packets, uint32_t octets,
                      const WrtcRtcpBlock* b, int n);
int  wrtc_rtcp_put_rr(WrtcRtcpWriter* w, uint32_t ssrc, const WrtcRtcpBlock* b, int n);
int  wrtc_rtcp_put_sdes(WrtcRtcpWriter* w, const WrtcRtcpSdesChunk* chunks, int n);
int  wrtc_rtcp_put_cname(WrtcRtcpWriter* w, uint32_t ssrc, const char* cname);
int  wrtc_rtcp_put_bye(WrtcRtcpWriter* w, const uint32_t* ssrcs, int n, const char* reason, size_t n_reason);
int  wrtc_rtcp_put_nack(WrtcRtcpWriter* w, uint32_t ssrc, uint32_t ssrc_media, const uint16_t* seqs, int n);
int  wrtc_rtcp_put_pli(WrtcRtcpWriter* w, uint32_t ssrc, uint32_t ssrc_media);
int  wrtc_rtcp_put_fir(WrtcRtcpWriter* w, uint32_t ssrc, const WrtcRtcpFir* v, int n);
int  wrtc_rtcp_put_remb(WrtcRtcpWriter* w, uint32_t ssrc, uint64_t bps, const uint32_t* ssrcs, int n);
int  wrtc_rtcp_put_twcc(WrtcRtcpWriter* w, const WrtcTwcc* cab, const WrtcTwccPacket* v, int n);
int  wrtc_rtcp_put_raw(WrtcRtcpWriter* w, const WrtcRtcpPacket* p);
/* Regrava um pacote lido a partir dos campos (o cru so para XR, APP e desconhecidos). */
int  wrtc_rtcp_rewrite(WrtcRtcpWriter* w, const WrtcRtcpPacket* p);

#ifdef __cplusplus
}
#endif

#endif
