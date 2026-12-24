//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Amostras dos testes: video (test/data/media/, generate_samples.py) e comparacao de quadros,
//  capturas do Chrome (test/data/rtp/) e o Opus real tirado delas. Usadas pelos grupos Midia
//  (2.8), Fluxo (2.9) e Integracao (3.2).

#ifndef WRTC_TEST_SAMPLES_H
#define WRTC_TEST_SAMPLES_H

#include "media/wrtc_format.h"
#include "rtp/wrtc_rtp.h"
#include "sdp/wrtc_sdp.h"

#define SAMPLE_MAX_FRAMES 64
#define SAMPLE_MAX_OPUS    1024

/* Uma amostra: os quadros do arquivo (H.26x: Annex-B, um quadro por AUD; VP8/VP9/AV1: IVF). */
typedef struct Sample
{
    char*          bruto;
    size_t         n;
    int            nq;
    const uint8_t* q[SAMPLE_MAX_FRAMES];
    size_t         tq[SAMPLE_MAX_FRAMES];
} Sample;

const char* file_sample(WrtcFormat f);
Sample*    sample_read(WrtcFormat f);
void        sample_free(Sample* a);
/* Mesmo conteudo: H.26x as mesmas NALs (a saida com codigo de 4 bytes); AV1 os mesmos OBUs (a
 * saida com delimitador e obu_size); o resto byte a byte. 0 com o motivo se difere. */
int         same_frame(WrtcFormat f, const uint8_t* a, size_t na, const uint8_t* b, size_t nb, char* reason, size_t cap);

/* Captura do Chrome 155 (capture_rtp.py --codec): rtp/chrome155_<codec>_capture.bin (registros
 * 'R' = RTP) e a resposta SDP, que da os tipos de carga. codec: "vp8", "vp9", "h264", "av1". */
typedef struct Capture
{
    char*       bruto;
    size_t      n;
    WrtcSdp*    response;
    int         pt_video, pt_audio;
    WrtcFormat f;
} Capture;

Capture* capture_read(const char* codec);
void     capture_free(Capture* c);
/* Proximo RTP da captura a partir de *i (p aponta para dentro de c->bruto). */
int      capture_next(const Capture* c, size_t* i, WrtcRtp* p);

/* Pacotes Opus reais: o audio que o Chrome 155 mandou na captura rtp/chrome155_vp8_* (20 ms por
 * pacote; o codificador troca de modo SILK/hibrido/CELT sozinho), na ordem do seq, sem repetidos. */
typedef struct SampleOpus
{
    Capture*       cap;
    int            np;
    const uint8_t* p[SAMPLE_MAX_OPUS];
    size_t         tp[SAMPLE_MAX_OPUS];
} SampleOpus;

SampleOpus* sample_opus_read(void);
void         sample_opus_free(SampleOpus* a);

#endif
