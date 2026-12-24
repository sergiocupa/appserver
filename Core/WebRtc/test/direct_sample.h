//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Amostras marcadas da sessao direta (etapa 6.7): o que a ferramenta direct_server manda e a
//  direct_client confere (testes de campo), e o caso Direct.SampleTools usa no processo.
//
//  Linha do tempo: o quadro de video n e capturado em t0 + n * 33 333 us (30 por segundo); o
//  quadro de audio k em t0 + k * 20 000 us. O bipe do segundo s e o video 30 * s sao do mesmo
//  instante.
//    - Video: quadros H.264 de um arquivo Annex-B (um por AUD), cada um com uma NAL SEI (user data
//      unregistered, UUID proprio) com o numero n e o CRC32 das outras NALs, e uma NAL de
//      preenchimento (tipo 12) ate o tamanho pedido (a taxa que o servidor quer). Nada disso tem
//      byte zero: sem emulation prevention. O decodificador ignora as duas.
//    - Audio: G.711 lei mu, 8 kHz, 20 ms (160 bytes); bipe de 1 kHz nos primeiros 100 ms de cada
//      segundo, silencio no resto.
//    - Objeto: JSON {"q":n} com o instante do quadro n (ts_ref = timestamp RTP desse quadro).
//    - Mensagem: "seg=K" a cada segundo.
//  A conferencia acha corrupcao (CRC ou SEI faltando), quadros perdidos e repetidos, objeto fora
//  do seu quadro, audio perdido, bipes e a defasagem bipe x video pelo instante de captura (SR).
//
//  Midia real (6.9, o servidor do appserver com um arquivo da biblioteca): o video vem sem o SEI;
//  o objeto de cada quadro traz o numero, o CRC32c das NALs e o PTS: {"q":n,"c":"XXXXXXXX","pts":us}.
//  A conferencia guarda o CRC de cada quadro pelo timestamp RTP e confere com o objeto do mesmo
//  instante (ts_ref): CRC diferente e quadro corrompido; os numeros dos objetos dao os perdidos.

#ifndef WRTC_TEST_DIRECT_SAMPLE_H
#define WRTC_TEST_DIRECT_SAMPLE_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DA_FPS            30
#define DA_FRAME_US      33333
#define DA_AUDIO_US       20000
#define DA_AUDIO_BYTES    160
#define DA_WINDOW         8192           /* numeros de quadro lembrados para casar objetos e bipes */

typedef struct DaVideo
{
    uint8_t* bruto;
    size_t   n;
    int      nq;
    size_t*  ini;                         /* nq + 1 posicoes */
    uint8_t* key;                       /* quadro com IDR */
} DaVideo;

/* Le o arquivo H.264 Annex-B (procura tambem em Core/WebRtc/test/data/media e test/data/media). */
DaVideo* da_video_read(const char* file);
void     da_video_free(DaVideo* v);
/* Quadro numero 'num' com o conteudo do quadro 'q' do arquivo, o SEI e preenchimento ate 'bytes'
 * (0 = sem). Devolve o tamanho ou erro. */
int      da_video_frame(const DaVideo* v, int q, uint32_t num, size_t bytes, uint8_t* output, size_t cap);
int      da_video_next_key(const DaVideo* v, int q);   /* indice do proximo quadro com IDR a partir de q */
void     da_audio_frame(uint32_t k, uint8_t output[DA_AUDIO_BYTES]);
int      da_object(uint32_t num, char* output, size_t cap);
int      da_message(uint32_t seg, char* output, size_t cap);

typedef struct DaCount
{
    long long video, video_bytes, corrompidos, repeated, outside_of_order, keys;
    long long audio, audio_lost, audio_larger_gap, bipes, pairs, objects, matched, object_wrong, without_frame, object_malformed;
    long long messages, message_outside;
    uint32_t  first, largest;            /* numeros de quadro */
    int       has_video;
    long long lost_count;                   /* quadros: so no fim (da_conf_fecha) */
    double    skew_max_us, skew_sum_us;
} DaCount;

typedef struct DaCheck
{
    DaCount c;
    /* quadros recebidos por numero (anel) */
    uint32_t   num[DA_WINDOW];
    uint32_t   ts[DA_WINDOW];
    int64_t    cap[DA_WINDOW];
    uint8_t    has[DA_WINDOW];
    /* objetos esperando o quadro */
    uint32_t   obj_num[DA_WINDOW];
    uint32_t   obj_ts[DA_WINDOW];
    uint8_t    obj_has[DA_WINDOW];
    /* bipes esperando o quadro (instante de captura) */
    uint32_t   beep_num[64];
    int64_t    beep_cap[64];
    int        n_bipes;
    /* audio */
    int        with_audio, last_beep;
    uint32_t   audio_ts;
    /* referencia para estimar o numero do quadro de um instante */
    uint32_t   ref_num;
    int64_t    ref_cap;
    int        has_ref;
    uint32_t   last_message;
    int        has_message;
    /* midia real: CRC de cada quadro pelo timestamp; objetos esperando o quadro */
    int        real;
    uint32_t   real_ts[DA_WINDOW], real_crc[DA_WINDOW];
    uint8_t    real_has[DA_WINDOW];
    uint32_t   pend_ts[DA_WINDOW], pend_crc[DA_WINDOW], pend_num[DA_WINDOW];
    uint8_t    pend_has[DA_WINDOW];
    uint32_t   obj_smaller, obj_larger;
    int        has_obj;
} DaCheck;

/* CRC32c das NALs de um quadro Annex-B (sem os codigos de inicio): o mesmo no servidor e no cliente. */
uint32_t da_crc_nals(const uint8_t* q, size_t n);
/* Objeto de midia real: {"q":n,"c":"XXXXXXXX","pts":us}. */
int  da_object_real(uint32_t num, uint32_t crc, int64_t pts_us, char* output, size_t cap);

void da_conf_init(DaCheck* c);
void da_conf_video(DaCheck* c, const uint8_t* q, size_t n, uint32_t ts, int64_t cap_ntp_us);
void da_conf_audio(DaCheck* c, const uint8_t* q, size_t n, uint32_t ts, int64_t cap_ntp_us);
void da_conf_object(DaCheck* c, uint8_t type, uint32_t ts_ref, const uint8_t* d, size_t n);
void da_conf_message(DaCheck* c, const uint8_t* d, size_t n);
/* Resolve o que ficou esperando e conta os quadros perdidos. */
void da_conf_close(DaCheck* c);
/* 1 se tudo confere: nenhum quadro corrompido, nenhum objeto fora do quadro, mensagens em ordem,
 * defasagem bipe x video <= 'defasagem_max_ms' (quando ha pares). Senao 0 com o motivo. */
int  da_conf_ok(const DaCheck* c, double skew_max_ms, char* reason, size_t cap);
/* Linha JSON com a contagem (para scripts). */
int  da_conf_json(const DaCheck* c, char* output, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
