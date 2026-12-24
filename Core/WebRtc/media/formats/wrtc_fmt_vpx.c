//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): VP8 (RFC 7741) e VP9 (RFC 9628).
//
//  Empacotador: o quadro inteiro como uma particao, em pedacos de tamanho parecido, com
//  PictureID de 15 bits (o Chrome usa). VP9 em modo nao flexivel, uma camada, com a estrutura de
//  escalabilidade (SS: uma camada espacial com o tamanho) no primeiro pacote do quadro-chave.
//  Desempacotador: le os descritores inteiros (inclusive TL0PICIDX, TID, KEYIDX, P_DIFF, SS) e
//  junta as cargas; inicio pelo S/PID 0 (VP8) ou B (VP9).

#include "media/formats/wrtc_fmt_internal.h"
#include <string.h>

/* ================================================================== desempacotar */

int wrtc_fmt_vp8_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n)
{
    size_t i = 1;
    int x = c[0] >> 7, s = (c[0] >> 4) & 1, pid = c[0] & 7;
    if (x)
    {
        if (n < 2) return WRTC_ERROR_FORMAT;
        uint8_t b = c[1];
        i = 2;
        if (b & 0x80) { if (i >= n) return WRTC_ERROR_FORMAT; i += (c[i] & 0x80) ? 2 : 1; }   /* I: PictureID 7 ou 15 bits */
        if (b & 0x40) i++;                                    /* L: TL0PICIDX */
        if (b & 0x30) i++;                                    /* T ou K: TID/Y/KEYIDX */
    }
    if (i >= n) return WRTC_ERROR_FORMAT;                     /* sem carga */
    const uint8_t* p = c + i;
    if (s && pid == 0)
    {
        if (d->n) return WRTC_ERROR_FORMAT;                   /* segundo inicio no mesmo quadro */
        d->key = !(p[0] & 1);                               /* P = 0 no frame tag: quadro-chave */
    }
    else if (!d->n) return WRTC_ERROR_FORMAT;                 /* continuacao sem o inicio */
    return wrtc_fmt_append(d, p, n - i);
}

int wrtc_fmt_vp9_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n)
{
    uint8_t b = c[0];
    int I = b >> 7, P = (b >> 6) & 1, L = (b >> 5) & 1, F = (b >> 4) & 1, B = (b >> 3) & 1, V = (b >> 1) & 1;
    size_t i = 1;
    if (I) { if (i >= n) return WRTC_ERROR_FORMAT; i += (c[i] & 0x80) ? 2 : 1; }
    if (L) { i++; if (!F) i++; }                              /* TID/U/SID/D e, sem F, TL0PICIDX */
    if (F && P)
    {
        for (int k = 0; k < 3; k++)                           /* P_DIFF: ate 3, N no bit menor */
        {
            if (i >= n) return WRTC_ERROR_FORMAT;
            if (!(c[i++] & 1)) break;
            if (k == 2) return WRTC_ERROR_FORMAT;
        }
    }
    if (V)
    {
        if (i >= n) return WRTC_ERROR_FORMAT;
        uint8_t ss = c[i++];
        int ns = (ss >> 5) + 1, y = (ss >> 4) & 1, g = (ss >> 3) & 1;
        if (y) i += 4 * (size_t)ns;
        if (g)
        {
            if (i >= n) return WRTC_ERROR_FORMAT;
            int ng = c[i++];
            for (int k = 0; k < ng; k++)
            {
                if (i >= n) return WRTC_ERROR_FORMAT;
                int r = (c[i] >> 2) & 3;
                i += 1 + (size_t)r;
            }
        }
    }
    if (i >= n) return WRTC_ERROR_FORMAT;
    if (B)
    {
        if (d->n) return WRTC_ERROR_FORMAT;
        d->key = !P;
    }
    else if (!d->n) return WRTC_ERROR_FORMAT;
    return wrtc_fmt_append(d, c + i, n - i);
}

/* ================================================================== empacotar */

int wrtc_fmt_vpx_frame(WrtcPacketizer* e)
{
    e->picture_id = (uint16_t)((e->picture_id + 1) & 0x7FFF);
    if (e->f == WRTC_FMT_VP8) { e->key = !(e->q[0] & 1); return WRTC_OK; }
    int key = 0;
    e->width = e->height = 0;
    int r = wrtc_vp9_header(e->q, e->n, &key, &e->width, &e->height);
    if (r != WRTC_OK) return r;
    e->key = key;
    return WRTC_OK;
}

int wrtc_fmt_vpx_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last)
{
    size_t max = e->payload_max < cap ? e->payload_max : cap;
    if (e->pos >= e->n) return 0;
    int vp9 = e->f == WRTC_FMT_VP9, first = e->pos == 0;
    int ss = vp9 && e->key && e->width;
    size_t cab = vp9 ? 3 : 4, extra = ss ? 5 : 0;
    /* pacotes de tamanho parecido; o SS do primeiro divide o mesmo espaco que os dados */
    if (first) e->remain = wrtc_fmt_packets(e->n + extra, max - cab);
    if (!e->remain) return WRTC_ERROR;
    size_t remains = e->n - e->pos, k = (remains + (first ? extra : 0) + e->remain - 1) / e->remain;
    if (first) k = k > extra ? k - extra : 0;
    e->remain--;
    if (k > remains) k = remains;
    if (!k) return WRTC_ERROR_SHORT;
    int end = k == remains;
    size_t o = 0;
    if (vp9)
    {
        c[o++] = (uint8_t)(0x80 | (e->key ? 0 : 0x40) | (first ? 0x08 : 0) | (end ? 0x04 : 0) | (ss && first ? 0x02 : 0));
        c[o++] = (uint8_t)(0x80 | (e->picture_id >> 8));
        c[o++] = (uint8_t)e->picture_id;
        if (ss && first)
        {
            c[o++] = 0x10;                                    /* N_S = 0 (uma camada), Y = 1, G = 0 */
            c[o++] = (uint8_t)(e->width >> 8); c[o++] = (uint8_t)e->width;
            c[o++] = (uint8_t)(e->height >> 8); c[o++] = (uint8_t)e->height;
        }
    }
    else
    {
        c[o++] = (uint8_t)(0x80 | (first ? 0x10 : 0));     /* X, S no primeiro, PID 0 */
        c[o++] = 0x80;                                        /* I */
        c[o++] = (uint8_t)(0x80 | (e->picture_id >> 8));
        c[o++] = (uint8_t)e->picture_id;
    }
    memcpy(c + o, e->q + e->pos, k);
    o += k;
    e->pos += k;
    *last = end;
    return (int)o;
}
