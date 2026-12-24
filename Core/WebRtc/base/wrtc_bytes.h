//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): leitura e escrita de bytes em ordem de rede (big-endian),
//  sempre com verificacao de limite.
//
//  O erro e "grudento": a primeira leitura (ou escrita) que passaria do fim marca erro, e
//  dali em diante tudo devolve 0 sem tocar memoria. O parser le os campos em sequencia e
//  confere o erro uma vez no fim -- nunca le nem escreve fora do buffer, mesmo com pacote
//  truncado ou forjado.

#ifndef WRTC_BYTES_H
#define WRTC_BYTES_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcReader
{
    const uint8_t* p;
    size_t         n;      /* tamanho total */
    size_t         pos;    /* proximo byte */
    int            error;   /* WRTC_OK ou WRTC_ERROR_SHORT */
} WrtcReader;

void        wrtc_reader_init(WrtcReader* l, const void* data, size_t n);
size_t      wrtc_reader_remaining(const WrtcReader* l);           /* 0 se em erro */
uint8_t     wrtc_read_u8(WrtcReader* l);
uint16_t    wrtc_read_u16(WrtcReader* l);
uint32_t    wrtc_read_u24(WrtcReader* l);
uint32_t    wrtc_read_u32(WrtcReader* l);
uint64_t    wrtc_read_u48(WrtcReader* l);
uint64_t    wrtc_read_u64(WrtcReader* l);
int         wrtc_read_bytes(WrtcReader* l, void* destination, size_t n);   /* WRTC_OK ou erro */
const uint8_t* wrtc_read_ref(WrtcReader* l, size_t n);              /* ponteiro para dentro; NULL se curto */
int         wrtc_reader_skip(WrtcReader* l, size_t n);

typedef struct WrtcWriter
{
    uint8_t* p;
    size_t   cap;
    size_t   pos;    /* bytes escritos */
    int      error;   /* WRTC_OK ou WRTC_ERROR_SHORT */
} WrtcWriter;

void wrtc_writer_init(WrtcWriter* e, void* buffer, size_t cap);
void wrtc_write_u8(WrtcWriter* e, uint8_t v);
void wrtc_write_u16(WrtcWriter* e, uint16_t v);
void wrtc_write_u24(WrtcWriter* e, uint32_t v);
void wrtc_write_u32(WrtcWriter* e, uint32_t v);
void wrtc_write_u48(WrtcWriter* e, uint64_t v);
void wrtc_write_u64(WrtcWriter* e, uint64_t v);
void wrtc_write_bytes(WrtcWriter* e, const void* data, size_t n);
void wrtc_write_zeros(WrtcWriter* e, size_t n);
/* Reescreve um campo ja escrito (ex.: tamanho conhecido so no fim). Fora do escrito = erro. */
void wrtc_write_u16_at(WrtcWriter* e, size_t pos, uint16_t v);
void wrtc_write_u32_at(WrtcWriter* e, size_t pos, uint32_t v);

/* Acesso direto, para quem ja conferiu o tamanho. */
static inline uint16_t wrtc_be16(const uint8_t* p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static inline uint32_t wrtc_be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static inline void wrtc_put_be16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wrtc_put_be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

#ifdef __cplusplus
}
#endif

#endif
