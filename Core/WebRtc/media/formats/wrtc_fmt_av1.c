//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): AV1 (especificacao RTP do AV1, AOMedia).
//
//  Cabecalho de agregacao (1 byte): Z (o primeiro elemento continua o ultimo do pacote anterior),
//  Y (o ultimo continua no proximo), W (quantos elementos; 0 = todos com tamanho LEB128), N
//  (comeco de sequencia codificada: quadro-chave com sequence header).
//
//  Empacotador: tira o delimitador temporal e a lista de tiles, tira o obu_size de cada OBU
//  (bit has_size_field = 0) e manda os OBUs como elementos com tamanho (W = 0), fragmentando o
//  que nao cabe. Desempacotador: aceita W de 0 a 3 e OBU com ou sem obu_size, e devolve a
//  unidade temporal de baixa sobrecarga: delimitador temporal + cada OBU com obu_size.

#include "media/formats/wrtc_fmt_internal.h"
#include <string.h>

#define OBU_SEQUENCE 1
#define OBU_DELIMITER 2
#define OBU_LIST_TILES 8

static int type_obu(uint8_t h) { return (h >> 3) & 0x0F; }

/* ================================================================== desempacotar */

/* Fecha o OBU juntado em d->obu: escreve no quadro com obu_size. */
static int close_obu(WrtcDepacketizer* d)
{
    uint8_t cab[2 + 8];
    if (!d->n_obu) return WRTC_ERROR_FORMAT;
    uint8_t h = d->obu[0];
    if (h & 0x80) return WRTC_ERROR_FORMAT;
    size_t nc = (h & 0x04) ? 2 : 1;
    if (d->n_obu < nc) return WRTC_ERROR_FORMAT;
    const uint8_t* body = d->obu + nc;
    size_t n = d->n_obu - nc;
    if (h & 0x02)
    {
        /* veio com obu_size dentro do elemento: confere e usa */
        uint64_t t;
        int l = wrtc_leb128_read(body, n, &t);
        if (l < 0 || (size_t)l + t != n) return WRTC_ERROR_FORMAT;
        body += l;
        n -= (size_t)l;
    }
    int type = type_obu(h);
    d->n_obu = 0;
    if (type == OBU_DELIMITER || type == OBU_LIST_TILES) return WRTC_OK;   /* o delimitador e nosso */
    if (type == OBU_SEQUENCE) d->key = 1;
    if (!d->n)
    {
        static const uint8_t td[2] = { 0x12, 0x00 };          /* delimitador temporal com obu_size 0 */
        int r = wrtc_fmt_append(d, td, 2);
        if (r != WRTC_OK) return r;
    }
    cab[0] = (uint8_t)(h | 0x02);
    if (nc == 2) cab[1] = d->obu[1];
    int l = wrtc_leb128_write(n, cab + nc, 8);
    int r = wrtc_fmt_append(d, cab, nc + (size_t)l);
    return r == WRTC_OK ? wrtc_fmt_append(d, body, n) : r;
}

int wrtc_fmt_av1_depacketizer(WrtcDepacketizer* d, const uint8_t* c, size_t n, int end_of_frame)
{
    (void)end_of_frame;
    uint8_t a = c[0];
    int z = a >> 7, y = (a >> 6) & 1, w = (a >> 4) & 3, nn = (a >> 3) & 1;
    if (z != d->is_open) return WRTC_ERROR_FORMAT;           /* continuacao sem comeco, ou comeco sem o fim do anterior */
    if (nn) d->key = 1;
    size_t i = 1;
    int elem = 0;
    while (i < n)
    {
        elem++;
        size_t t;
        if (w == 0 || elem < w)
        {
            uint64_t v;
            int l = wrtc_leb128_read(c + i, n - i, &v);
            if (l < 0 || v > n) return WRTC_ERROR_FORMAT;
            i += (size_t)l;
            t = (size_t)v;
        }
        else t = n - i;                                       /* o ultimo (W) vai ate o fim */
        if (!t || i + t > n) return WRTC_ERROR_FORMAT;
        int continuation = elem == 1 && z;
        if (!continuation && d->n_obu) return WRTC_ERROR_FORMAT;
        int r = wrtc_fmt_append_obu(d, c + i, t);
        if (r != WRTC_OK) return r;
        i += t;
        int last = i == n;
        if (last && y) { d->is_open = 1; return w && elem != w ? WRTC_ERROR_FORMAT : WRTC_OK; }
        r = close_obu(d);
        if (r != WRTC_OK) return r;
    }
    if (w && elem != w) return WRTC_ERROR_FORMAT;
    d->is_open = 0;
    return elem ? WRTC_OK : WRTC_ERROR_FORMAT;
}

/* ================================================================== empacotar */

/* Cada elemento e o OBU sem o obu_size: cabecalho (1 ou 2 bytes, com has_size_field = 0) e o
 * corpo. A unidade aponta o OBU no quadro de entrada; 'pulo' sao os bytes do obu_size que ficam
 * de fora. */
static size_t tam_cab(const uint8_t* o) { return (o[0] & 0x04) ? 2 : 1; }
static size_t tam_element(const WrtcUnit* u) { return u->n - u->skip; }

int wrtc_fmt_av1_frame(WrtcPacketizer* e)
{
    int k = wrtc_av1_obus(e->q, e->n, e->unid, WRTC_PACKETIZER_MAX_UNITS);
    if (k < 0) return k;
    int m = 0;
    for (int i = 0; i < k; i++)
    {
        int type = type_obu(e->q[e->unid[i].pos]);
        if (type == OBU_DELIMITER || type == OBU_LIST_TILES) continue;   /* nao vao no RTP */
        if (type == OBU_SEQUENCE) e->key = 1;
        e->unid[m++] = e->unid[i];
    }
    e->n_unid = m;
    return m ? WRTC_OK : WRTC_ERROR_FORMAT;
}

static size_t tam_leb(size_t v) { size_t n = 1; while (v >= 0x80) { v >>= 7; n++; } return n; }

/* Copia 'k' bytes do elemento 'u' a partir do byte 'desde'. */
static void copy(const WrtcPacketizer* e, const WrtcUnit* u, size_t since, size_t k, uint8_t* dst)
{
    const uint8_t* o = e->q + u->pos;
    size_t nc = tam_cab(o);
    while (k && since < nc)
    {
        *dst++ = since == 0 ? (uint8_t)(o[0] & ~0x02) : o[since];
        since++;
        k--;
    }
    if (k) memcpy(dst, o + u->skip + since, k);
}

int wrtc_fmt_av1_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last)
{
    size_t max = e->payload_max < cap ? e->payload_max : cap;
    if (e->u >= e->n_unid) return 0;
    size_t o = 1;
    int z = e->inside > 0, y = 0;
    while (e->u < e->n_unid)
    {
        const WrtcUnit* u = &e->unid[e->u];
        size_t remains = tam_element(u) - e->inside, avail = max - o;
        if (remains + tam_leb(remains) <= avail)
        {
            o += (size_t)wrtc_leb128_write(remains, c + o, avail);
            copy(e, u, e->inside, remains, c + o);
            o += remains;
            e->u++;
            e->inside = 0;
            continue;
        }
        if (avail < 2) break;                                 /* nao cabe nem 1 byte com o tamanho */
        size_t k = avail - 1;
        while (k + tam_leb(k) > avail) k--;                   /* o maximo que cabe com o seu tamanho */
        o += (size_t)wrtc_leb128_write(k, c + o, avail);
        copy(e, u, e->inside, k, c + o);
        o += k;
        e->inside += k;
        y = 1;
        break;
    }
    if (o == 1) return WRTC_ERROR_SHORT;
    /* N: primeiro pacote de uma sequencia nova (quadro com sequence header); W = 0 */
    c[0] = (uint8_t)((z << 7) | (y << 6) | ((e->key && e->packets == 0) ? 0x08 : 0));
    *last = e->u >= e->n_unid;
    return (int)o;
}
