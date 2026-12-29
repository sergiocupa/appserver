//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Modulo H.264 via OpenH264 (BSD, Cisco). Encoder + Decoder. Ative com -DHAVE_OPENH264
//  (vcpkg install openh264). Binding C do OpenH264: metodos chamados como
//  (*handle)->Metodo(handle, ...). Saida do encoder e Annex-B (start codes 00 00 00 01).
//  Executado pelos testes Codecs.* (TrocaDeTaxaH264, QuadroChavePedidoH264), Gravacao.QuadrosRecebidos*
//  e pelo ao vivo com o Chrome (Interop.RealtimeEncoded84). Conferir nomes/enums ao trocar de versao.

#include "media_codec.h"
#include "memory_pool.h"   // memop_* (evita declaracao implicita -> ponteiro truncado em x64)
#include "codec_parallel.h" // quantas threads dar quando o chamador nao pede
#include <stdio.h>
#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <string.h>

#ifdef HAVE_OPENH264
#include "wels/codec_api.h"
#include "wels/codec_app_def.h"

// ---------------- Encoder ----------------
typedef struct
{
    ISVCEncoder* enc;
    int      width, height, fps;
    uint8_t* out; int out_cap;
    int64_t  pts;
    int      have;          // ha um frame codificado aguardando ReceivePacket
    int      key;
    SFrameBSInfo info;
} H264Enc;

// Bitrate em execucao. O teto (MAX_BITRATE) vai junto: se ficasse no valor antigo e o alvo
// subisse acima dele, o OpenH264 recusaria; e o RC usa o teto para limitar picos.
static int h264_set_bitrate(MediaEncoder* e, int bps)
{
    H264Enc* c = (H264Enc*)e->Ctx;
    SBitrateInfo b; memset(&b, 0, sizeof(b));
    b.iLayer = SPATIAL_LAYER_ALL; b.iBitrate = bps;
    SBitrateInfo m = b;
    (*c->enc)->SetOption(c->enc, ENCODER_OPTION_MAX_BITRATE, &m);
    return (*c->enc)->SetOption(c->enc, ENCODER_OPTION_BITRATE, &b) == 0 ? 0 : -1;
}

static int h264_send(MediaEncoder* e, const MediaFrame* f)
{
    H264Enc* c = (H264Enc*)e->Ctx;
    if (!f) { c->have = 0; return 0; }   // OpenH264 nao tem lookahead: nada a drenar

    SSourcePicture pic; memset(&pic, 0, sizeof(pic));
    pic.iPicWidth    = c->width;
    pic.iPicHeight   = c->height;
    pic.iColorFormat = videoFormatI420;
    pic.iStride[0] = f->StrideY; pic.iStride[1] = f->StrideU; pic.iStride[2] = f->StrideV;
    pic.pData[0]   = f->Y;       pic.pData[1]   = f->U;       pic.pData[2]   = f->V;
    pic.uiTimeStamp = (long long)(c->pts * 1000 / (c->fps > 0 ? c->fps : 30));

    // Quadro-chave pedido (ex.: PLI/FIR do WebRTC): IDR neste quadro, com SPS/PPS.
    // O binding C declara ForceIntraFrame(ISVCEncoder*, bool), mas o metodo da DLL e
    // ForceIntraFrame(bool bIDR, int iLayerId): chamado com 2 argumentos, o iLayerId iria com
    // lixo do registrador. Chama pela assinatura real, com -1 (todas as camadas).
    if (f->KeyFrame)
    {
        typedef int (*ForceIntra)(ISVCEncoder*, bool, int);
        ((ForceIntra)(*c->enc)->ForceIntraFrame)(c->enc, true, -1);
    }

    memset(&c->info, 0, sizeof(c->info));
    int rv = (*c->enc)->EncodeFrame(c->enc, &pic, &c->info);
    if (rv != 0) return -1;              // recusado: nao conta (o Pts dos pacotes e o numero de quadros aceitos)
    c->pts++;
    if (c->info.eFrameType == videoFrameTypeSkip) { c->have = 0; return 0; }

    c->have = 1;
    c->key  = (c->info.eFrameType == videoFrameTypeIDR || c->info.eFrameType == videoFrameTypeI);
    return 0;
}

static int h264_recv(MediaEncoder* e, MediaPacket* out)
{
    H264Enc* c = (H264Enc*)e->Ctx;
    if (!c->have) return 0;
    c->have = 0;

    // Concatena todos os NALs de todas as camadas (Annex-B contiguo em pBsBuf).
    int total = 0;
    for (int l = 0; l < c->info.iLayerNum; l++)
    {
        SLayerBSInfo* li = &c->info.sLayerInfo[l];
        for (int n = 0; n < li->iNalCount; n++) total += li->pNalLengthInByte[n];
    }
    if (total <= 0) return 0;
    if (total > c->out_cap) { c->out = (uint8_t*)memop_realloc_raw(c->out, total); c->out_cap = total; }

    int off = 0;
    for (int l = 0; l < c->info.iLayerNum; l++)
    {
        SLayerBSInfo* li = &c->info.sLayerInfo[l];
        int ls = 0; for (int n = 0; n < li->iNalCount; n++) ls += li->pNalLengthInByte[n];
        memcpy(c->out + off, li->pBsBuf, ls);
        off += ls;
    }

    out->Data = c->out; out->Size = total;
    out->Pts = out->Dts = c->pts - 1;
    out->KeyFrame = c->key;
    return 1;
}

static void h264_enc_close(MediaEncoder* e)
{
    if (!e) return;
    H264Enc* c = (H264Enc*)e->Ctx;
    if (c) { if (c->enc) { (*c->enc)->Uninitialize(c->enc); WelsDestroySVCEncoder(c->enc); } memop_free_raw(c->out); memop_free_raw(c); }
    memop_free_raw(e);
}

MediaEncoder* h264_encoder_open(const MediaEncoderParams* p)
{
    if (!p || p->Width <= 0 || p->Height <= 0) return 0;

    ISVCEncoder* enc = 0;
    if (WelsCreateSVCEncoder(&enc) != 0 || !enc) return 0;

    SEncParamExt param; memset(&param, 0, sizeof(param));
    (*enc)->GetDefaultParams(enc, &param);
    param.iUsageType     = CAMERA_VIDEO_REAL_TIME;
    param.iPicWidth      = p->Width;
    param.iPicHeight     = p->Height;
    param.iTargetBitrate = p->BitrateBps > 0 ? p->BitrateBps : 2000000;
    param.iRCMode        = RC_BITRATE_MODE;
    // O default do OpenH264 para CAMERA_VIDEO_REAL_TIME + RC_BITRATE_MODE e DESCARTAR
    // frames para segurar o bitrate. Isso faz sentido em transmissao ao vivo por link
    // limitado, nao ao preparar arquivo: media aponta ~8% dos frames sumindo em toda
    // conversao (25 fps de entrada saiam como 22,9). Aqui o conteudo tem que sair
    // inteiro -- o bitrate que ceda.
    param.bEnableFrameSkip = false;
    // Without explicit limits OpenH264 stops at QP 42, and a detailed 1080p image then comes out at
    // twice the target. Live, the connection drops what does not fit and the picture freezes: let
    // the quality go down instead. Files keep the limit (the bitrate gives way, as above).
    if (p->Live) { param.iMinQp = 12; param.iMaxQp = 51; }
    param.fMaxFrameRate  = (float)(p->Fps > 0 ? p->Fps : 30);
    // IDR periodico (GOP ~2s): sem isso o OpenH264 emite so 1 IDR no inicio -> o corte de
    // segmento HLS/DASH (que so corta em keyframe apos seg_ms) nunca dispara -> 1 segmento
    // gigante com o video inteiro (player nao inicia). ~2s casa bem com segmentos de 2-6s.
    param.uiIntraPeriod  = (unsigned int)(p->GopFrames > 0 ? p->GopFrames : (p->Fps > 0 ? p->Fps : 30) * 2);
    // GOP pedido (o gateway alinha o GOP ao segmento, pendencia 3.4): sem IDR extra por troca de
    // cena -- medido no Linux, um IDR a mais depois de 3 s cortava o segmento de 4 s em 3,54 s.
    if (p->GopFrames > 0) param.bEnableSceneChangeDetect = false;
    // SPS/PPS com id CONSTANTE (0) em todo IDR. O default do OpenH264 incrementa o id a cada
    // IDR (INCREASING_ID); como o muxer poe SPS/PPS so no avcC (id 0) e o h26x_tl remove os
    // SPS/PPS in-band das amostras, os IDRs 2+ (id 1,2,...) ficariam sem SPS -> PIPELINE_ERROR_DECODE
    // no 2o keyframe (~2s). CONSTANT_ID faz todos referenciarem o SPS/PPS do avcC.
    param.eSpsPpsIdStrategy = CONSTANT_ID;
    param.iSpatialLayerNum = 1;
    param.sSpatialLayers[0].iVideoWidth   = p->Width;
    param.sSpatialLayers[0].iVideoHeight  = p->Height;
    param.sSpatialLayers[0].fFrameRate    = param.fMaxFrameRate;
    param.sSpatialLayers[0].iSpatialBitrate = param.iTargetBitrate;

    // Threading por SLICES. Ficou desligado por muito tempo porque forcar
    // iMultipleThreadIdc + SM_FIXEDSLCNUM_SLICE terminava em crash no h264_recv, com
    // sLayerInfo/pNalLengthInByte inconsistentes. A causa nao era o threading: era a ABI
    // do openh264 -- o campo rPsnr, que a 2.6.0 acrescentou ao fim de SLayerBSInfo,
    // mudava o passo entre camadas contra a DLL 2.5.1 usada aqui. Com varias slices ha
    // mais NALs por camada, e por isso o erro aparecia justamente neste caminho.
    // O header ja foi acertado; o threading volta com o numero de threads que o chamador
    // pedir. Threads <= 1 mantem o single-slice de sempre.
    // Threads <= 0 significa "decida por mim": entra o padrao medido (metade dos
    // nucleos fisicos). Threads == 1 e um PEDIDO explicito de uma thread -- e o que o
    // caminho de segmentos paralelos usa, onde o paralelismo ja esta na camada de cima e
    // mais slices so roubariam nucleo das outras tarefas. Esse caso segue single-slice.
    {
        // Regra do H.264: 0.5 x nucleos fisicos. Medido -- o rendimento por slice cai
        // rapido (1.70x com 2, 2.26x com 4, 2.69x com 8): de 4 para 8 o consumo dobra
        // para render 19%.
        int budget = codec_physical_cores() / 2;

        // Geometria: SLICES HORIZONTAIS, faixas de linhas de macrobloco (16 px). Faixa
        // fina perde o contexto de predicao das vizinhas; exigimos 8 linhas por slice.
        int n_bands  = (p->Height / 16) / 8;

        int threads = codec_threads(p->Threads, budget, n_bands);
        if (threads > 1)
        {
            param.iMultipleThreadIdc = (unsigned short)threads;
            param.sSpatialLayers[0].sSliceArgument.uiSliceMode = SM_FIXEDSLCNUM_SLICE;
            param.sSpatialLayers[0].sSliceArgument.uiSliceNum  = (unsigned int)threads;
        }
    }

    if ((*enc)->InitializeExt(enc, &param) != 0) { WelsDestroySVCEncoder(enc); return 0; }
    int fmt = videoFormatI420;
    (*enc)->SetOption(enc, ENCODER_OPTION_DATAFORMAT, &fmt);

    H264Enc* c = (H264Enc*)memop_calloc_raw(1, sizeof(H264Enc));
    if (!c) { (*enc)->Uninitialize(enc); WelsDestroySVCEncoder(enc); return 0; }
    c->enc = enc; c->width = p->Width; c->height = p->Height; c->fps = p->Fps > 0 ? p->Fps : 30;

    MediaEncoder* e = (MediaEncoder*)memop_calloc_raw(1, sizeof(MediaEncoder));
    if (!e) { (*enc)->Uninitialize(enc); WelsDestroySVCEncoder(enc); memop_free_raw(c); return 0; }
    e->Codec = MEDIA_CODEC_H264; e->Ctx = c;
    e->SendFrame = h264_send; e->ReceivePacket = h264_recv; e->Close = h264_enc_close;
    e->SetBitrate = h264_set_bitrate;
    return e;
}

// ---------------- Decoder ----------------
typedef struct { ISVCDecoder* dec; uint8_t* planes_copy; } H264Dec;

static int h264_dsend(MediaDecoder* d, const MediaPacket* pkt)
{
    (void)d; (void)pkt;
    return 0; // decode e feito em ReceiveFrame (DecodeFrameNoDelay) — ver nota abaixo
}

// Observacao: OpenH264 decoda com DecodeFrameNoDelay(dec, buf, size, pData[3], &BufferInfo).
// Para casar com a interface Send/Receive, guardamos o ultimo pacote e decodamos no Receive.
// (Implementacao minima; validar buffering/estados na versao instalada.)
static int h264_drecv(MediaDecoder* d, MediaFrame* out) { (void)d; (void)out; return 0; } // TODO
static void h264_dec_close(MediaDecoder* d)
{
    if (!d) return; H264Dec* c = (H264Dec*)d->Ctx;
    if (c) { if (c->dec) { (*c->dec)->Uninitialize(c->dec); WelsDestroyDecoder(c->dec); } memop_free_raw(c); }
    memop_free_raw(d);
}

MediaDecoder* h264_decoder_open(void)
{
    ISVCDecoder* dec = 0;
    if (WelsCreateDecoder(&dec) != 0 || !dec) return 0;
    SDecodingParam param; memset(&param, 0, sizeof(param));
    param.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
    if ((*dec)->Initialize(dec, &param) != 0) { WelsDestroyDecoder(dec); return 0; }

    H264Dec* c = (H264Dec*)memop_calloc_raw(1, sizeof(H264Dec));
    if (!c) { (*dec)->Uninitialize(dec); WelsDestroyDecoder(dec); return 0; }
    c->dec = dec;
    MediaDecoder* d = (MediaDecoder*)memop_calloc_raw(1, sizeof(MediaDecoder));
    if (!d) { (*dec)->Uninitialize(dec); WelsDestroyDecoder(dec); memop_free_raw(c); return 0; }
    d->Codec = MEDIA_CODEC_H264; d->Ctx = c;
    d->SendPacket = h264_dsend; d->ReceiveFrame = h264_drecv; d->Close = h264_dec_close;
    return d;
}

#else   // OpenH264 nao compilado

MediaEncoder* h264_encoder_open(const MediaEncoderParams* p) { (void)p; return 0; }
MediaDecoder* h264_decoder_open(void)                        { return 0; }

#endif


// ============================================================================
//  O descritor deste projeto -- o UNICO simbolo que o nucleo enxerga daqui.
//  Ver codec_plugin.h.
// ============================================================================
#include "codec_plugin.h"

extern const H26xDecBackend h264_dec_backend;   // codec_h264_dec.c

#ifdef HAVE_OPENH264
  #define H264_COMPILED 1
#else
  #define H264_COMPILED 0
#endif

static MediaEncoder* h264_plugin_enc(const MediaEncoderParams* p, char* detail, int size)
{
    (void)detail; (void)size;          // software: quem descreve o degrau e o seletor
    return h264_encoder_open(p);
}

// openh264 faz os dois lados: binario da Cisco, com assembly (SSE2..AVX2 / NEON).
static const CodecPlugin H264[] =
{
    {
        CODEC_PLUGIN_ABI, MEDIA_CODEC_H264, CODEC_ROLE_ENCODE | CODEC_ROLE_DECODE,
        "openh264", "OpenH264 (Cisco), assembly built in",
        CODEC_OS_ALL, CODEC_ARCH_ALL, H264_COMPILED, 0,
        ISA_SSE2, ISA_AVX2, 1,
        h264_plugin_enc,
        h264_decoder_open, &h264_dec_backend, 0,
        0
    },
};

const CodecPluginSet codec_set_h264 =
{ CODEC_PLUGIN_ABI, "codec_h264", (int)(sizeof(H264) / sizeof(H264[0])), H264 };

// Compilado como plugin: o conjunto vira o export do modulo. Compilado estatico,
// esta linha some e o nucleo pega o conjunto pelo extern de sempre.
#ifdef CODEC_PLUGIN_BUILD
CODEC_PLUGIN_DECLARE(codec_set_h264)
#endif
