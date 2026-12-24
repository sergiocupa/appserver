//  Testes que dependem de HARDWARE (encoder por hardware e decode por GPU), em C.
//
//  Regra desta suite: eles NAO podem falhar numa maquina sem o equipamento. O que a maquina
//  nao tem, o teste anota e passa -- caso contrario a suite ficaria vermelha em qualquer
//  lugar que nao fosse esta estacao, e uma suite que vive vermelha nao e lida.
//  O que eles garantem, onde ha hardware: que a cascata (hardware -> GPU -> SIMD -> threads)
//  entrega um backend utilizavel e que o que ele produz volta a ser decodificado.

#include "tests.h"
#include "media_codec.h"
#include "enc_select.h"
#include "gw_decode.h"
#include <string.h>
#include <stdio.h>

#define LARG 320
#define HEIGHT  240
#define FRAMES 12

static void frame_synthetic(unsigned char* y, unsigned char* u, unsigned char* v, int n)
{
    int i, j;
    for (j = 0; j < HEIGHT; j++)
        for (i = 0; i < LARG; i++)
            y[j * LARG + i] = (unsigned char)((i * 2 + j + n * 5) & 0xFF);
    memset(u, 110, (size_t)(LARG / 2) * (HEIGHT / 2));
    memset(v, 140, (size_t)(LARG / 2) * (HEIGHT / 2));
}

// Codifica QUADROS quadros em H.264 com a aceleracao pedida. Devolve o numero de pacotes,
// ou -1 se nao houver encoder para aquele degrau.
static int encode_h264(int accel, char* backend, int tam_backend, unsigned char* output, int* tam_output)
{
    MediaEncoderParams p;
    MediaEncoder* enc;
    unsigned char *y, *u, *v;
    int n, packets = 0, used = 0;

    memset(&p, 0, sizeof(p));
    p.Codec = MEDIA_CODEC_H264; p.Width = LARG; p.Height = HEIGHT;
    p.Fps = 30; p.BitrateBps = 800000; p.Accel = accel;

    enc = media_encoder_open(&p);
    if (!enc) return -1;

    if (backend && tam_backend > 0)
        snprintf(backend, (size_t)tam_backend, "%s", enc->Backend ? enc->Backend : "?");

    y = (unsigned char*)memop_alloc_raw(LARG * HEIGHT);
    u = (unsigned char*)memop_alloc_raw(LARG * HEIGHT / 4);
    v = (unsigned char*)memop_alloc_raw(LARG * HEIGHT / 4);

    for (n = 0; n < FRAMES; n++)
    {
        MediaFrame fr; MediaPacket pk;
        frame_synthetic(y, u, v, n);
        memset(&fr, 0, sizeof(fr));
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = LARG; fr.Height = HEIGHT;
        fr.Y = y; fr.StrideY = LARG; fr.U = u; fr.StrideU = LARG / 2; fr.V = v; fr.StrideV = LARG / 2;
        fr.Pts = n;
        if (enc->SendFrame(enc, &fr) < 0) break;
        while (enc->ReceivePacket(enc, &pk) == 1)
        {
            if (output && tam_output && used + pk.Size <= *tam_output)
            { memcpy(output + used, pk.Data, (size_t)pk.Size); used += pk.Size; }
            packets++;
        }
    }

    {
        MediaPacket pk;
        enc->SendFrame(enc, 0);
        while (enc->ReceivePacket(enc, &pk) == 1)
        {
            if (output && tam_output && used + pk.Size <= *tam_output)
            { memcpy(output + used, pk.Data, (size_t)pk.Size); used += pk.Size; }
            packets++;
        }
    }

    enc->Close(enc);
    memop_free_raw(y); memop_free_raw(u); memop_free_raw(v);
    if (tam_output) *tam_output = used;
    return packets;
}

void test_hardware_encoder_h264(TestResult* r)
{
    EncBackendInfo list[8];
    char backend[96] = { 0 };
    int n, i, has_hw = 0, packets, tam = 0;

    t_start(r);

    n = media_encoder_list(MEDIA_CODEC_H264, list, 8);
    for (i = 0; i < n && i < 8; i++)
        if (list[i].Tier == ENC_TIER_HARDWARE && list[i].Available) has_hw = 1;

    if (!has_hw) T_SKIP(r, "this machine has no hardware H.264 encoder");

    packets = encode_h264(MEDIA_ACCEL_HARDWARE, backend, sizeof(backend), 0, &tam);
    T_ASSERT(r, packets > 0,
             "the list announces a hardware encoder, but it produced no packet (backend '%s')", backend);
}

void test_decodes_what_the_encoder_produced(TestResult* r)
{
    static unsigned char stream[1 << 20];
    GwVideoDec* dec;
    GwImage img;
    char backend[96] = { 0 };
    int tam = (int)sizeof(stream), packets, decoded = 0;
    int last_width = 0, last_height = 0;

    t_start(r);

    // AUTO: pega o melhor degrau que existir (hardware, GPU, SIMD ou threads).
    packets = encode_h264(MEDIA_ACCEL_AUTO, backend, sizeof(backend), stream, &tam);
    if (packets < 0) T_SKIP(r, "this build has no H.264 encoder");

    T_ASSERT(r, packets > 0 && tam > 0, "encoder '%s' produced no bitstream", backend);

    dec = gw_vdec_open(MEDIA_CODEC_H264);
    T_ASSERT(r, dec != 0, "could not open the H.264 decoder");

    // A largura/altura tem de ser guardadas DENTRO do laco: a ultima chamada devolve 0 e
    // nao toca na imagem, entao ler depois do laco pega lixo (foi o que este teste fez na
    // primeira versao, e acusou 0x0 com o decode funcionando).
    gw_vdec_send(dec, stream, tam);
    while (gw_vdec_next(dec, &img) == 1) { decoded++; last_width = img.Width; last_height = img.Height; }
    gw_vdec_send(dec, 0, 0);
    while (gw_vdec_next(dec, &img) == 1) { decoded++; last_width = img.Width; last_height = img.Height; }

    {
        const char* dec_backend = gw_vdec_backend(dec);
        int larg = last_width, height = last_height;
        gw_vdec_close(&dec);

        T_ASSERT(r, decoded > 0,
                 "nothing was decoded (encoder '%s', decoder '%s', %d bytes)",
                 backend, dec_backend ? dec_backend : "?", tam);
        T_ASSERT(r, larg == LARG && height == HEIGHT,
                 "decoded resolution %dx%d, expected %dx%d", larg, height, LARG, HEIGHT);
    }
}
