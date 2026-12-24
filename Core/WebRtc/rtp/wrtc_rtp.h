//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (rtp): pacote RTP (RFC 3550) com extensoes de cabecalho (RFC 8285).
//
//  Leitura sem copia: os campos apontam para dentro do buffer de quem chamou. Escrita
//  regrava o mesmo pacote byte a byte: extensao de 1 byte (perfil 0xBEDE) ou de 2 bytes
//  (0x100X, com os 4 bits de aplicacao preservados), perfil desconhecido copiado cru,
//  preenchimento copiado como veio.
//
//  RTP e RTCP dividem a porta (rtcp-mux, RFC 5761): wrtc_rtp_e_rtcp separa pelo segundo byte.

#ifndef WRTC_RTP_H
#define WRTC_RTP_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_RTP_MAX_CSRC   15
#define WRTC_RTP_MAX_EXT    16
#define WRTC_RTP_ONE_BYTE    0xBEDE
#define WRTC_RTP_TWO_BYTES 0x1000

typedef struct WrtcRtpExt
{
    uint8_t        id;
    uint8_t        n;
    const uint8_t* data;
} WrtcRtpExt;

typedef struct WrtcRtp
{
    uint8_t        marker, pt;
    uint16_t       seq;
    uint32_t       ts, ssrc;
    uint8_t        n_csrc;
    uint32_t       csrc[WRTC_RTP_MAX_CSRC];
    uint16_t       profile_ext;      /* 0 = sem extensao; 0xBEDE; 0x100X; outro = bloco cru */
    int            n_ext;
    WrtcRtpExt     ext[WRTC_RTP_MAX_EXT];
    const uint8_t* ext_block;       /* dados da extensao (depois dos 4 bytes de perfil e tamanho) */
    size_t         n_ext_block;
    const uint8_t* payload;
    size_t         n_payload;
    uint8_t        n_padding; /* inclui o ultimo byte (a contagem); 0 = sem P */
    const uint8_t* padding;   /* os bytes como vieram (NULL na escrita = zeros + contagem) */
} WrtcRtp;

/* Separacao RTP x RTCP na mesma porta (RFC 5761 4): segundo byte 192..223 e RTCP. */
int  wrtc_rtp_e_rtcp(const uint8_t* d, size_t n);
int  wrtc_rtp_looks_like(const uint8_t* d, size_t n);      /* versao 2, primeiro byte 128..191 */

int  wrtc_rtp_read(WrtcRtp* p, const uint8_t* d, size_t n);
int  wrtc_rtp_write(const WrtcRtp* p, uint8_t* buf, size_t cap);
/* Tamanho do cabecalho que a escrita produz (12 + CSRC + extensao), para quem monta pacotes. */
int  wrtc_rtp_header_size(const WrtcRtp* p);

const WrtcRtpExt* wrtc_rtp_ext(const WrtcRtp* p, uint8_t id);
/* Acrescenta uma extensao (aponta para 'dados'; nao copia). */
int  wrtc_rtp_put_ext(WrtcRtp* p, uint8_t id, const void* data, uint8_t n);
/* Valor big-endian de uma extensao de 1 a 4 bytes (transport-cc: 2, abs-send-time: 3). */
int  wrtc_rtp_ext_value(const WrtcRtp* p, uint8_t id, uint32_t* v);

#ifdef __cplusplus
}
#endif

#endif
