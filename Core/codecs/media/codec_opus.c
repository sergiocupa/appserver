//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Modulo Opus (audio) embutido via libopus (BSD). Ative com -DHAVE_LIBOPUS.
//  Recebe MediaFrame com PCM S16 intercalado e produz pacotes Opus de 20 ms
//  (para o mux WebM junto do VP9/AV1). Executado pelos testes Codecs.EncodeOpus e Audio.* (DASH em
//  WebM com Opus). O decoder (mais abaixo) le o Opus de um WebM enviado: Audio.OpusIdaEVolta e
//  Audio.UploadWebmVp9OpusViraHls.

#include "media_codec.h"
#include "memory_pool.h"   // memop_* (evita declaracao implicita -> ponteiro truncado em x64)
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_LIBOPUS
#include <opus.h>

typedef struct
{
    OpusEncoder* enc;
    int      rate, ch;
    int      frame;       // amostras/canal por pacote (20 ms)
    int16_t* acc;         // acumulador intercalado (frame*ch)
    int      fill;        // amostras/canal ja acumuladas
    uint8_t  out[4000];   // 1 pacote Opus
    int64_t  samples_ts;  // total de amostras enviadas (p/ pts em ms)
} OpusEnc;

static int opus_send(MediaEncoder* e, const MediaFrame* f)
{
    OpusEnc* c = (OpusEnc*)e->Ctx;
    if (!f) return 0;  // flush: pacotes parciais sao descartados (simplificacao)

    int idx = 0;
    while (idx < f->PcmSamples)
    {
        int take = f->PcmSamples - idx;
        if (take > c->frame - c->fill) take = c->frame - c->fill;
        memcpy(c->acc + (size_t)c->fill * c->ch,
               f->Pcm + (size_t)idx * c->ch,
               (size_t)take * c->ch * sizeof(int16_t));
        c->fill += take;
        idx     += take;
        // (a codificacao de fato ocorre em ReceivePacket, quando ha 1 frame cheio)
        if (c->fill == c->frame) break;
    }
    return 0;
}

static int opus_recv(MediaEncoder* e, MediaPacket* out)
{
    OpusEnc* c = (OpusEnc*)e->Ctx;
    if (c->fill < c->frame) return 0;   // ainda nao fechou 20 ms

    int n = opus_encode(c->enc, c->acc, c->frame, c->out, sizeof(c->out));
    c->fill = 0;
    if (n < 0) return -1;

    out->Data     = c->out;
    out->Size     = n;
    out->Pts      = out->Dts = (c->samples_ts * 1000) / c->rate; // ms
    out->KeyFrame = 1; // audio: todo pacote e "key"
    c->samples_ts += c->frame;
    return 1;
}

static void opus_close_(MediaEncoder* e)
{
    if (!e) return;
    OpusEnc* c = (OpusEnc*)e->Ctx;
    if (c) { if (c->enc) opus_encoder_destroy(c->enc); memop_free_raw(c->acc); memop_free_raw(c); }
    memop_free_raw(e);
}

MediaEncoder* opus_encoder_open(const MediaEncoderParams* p)
{
    if (!p || p->SampleRate <= 0 || p->Channels <= 0) return 0;

    OpusEnc* c = (OpusEnc*)memop_calloc_raw(1, sizeof(OpusEnc));
    if (!c) return 0;
    c->rate  = p->SampleRate;
    c->ch    = p->Channels;
    c->frame = p->SampleRate / 50;               // 20 ms
    c->acc   = (int16_t*)memop_alloc_raw((size_t)c->frame * c->ch * sizeof(int16_t));
    if (!c->acc) { memop_free_raw(c); return 0; }

    int err = 0;
    c->enc = opus_encoder_create(p->SampleRate, p->Channels, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || !c->enc) { memop_free_raw(c->acc); memop_free_raw(c); return 0; }
    opus_encoder_ctl(c->enc, OPUS_SET_BITRATE(p->BitrateBps > 0 ? p->BitrateBps : 128000));

    MediaEncoder* e = (MediaEncoder*)memop_calloc_raw(1, sizeof(MediaEncoder));
    if (!e) { opus_encoder_destroy(c->enc); memop_free_raw(c->acc); memop_free_raw(c); return 0; }
    e->Codec = MEDIA_CODEC_OPUS; e->Ctx = c;
    e->SendFrame = opus_send; e->ReceivePacket = opus_recv; e->Close = opus_close_;
    return e;
}

// ============================================================================
//  Decoder (pendencia 3.3, 16/11): o audio de um WebM enviado pela pagina (MediaRecorder grava
//  VP8/VP9 + Opus) vira AAC na escada do HLS/DASH. O primeiro pacote PODE ser o OpusHead (o
//  CodecPrivate do WebM): dele saem os canais e o pre-skip. Sem ele, estereo e pre-skip 0.
//  Saida: PCM S16 intercalado a 48 kHz, mono ou estereo (fonte com mais canais: recusada -- o
//  decoder multistream nao entra aqui). As 'pre-skip' primeiras amostras sao descartadas, como
//  manda a RFC 7845: sao o atraso do encoder de quem gravou, e com elas o audio sairia atrasado.
//  O buffer pertence ao decoder e vale ate o proximo SendPacket.
// ============================================================================

#define OPUS_DEC_MAX 5760                 // 120 ms a 48 kHz: o maior pacote Opus

typedef struct
{
    OpusDecoder* dec;
    int      n_channels;
    int      to_skip;                        // amostras do pre-skip que ainda faltam descartar
    int      saw_packet;                  // ja chegou um pacote de audio (o OpusHead so vale antes)
    int16_t  pcm[OPUS_DEC_MAX * 2];
    int      n_samples;                    // por canal, prontas para o ReceiveFrame
    int      start_off;                         // onde comecam no pcm (depois do pre-skip)
    int      has_frame;
    int64_t  pts;
}
OpusDec;

static int opus_open(OpusDec* c, int n_channels)
{
    int err = 0;
    if (c->dec) { opus_decoder_destroy(c->dec); c->dec = 0; }
    c->dec = opus_decoder_create(48000, n_channels, &err);
    if (err != OPUS_OK || !c->dec) { c->dec = 0; return -1; }
    c->n_channels = n_channels;
    return 0;
}

static int opusd_send(MediaDecoder* d, const MediaPacket* pkt)
{
    OpusDec* c = (OpusDec*)d->Ctx;
    if (!pkt) return 0;   // flush: o decoder nao segura quadros
    if (!pkt->Data || pkt->Size <= 0) return -1;

    if (!c->saw_packet && pkt->Size >= 19 && memcmp(pkt->Data, "OpusHead", 8) == 0)
    {
        int ch = pkt->Data[9];
        if (ch < 1 || ch > 2) return -1;              // multicanal: fora deste decoder
        c->to_skip = pkt->Data[10] | (pkt->Data[11] << 8);
        return ch == c->n_channels ? 0 : opus_open(c, ch);
    }
    c->saw_packet = 1;
    c->has_frame = 0;
    int n = opus_decode(c->dec, pkt->Data, (opus_int32)pkt->Size, c->pcm, OPUS_DEC_MAX, 0);
    if (n < 0) return -1;
    c->start_off = 0;
    if (c->to_skip > 0) { int k = c->to_skip < n ? c->to_skip : n; c->to_skip -= k; c->start_off = k; n -= k; }
    c->n_samples = n;
    c->pts = pkt->Pts;
    c->has_frame = n > 0;
    return 0;
}

static int opusd_recv(MediaDecoder* d, MediaFrame* out)
{
    OpusDec* c = (OpusDec*)d->Ctx;
    if (!c->has_frame || !out) return 0;
    memset(out, 0, sizeof(*out));
    out->Kind = MEDIA_KIND_AUDIO;
    out->SampleRate = 48000; out->Channels = c->n_channels;
    out->Pcm = c->pcm + (size_t)c->start_off * c->n_channels; out->PcmSamples = c->n_samples;
    out->Pts = c->pts;
    c->has_frame = 0;
    return 1;
}

static void opusd_close_(MediaDecoder* d)
{
    if (!d) return;
    OpusDec* c = (OpusDec*)d->Ctx;
    if (c) { if (c->dec) opus_decoder_destroy(c->dec); memop_free_raw(c); }
    memop_free_raw(d);
}

MediaDecoder* opus_decoder_open(void)
{
    OpusDec* c = (OpusDec*)memop_calloc_raw(1, sizeof(OpusDec));
    if (!c) return 0;
    MediaDecoder* d = (MediaDecoder*)memop_calloc_raw(1, sizeof(MediaDecoder));
    if (!d || opus_open(c, 2) != 0)
    {
        if (c->dec) opus_decoder_destroy(c->dec);
        memop_free_raw(c); memop_free_raw(d);
        return 0;
    }
    d->Codec = MEDIA_CODEC_OPUS; d->Ctx = c;
    d->SendPacket = opusd_send; d->ReceiveFrame = opusd_recv; d->Close = opusd_close_;
    return d;
}

#else   // libopus nao compilada

MediaEncoder* opus_encoder_open(const MediaEncoderParams* p) { (void)p; return 0; }
MediaDecoder* opus_decoder_open(void) { return 0; }

#endif


// ============================================================================
//  O descritor deste projeto -- o UNICO simbolo que o nucleo enxerga daqui.
//  Ver codec_plugin.h.
// ============================================================================
#include "codec_plugin.h"

#ifdef HAVE_LIBOPUS
  #define OPUS_COMPILED 1
#else
  #define OPUS_COMPILED 0
#endif

static MediaEncoder* opus_plugin_enc(const MediaEncoderParams* p, char* detail, int size)
{
    (void)detail; (void)size;
    return opus_encoder_open(p);
}

// Audio: nao ha degrau de hardware nesta camada. O decoder entrou com a pendencia 3.3.
static const CodecPlugin OPUS[] =
{
    {
        CODEC_PLUGIN_ABI, MEDIA_CODEC_OPUS, CODEC_ROLE_ENCODE,
        "libopus", "libopus",
        CODEC_OS_ALL, CODEC_ARCH_ALL, OPUS_COMPILED, 0,
        ISA_NONE, ISA_NONE, 0,
        opus_plugin_enc,
        0, 0, 0,
        0
    },
    {
        CODEC_PLUGIN_ABI, MEDIA_CODEC_OPUS, CODEC_ROLE_DECODE,
        "libopus", "libopus",
        CODEC_OS_ALL, CODEC_ARCH_ALL, OPUS_COMPILED, 0,
        ISA_NONE, ISA_NONE, 0,
        0,
        opus_decoder_open, 0, 0,
        0
    },
};

const CodecPluginSet codec_set_opus =
{ CODEC_PLUGIN_ABI, "codec_opus", (int)(sizeof(OPUS) / sizeof(OPUS[0])), OPUS };

// Compilado como plugin: o conjunto vira o export do modulo. Compilado estatico, esta
// linha some e o nucleo pega o conjunto pelo extern de sempre.
#ifdef CODEC_PLUGIN_BUILD
CODEC_PLUGIN_DECLARE(codec_set_opus)
#endif
