//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Detecta o inicio dos bipes recebidos do Chrome (4.5 e 4.6).
//  uso: decode_audio <arquivo> [opus|opus2|pcmu|pcma]
//  Arquivo: pacotes com tamanho de 4 bytes antes (o que a ponta C grava). Saida, por bipe:
//  "pacote,amostra" (amostra contada a 48 kHz dentro do pacote); com opus2 (estereo), uma 3a
//  coluna diz em que canais o bipe apareceu: 1 esquerdo, 2 direito, 3 os dois.

#include "opus.h"
#include "base/wrtc_base.h"
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* G.711 (ITU-T G.711) para linear de 16 bits */
static int16_t of_ulaw(uint8_t u)
{
    u = (uint8_t)~u;
    int t = ((u & 0x0F) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

static int16_t of_alaw(uint8_t a)
{
    a ^= 0x55;
    int t = (a & 0x0F) << 4;
    int seg = (a & 0x70) >> 4;
    if (seg == 0) t += 8;
    else if (seg == 1) t += 0x108;
    else t = (t + 0x108) << (seg - 1);
    return (int16_t)((a & 0x80) ? t : -t);
}

int main(int argc, char** argv)
{
    if (argc < 2 || argc > 3) return 2;
    const char* codec = argc == 3 ? argv[2] : "opus";
    int g711 = !strcmp(codec, "pcmu") ? 1 : !strcmp(codec, "pcma") ? 2 : 0;
    int channels = !strcmp(codec, "opus2") ? 2 : 1;
    if (!g711 && strcmp(codec, "opus") && strcmp(codec, "opus2")) return 2;
    int scale = g711 ? 6 : 1;                                /* 8 kHz -> amostra de 48 kHz */
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 2;
    platform_init();
    int err = 0;
    OpusDecoder* dec = g711 ? NULL : opus_decoder_create(48000, channels, &err);
    if (!g711 && (!dec || err != OPUS_OK)) return 2;
    int idx = 0, high = 0, found = 0;
    for (;;)
    {
        uint32_t n;
        if (fread(&n, sizeof n, 1, f) != 1) break;
        if (!n || n > 4000) return 2;
        unsigned char* data = (unsigned char*)wrtc_alloc(n);
        if (!data) return 2;
        if (fread(data, 1, n, f) != n) return 2;
        static opus_int16 pcm[5760 * 2];
        int samples;
        if (g711)
        {
            samples = (int)n;
            for (uint32_t i = 0; i < n; i++) pcm[i] = g711 == 1 ? of_ulaw(data[i]) : of_alaw(data[i]);
        }
        else samples = opus_decode(dec, data, (opus_int32)n, pcm, 5760, 0);
        wrtc_free(data);
        if (samples < 0) return 2;
        int first = -1, strong = 0, strong_c[2] = { 0, 0 };
        for (int i = 0; i < samples; i++)
            for (int c = 0; c < channels; c++)
            {
                int x = pcm[i * channels + c];
                int v = x < 0 ? -x : x;
                if (v > 2200) { if (first < 0) first = i; strong++; strong_c[c]++; }
            }
        int now = strong > 50 / scale;
        if (now && !high)
        {
            if (channels == 2) printf("%d,%d,%d\n", idx, first * scale, (strong_c[0] > 20) | ((strong_c[1] > 20) << 1));
            else printf("%d,%d\n", idx, first * scale);
            found++;
        }
        high = now;
        idx++;
    }
    if (dec) opus_decoder_destroy(dec);
    fclose(f);
    return found >= 3 ? 0 : 1;
}
