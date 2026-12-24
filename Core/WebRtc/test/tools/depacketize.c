//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Desempacota o video de uma captura do Chrome (ferramenta da etapa 2.8) com a nossa camada
//  media/ e grava o bitstream montado, para o FFmpeg conferir se decodifica:
//  VP8/VP9/AV1 em IVF, H.264/H.265 em Annex-B.
//
//  O codec e o tipo de carga vem da resposta (o primeiro codec de video dela); entra so o RTP
//  desse tipo de carga e do primeiro SSRC que aparece com ele (o RTX e as sondas ficam de fora).
//
//  uso: depacketize <captura.bin> <resposta.sdp> <saida>
//  Resumo na saida padrao: codec, pacotes, quadros, chaves, perdas, quebrados, retidos,
//  malformados, pedidos de quadro-chave, tamanho.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "base/wrtc_base.h"
#include "sdp/wrtc_sdp.h"
#include "rtp/wrtc_rtp.h"
#include "media/wrtc_format.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char* read_file(const char* name, size_t* n)
{
    FILE* f = fopen(name, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long t = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char* b = (unsigned char*)malloc((size_t)t + 1);
    if (b && fread(b, 1, (size_t)t, f) == (size_t)t) { b[t] = 0; *n = (size_t)t; }
    else { free(b); b = NULL; }
    fclose(f);
    return b;
}

static int equal(const char* a, const char* b)
{
    for (; *a && *b; a++, b++) if ((*a | 0x20) != (*b | 0x20)) return 0;
    return *a == *b;
}

static int format_of(const char* name, WrtcFormat* f)
{
    static const struct { const char* name; WrtcFormat f; } T[] = {
        { "VP8", WRTC_FMT_VP8 }, { "VP9", WRTC_FMT_VP9 }, { "H264", WRTC_FMT_H264 },
        { "H265", WRTC_FMT_H265 }, { "AV1", WRTC_FMT_AV1 } };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++)
        if (equal(name, T[i].name)) { *f = T[i].f; return 1; }
    return 0;
}

static void read32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void header_ivf(FILE* f, WrtcFormat fmt, uint16_t width, uint16_t height, uint32_t frames)
{
    uint8_t h[32];
    memset(h, 0, sizeof h);
    memcpy(h, "DKIF", 4);
    h[6] = 32;
    memcpy(h + 8, fmt == WRTC_FMT_VP8 ? "VP80" : fmt == WRTC_FMT_VP9 ? "VP90" : "AV01", 4);
    h[12] = (uint8_t)width; h[13] = (uint8_t)(width >> 8);
    h[14] = (uint8_t)height; h[15] = (uint8_t)(height >> 8);
    read32(h + 16, 90000);                                      /* base de tempo 1/90000: o relogio do RTP */
    read32(h + 20, 1);
    read32(h + 24, frames);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, sizeof h, f);
}

int main(int argc, char** argv)
{
    if (argc < 4) { fprintf(stderr, "usage: depacketize <capture.bin> <answer.sdp> <output>\n"); return 2; }
    platform_init();
    size_t nb = 0, ns = 0;
    unsigned char* bruto = read_file(argv[1], &nb);
    char* text = (char*)read_file(argv[2], &ns);
    if (!bruto || !text) { fprintf(stderr, "no capture or answer\n"); return 1; }
    WrtcSdp* sdp = wrtc_sdp_create();
    if (wrtc_sdp_read(sdp, text, ns) != WRTC_OK) { fprintf(stderr, "invalid answer\n"); return 1; }

    int pt = -1;
    WrtcFormat fmt = WRTC_FMT_VP8;
    const char* name = "";
    for (int i = 0; i < sdp->n_medias && pt < 0; i++)
    {
        const WrtcSdpMedia* m = &sdp->medias[i];
        if (m->type != WRTC_SDP_VIDEO) continue;
        for (int k = 0; k < m->n_codecs && pt < 0; k++)
            if (format_of(m->codecs[k].name, &fmt)) { pt = m->codecs[k].pt; name = m->codecs[k].name; }
    }
    if (pt < 0) { fprintf(stderr, "the answer has no known video codec\n"); return 1; }
    int ivf = fmt == WRTC_FMT_VP8 || fmt == WRTC_FMT_VP9 || fmt == WRTC_FMT_AV1;

    FILE* output = fopen(argv[3], "wb");
    if (!output) return 1;
    if (ivf) header_ivf(output, fmt, 0, 0, 0);
    WrtcDepacketizer* d = wrtc_depacketizer_create(fmt, 0);
    uint32_t ssrc = 0, ts0 = 0, frames = 0;
    int has_ssrc = 0, first_key = -1;
    uint16_t width = 0, height = 0;
    long others = 0;
    size_t bytes = 0;
    for (size_t i = 0; i + 3 <= nb;)
    {
        char type = (char)bruto[i];
        size_t n = ((size_t)bruto[i + 1] << 8) | bruto[i + 2];
        const uint8_t* p = bruto + i + 3;
        i += 3 + n;
        if (i > nb) break;
        WrtcRtp r;
        if (type != 'R' || wrtc_rtp_read(&r, p, n) != WRTC_OK) continue;
        if (r.pt != pt) { others++; continue; }
        if (!has_ssrc) { has_ssrc = 1; ssrc = r.ssrc; ts0 = r.ts; }
        if (r.ssrc != ssrc) { others++; continue; }
        WrtcFrame q;
        int ready = wrtc_depacketizer_put(d, r.seq, r.ts, r.marker, r.payload, r.n_payload, &q);
        wrtc_depacketizer_request_keyframe(d);                            /* conta o pedido (aqui nao ha PLI a mandar) */
        if (ready != 1) continue;
        if (first_key < 0) first_key = q.key;
        if (q.key && !width)
        {
            int key = 0;
            if (fmt == WRTC_FMT_VP9) wrtc_vp9_header(q.data, q.n, &key, &width, &height);
            if (fmt == WRTC_FMT_VP8 && q.n >= 10)
            {
                width = (uint16_t)((q.data[6] | (q.data[7] << 8)) & 0x3FFF);
                height = (uint16_t)((q.data[8] | (q.data[9] << 8)) & 0x3FFF);
            }
        }
        if (ivf)
        {
            uint8_t h[12];
            read32(h, (uint32_t)q.n);
            read32(h + 4, q.ts - ts0);
            read32(h + 8, 0);
            fwrite(h, 1, sizeof h, output);
        }
        fwrite(q.data, 1, q.n, output);
        frames++;
        bytes += q.n;
    }
    if (ivf) header_ivf(output, fmt, width, height, frames);
    fclose(output);
    const WrtcDepacketizerCounters* c = wrtc_depacketizer_counters(d);
    printf("codec %s pt %d ssrc %08x: %lld packets, %lld frames (%lld keyframes, the first %s), %lld losses,"
           "%lld broken, %lld held, %lld malformed, %lld keyframe requests; %zu bytes; %ld packets of other pt/ssrc; %ux%u\n",
           name, pt, ssrc, c->packets, c->frames, c->keys, first_key == 1 ? "key" : "NOT keyframe",
           c->losses, c->broken_count, c->held, c->malformed, c->key_requests, bytes, others, width, height);
    int ok = c->frames > 0 && c->malformed == 0 && first_key == 1;
    wrtc_depacketizer_destroy(d);
    wrtc_sdp_destroy(sdp);
    free(bruto);
    free(text);
    return ok ? 0 : 1;
}
