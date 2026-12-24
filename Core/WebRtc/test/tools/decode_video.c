//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Confere quadros recebidos do Chrome com o decoder do MediaGateway (4.4 e 4.6).
//  uso: decode_video <arquivo> [h264|h265|vp8|vp9|av1]
//  Arquivo: quadros com tamanho de 4 bytes antes (o que a ponta C grava). Saida: "pacote,numero"
//  por quadro decodificado (numero lido nas 12 barras, na escala da resolucao) e, no stderr,
//  "resolucao LxA". VP8 desde 16/11 (so decode); a matrix.py confere o VP8 tambem com o FFmpeg.

#include "gw_decode.h"
#include "base/wrtc_base.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

int main(int argc, char** argv)
{
    if (argc < 2 || argc > 3) return 2;
    MediaCodec codec = MEDIA_CODEC_H264;
    if (argc == 3)
    {
        if (!strcmp(argv[2], "h265")) codec = MEDIA_CODEC_H265;
        else if (!strcmp(argv[2], "vp8")) codec = MEDIA_CODEC_VP8;     /* so decode (16/11) */
        else if (!strcmp(argv[2], "vp9")) codec = MEDIA_CODEC_VP9;
        else if (!strcmp(argv[2], "av1")) codec = MEDIA_CODEC_AV1;
        else if (strcmp(argv[2], "h264")) { fprintf(stderr, "codec %s without a decoder in Core\MediaGateway\n", argv[2]); return 3; }
    }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { fprintf(stderr, "missing file\n"); return 2; }
    platform_init();
    GwVideoDec* d = gw_vdec_open_accel(codec, MEDIA_ACCEL_SOFTWARE);
    if (!d) { fprintf(stderr, "gw_vdec_open failed\n"); fclose(f); return 2; }
    int frames = 0, packet = 0, width = 0, height = 0;
    for (;;)
    {
        uint32_t n;
        if (fread(&n, sizeof n, 1, f) != 1) break;
        if (n == 0 || n > 4000000) { fprintf(stderr, "invalid size %u\n", n); return 2; }
        uint8_t* data = (uint8_t*)wrtc_alloc(n);
        if (!data) { fprintf(stderr, "memory\n"); return 2; }
        if (fread(data, 1, n, f) != n) { fprintf(stderr, "truncated\n"); return 2; }
        if (gw_vdec_send(d, data, (int)n) < 0) { fprintf(stderr, "gw_vdec_send failed at frame %d\n", frames); return 2; }
        wrtc_free(data);
        GwImage img;
        int rc;
        while ((rc = gw_vdec_next(d, &img)) == 1)
        {
            if (img.Width < 320 || img.Height < 180) { fprintf(stderr, "resolution %dx%d\n", img.Width, img.Height); return 2; }
            if (width && (img.Width != width || img.Height != height)) fprintf(stderr, "resolution changed: %dx%d\n", img.Width, img.Height);
            width = img.Width;
            height = img.Height;
            int number = 0, y = 90 * height / 180;
            for (int bit = 0; bit < 12; bit++)
                if (img.Planes[0][y * img.Strides[0] + (25 + bit * 24) * width / 320] > 128)
                    number |= 1 << bit;
            printf("%d,%d\n", packet, number);
            frames++;
        }
        if (rc < 0) { fprintf(stderr, "gw_vdec_next failed at frame %d\n", frames); return 2; }
        packet++;
    }
    fprintf(stderr, "resolution %dx%d\n", width, height);
    gw_vdec_close(&d);
    fclose(f);
    return frames >= 30 ? 0 : 1;
}
