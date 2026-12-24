//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Modulo AAC (audio): decoder e encoder via fdk-aac 2.0.3 (Core/codecs/fdk-aac). Ative com
//  -DHAVE_FDK_AAC.
//
//  E um codec como os outros: vive no proprio modulo (codec_aac_plugin.dll /
//  libcodec_aac.so), e carregado sob demanda e so e alcancado pelo registro
//  (media_decoder_open / media_encoder_open com MEDIA_CODEC_AAC). Ninguem de fora chama funcao
//  daqui pelo nome, e so este modulo inclui o fdk-aac (regra M9 do Arquitetura.CamadasDeMidia).
//
//  LICENCA: o fdk-aac NAO tem a licenca do resto do repositorio. O texto (Core/codecs/fdk-aac/NOTICE)
//  vai junto do binario deste modulo, em licencas/fdk-aac-NOTICE.txt (o build copia), e o
//  THIRD-PARTY-NOTICES.md da raiz diz o que a licenca pede a quem distribui.
//
//  DECODER. O AAC em MP4 vem "cru", sem cabecalho por quadro; quem diz perfil, taxa e canais e
//  o AudioSpecificConfig da faixa, que fica fora do fluxo. Aqui ele entra como o PRIMEIRO pacote
//  enviado ao decoder (SendPacket), antes de qualquer quadro -- o mesmo arranjo do "csd-0" do
//  MediaCodec. Os pacotes seguintes sao quadros AAC, um por chamada. Saida: MediaFrame de audio,
//  PCM S16 intercalado, no maximo estereo (fonte 5.1 sai misturada em dois canais pelo proprio
//  fdk-aac: quem recodifica aqui e a escada do HLS/DASH, em estereo). O buffer pertence ao
//  decoder e vale ate o proximo SendPacket.
//
//  ENCODER. PCM S16 intercalado na entrada (qualquer quantidade de amostras por SendFrame);
//  quadros AAC crus na saida (para MP4/fMP4), um por ReceivePacket. AudioProfile 2 = AAC-LC
//  (1024 amostras por quadro), 5 = HE-AAC (AAC-LC a meia taxa + SBR, 2048 amostras por quadro na
//  taxa de entrada). O HE-AAC sai com sinalizacao explicita (o AudioSpecificConfig diz SBR, tipo
//  5), que e o que o "mp4a.40.5" do manifesto anuncia. Taxa constante.
//  Tempo dos pacotes (MediaPacket.Pts/Dts): em AMOSTRAS por canal, na taxa de entrada, com o
//  atraso do encoder ja descontado -- os primeiros pacotes saem com tempo negativo (sao o
//  pre-rolo do encoder) e quem grava os descarta ou corta. MediaEncoder.Extra traz o
//  AudioSpecificConfig; FrameSamples e DelaySamples, o tamanho do quadro e o atraso.

#include "media_codec.h"
#include "memory_pool.h"   // memop_* (evita declaracao implicita -> ponteiro truncado em x64)
#include <string.h>

#ifdef HAVE_FDK_AAC
#include "aacdecoder_lib.h"
#include "aacenc_lib.h"

// ============================================================================
//  Decoder
// ============================================================================

typedef struct
{
    HANDLE_AACDECODER dec;
    int      configured;        // o primeiro pacote (AudioSpecificConfig) ja chegou
    int16_t* pcm; int pcm_cap;   // em amostras (todos os canais)
    int      has_frame;                // ha um quadro decodificado esperando o ReceiveFrame
    int      n_samples, sample_rate, n_channels;
    int64_t  pts;
}
AacDec;

static int aac_send(MediaDecoder* d, const MediaPacket* pkt)
{
    AacDec* c = (AacDec*)d->Ctx;
    if (!pkt) return 0;   // flush: o decoder nao segura quadros
    if (!pkt->Data || pkt->Size <= 0) return -1;

    if (!c->configured)
    {
        UCHAR* a = (UCHAR*)pkt->Data; UINT al = (UINT)pkt->Size;
        if (aacDecoder_ConfigRaw(c->dec, &a, &al) != AAC_DEC_OK) return -1;
        c->configured = 1;
        return 0;
    }

    c->has_frame = 0;
    UCHAR* in = (UCHAR*)pkt->Data; UINT insz = (UINT)pkt->Size, valid = (UINT)pkt->Size;
    if (aacDecoder_Fill(c->dec, &in, &insz, &valid) != AAC_DEC_OK) return -1;
    AAC_DECODER_ERROR e = aacDecoder_DecodeFrame(c->dec, c->pcm, c->pcm_cap, 0);
    if (e == AAC_DEC_NOT_ENOUGH_BITS) return 0;   // precisa de mais dados: nada a entregar ainda
    if (e != AAC_DEC_OK) return -1;

    CStreamInfo* si = aacDecoder_GetStreamInfo(c->dec);
    c->n_samples = si ? si->frameSize   : 1024;
    c->sample_rate     = si ? si->sampleRate  : 0;
    c->n_channels   = si ? si->numChannels : 0;
    c->pts      = pkt->Pts;
    c->has_frame      = 1;
    return 0;
}

static int aac_recv(MediaDecoder* d, MediaFrame* out)
{
    AacDec* c = (AacDec*)d->Ctx;
    if (!c->has_frame || !out) return 0;
    memset(out, 0, sizeof(*out));
    out->Kind = MEDIA_KIND_AUDIO;
    out->SampleRate = c->sample_rate; out->Channels = c->n_channels;
    out->Pcm = c->pcm; out->PcmSamples = c->n_samples;
    out->Pts = c->pts;
    c->has_frame = 0;
    return 1;
}

static void aac_close_(MediaDecoder* d)
{
    if (!d) return;
    AacDec* c = (AacDec*)d->Ctx;
    if (c) { if (c->dec) aacDecoder_Close(c->dec); memop_free_raw(c->pcm); memop_free_raw(c); }
    memop_free_raw(d);
}

MediaDecoder* aac_decoder_open(void)
{
    AacDec* c = (AacDec*)memop_calloc_raw(1, sizeof(AacDec));
    if (!c) return 0;
    c->dec = aacDecoder_Open(TT_MP4_RAW, 1);
    // A saida tem de sair NO TEMPO do pacote: quem decodifica aqui recodifica junto com o video.
    // O padrao do fdk-aac atrasa a saida duas vezes (medido no Aac.IdaEVoltaLc, 48 kHz): o
    // limitador de pico, 720 amostras (15 ms), e a ocultacao de erro por interpolacao de energia,
    // um quadro inteiro (1024 amostras). Com os dois, o audio da escada saia 36 ms atrasado em
    // relacao ao video. Sem limitador (a entrada ja e AAC dentro da faixa) e com a ocultacao por
    // substituicao de ruido, que nao atrasa, o atraso de ponta a ponta e so o do encoder.
    if (c->dec) aacDecoder_SetParam(c->dec, AAC_PCM_MAX_OUTPUT_CHANNELS, 2);   // no maximo estereo (ver o cabecalho)
    if (c->dec) aacDecoder_SetParam(c->dec, AAC_PCM_LIMITER_ENABLE, 0);
    if (c->dec) aacDecoder_SetParam(c->dec, AAC_CONCEAL_METHOD, 1);
    c->pcm_cap = 8 * 2048;
    c->pcm = (int16_t*)memop_alloc_raw(sizeof(int16_t) * (size_t)c->pcm_cap);
    MediaDecoder* d = (MediaDecoder*)memop_calloc_raw(1, sizeof(MediaDecoder));
    if (!c->dec || !c->pcm || !d)
    {
        if (c->dec) aacDecoder_Close(c->dec);
        memop_free_raw(c->pcm); memop_free_raw(c); memop_free_raw(d);
        return 0;
    }
    d->Codec = MEDIA_CODEC_AAC; d->Ctx = c;
    d->SendPacket = aac_send; d->ReceiveFrame = aac_recv; d->Close = aac_close_;
    return d;
}

// ============================================================================
//  Encoder
// ============================================================================

typedef struct
{
    HANDLE_AACENCODER enc;
    int      ch, frame_samples, delay_samples;      // canais, amostras por canal de um quadro, atraso
    int16_t* acc; int fill, cap;      // PCM a codificar (intercalado), em amostras de todos os canais
    uint8_t* out; int out_cap;
    uint8_t  asc[64]; int asc_len;
    int64_t  n_out;                  // quadros ja entregues (o tempo sai daqui)
    int      draining;                     // SendFrame(NULL): esvaziando o encoder
}
AacEnc;

static int aacenc_send(MediaEncoder* e, const MediaFrame* f)
{
    AacEnc* c = (AacEnc*)e->Ctx;
    if (!f) { c->draining = 1; return 0; }
    if (!f->Pcm || f->PcmSamples <= 0) return 0;
    if (f->Channels > 0 && f->Channels != c->ch) return -1;   // o encoder foi aberto com outro numero de canais
    int n = f->PcmSamples * c->ch;
    if (c->fill + n > c->cap)
    {
        int cap = (c->fill + n) * 2;
        int16_t* p = (int16_t*)memop_alloc_raw(sizeof(int16_t) * (size_t)cap);
        if (!p) return -1;
        if (c->fill) memcpy(p, c->acc, sizeof(int16_t) * (size_t)c->fill);
        memop_free_raw(c->acc); c->acc = p; c->cap = cap;
    }
    memcpy(c->acc + c->fill, f->Pcm, sizeof(int16_t) * (size_t)n);
    c->fill += n;
    return 0;
}

static int aacenc_recv(MediaEncoder* e, MediaPacket* pkt)
{
    AacEnc* c = (AacEnc*)e->Ctx;
    // O fdk-aac consome a entrada aos pedacos e so entrega um quadro quando juntou o bastante
    // (os primeiros quadros saem depois do atraso): chama ate sair um, ou acabar a entrada.
    for (int rounds = 0; rounds < 64; rounds++)
    {
        if (!c->draining && c->fill < c->frame_samples * c->ch) return 0;   // falta entrada para um quadro
        AACENC_BufDesc ib, ob; AACENC_InArgs ia; AACENC_OutArgs oa;
        void* ip = c->acc; INT iid = IN_AUDIO_DATA, isz = c->fill * (INT)sizeof(int16_t), iel = (INT)sizeof(int16_t);
        void* op = c->out; INT oid = OUT_BITSTREAM_DATA, osz = c->out_cap, oel = 1;
        memset(&ib, 0, sizeof(ib)); memset(&ob, 0, sizeof(ob)); memset(&ia, 0, sizeof(ia)); memset(&oa, 0, sizeof(oa));
        ib.numBufs = 1; ib.bufs = &ip; ib.bufferIdentifiers = &iid; ib.bufSizes = &isz; ib.bufElSizes = &iel;
        ob.numBufs = 1; ob.bufs = &op; ob.bufferIdentifiers = &oid; ob.bufSizes = &osz; ob.bufElSizes = &oel;
        ia.numInSamples = (c->draining && c->fill == 0) ? -1 : c->fill;   // -1: fim da entrada, esvazia
        AACENC_ERROR r = aacEncEncode(c->enc, &ib, &ob, &ia, &oa);
        if (r == AACENC_ENCODE_EOF) return 0;
        if (r != AACENC_OK) return -1;
        if (oa.numInSamples > 0)
        {
            int remainder = c->fill - oa.numInSamples; if (remainder < 0) remainder = 0;
            if (remainder) memmove(c->acc, c->acc + oa.numInSamples, sizeof(int16_t) * (size_t)remainder);
            c->fill = remainder;
        }
        if (oa.numOutBytes > 0)
        {
            pkt->Data = c->out; pkt->Size = oa.numOutBytes;
            pkt->Pts = pkt->Dts = c->n_out * c->frame_samples - c->delay_samples;   // em amostras (ver o cabecalho)
            pkt->KeyFrame = 1;
            c->n_out++;
            return 1;
        }
        if (!c->draining && oa.numInSamples <= 0) return 0;   // nao consumiu nem produziu: espera mais entrada
    }
    return 0;
}

static void aacenc_close(MediaEncoder* e)
{
    if (!e) return;
    AacEnc* c = (AacEnc*)e->Ctx;
    if (c) { if (c->enc) aacEncClose(&c->enc); memop_free_raw(c->acc); memop_free_raw(c->out); memop_free_raw(c); }
    memop_free_raw(e);
}

MediaEncoder* aac_encoder_open(const MediaEncoderParams* p)
{
    if (!p || p->SampleRate <= 0 || p->Channels < 1 || p->Channels > 2) return 0;   // a escada sai em mono ou estereo
    int aot = p->AudioProfile == 5 ? AOT_SBR : AOT_AAC_LC;
    AacEnc* c = (AacEnc*)memop_calloc_raw(1, sizeof(AacEnc));
    if (!c) return 0;
    c->ch = p->Channels;
    if (aacEncOpen(&c->enc, 0, (UINT)c->ch) != AACENC_OK) { memop_free_raw(c); return 0; }

    int ok = aacEncoder_SetParam(c->enc, AACENC_AOT, (UINT)aot) == AACENC_OK
          && aacEncoder_SetParam(c->enc, AACENC_SAMPLERATE, (UINT)p->SampleRate) == AACENC_OK
          && aacEncoder_SetParam(c->enc, AACENC_CHANNELMODE, c->ch == 1 ? MODE_1 : MODE_2) == AACENC_OK
          && aacEncoder_SetParam(c->enc, AACENC_CHANNELORDER, 1) == AACENC_OK                    // ordem do WAV (L, R)
          && aacEncoder_SetParam(c->enc, AACENC_BITRATEMODE, 0) == AACENC_OK                     // taxa constante
          && aacEncoder_SetParam(c->enc, AACENC_BITRATE, (UINT)(p->BitrateBps > 0 ? p->BitrateBps : 128000)) == AACENC_OK
          && aacEncoder_SetParam(c->enc, AACENC_TRANSMUX, TT_MP4_RAW) == AACENC_OK                // quadro cru, para MP4
          && aacEncoder_SetParam(c->enc, AACENC_AFTERBURNER, 1) == AACENC_OK;                    // melhor qualidade, mais CPU
    if (ok && aot == AOT_SBR) ok = aacEncoder_SetParam(c->enc, AACENC_SIGNALING_MODE, 2) == AACENC_OK;   // SBR explicito (tipo 5)
    if (ok) ok = aacEncEncode(c->enc, 0, 0, 0, 0) == AACENC_OK;   // aplica os parametros

    AACENC_InfoStruct info; memset(&info, 0, sizeof(info));
    if (ok) ok = aacEncInfo(c->enc, &info) == AACENC_OK && info.frameLength > 0 && info.confSize > 0 && info.confSize <= sizeof(c->asc);
    if (ok)
    {
        c->frame_samples = (int)info.frameLength; c->delay_samples = (int)info.nDelay;
        memcpy(c->asc, info.confBuf, info.confSize); c->asc_len = (int)info.confSize;
        c->out_cap = info.maxOutBufBytes > 0 ? (int)info.maxOutBufBytes : 6144 * c->ch;
        c->out = (uint8_t*)memop_alloc_raw((size_t)c->out_cap);
        c->cap = c->frame_samples * c->ch * 4;
        c->acc = (int16_t*)memop_alloc_raw(sizeof(int16_t) * (size_t)c->cap);
        ok = c->out && c->acc;
    }
    MediaEncoder* e = ok ? (MediaEncoder*)memop_calloc_raw(1, sizeof(MediaEncoder)) : 0;
    if (!e)
    {
        aacEncClose(&c->enc); memop_free_raw(c->out); memop_free_raw(c->acc); memop_free_raw(c);
        return 0;
    }
    e->Codec = MEDIA_CODEC_AAC; e->Ctx = c;
    e->SendFrame = aacenc_send; e->ReceivePacket = aacenc_recv; e->Close = aacenc_close;
    e->Extra = c->asc; e->ExtraLen = c->asc_len;
    e->FrameSamples = c->frame_samples; e->DelaySamples = c->delay_samples;
    return e;
}

#else   // fdk-aac nao compilada

MediaDecoder* aac_decoder_open(void) { return 0; }
MediaEncoder* aac_encoder_open(const MediaEncoderParams* p) { (void)p; return 0; }

#endif


// ============================================================================
//  O descritor deste projeto -- o UNICO simbolo que o nucleo enxerga daqui.
//  Ver codec_plugin.h.
// ============================================================================
#include "codec_plugin.h"

#ifdef HAVE_FDK_AAC
  #define AAC_COMPILED 1
#else
  #define AAC_COMPILED 0
#endif

static MediaEncoder* aac_plugin_enc(const MediaEncoderParams* p, char* detail, int size)
{
    (void)detail; (void)size;
    return aac_encoder_open(p);
}

// Sem degrau de hardware.
static const CodecPlugin AAC[] =
{
    {
        CODEC_PLUGIN_ABI, MEDIA_CODEC_AAC, CODEC_ROLE_DECODE,
        "fdk-aac", "fdk-aac (AudioSpecificConfig as the first packet)",
        CODEC_OS_ALL, CODEC_ARCH_ALL, AAC_COMPILED, 0,
        ISA_NONE, ISA_NONE, 0,
        0,
        aac_decoder_open, 0, "fdk-aac",
        0
    },
    {
        CODEC_PLUGIN_ABI, MEDIA_CODEC_AAC, CODEC_ROLE_ENCODE,
        "fdk-aac", "fdk-aac (AAC-LC and HE-AAC, raw frames for MP4)",
        CODEC_OS_ALL, CODEC_ARCH_ALL, AAC_COMPILED, 0,
        ISA_NONE, ISA_NONE, 0,
        aac_plugin_enc,
        0, 0, 0,
        0
    },
};

const CodecPluginSet codec_set_aac =
{ CODEC_PLUGIN_ABI, "codec_aac", (int)(sizeof(AAC) / sizeof(AAC[0])), AAC };

// Compilado como plugin: o conjunto vira o export do modulo. Compilado estatico, esta
// linha some e o nucleo pega o conjunto pelo extern de sempre.
#ifdef CODEC_PLUGIN_BUILD
CODEC_PLUGIN_DECLARE(codec_set_aac)
#endif
