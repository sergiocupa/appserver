//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (rtp): RTCP composto e feedback do WebRTC (ver wrtc_rtcp.h).

#include "rtp/wrtc_rtcp.h"
#include "base/wrtc_bytes.h"
#include <string.h>

#define REMB_ID 0x52454D42u          /* "REMB" */

/* ================================================================== leitura */

void wrtc_rtcp_reader(WrtcRtcpReader* l, const uint8_t* d, size_t n)
{
    if (!l) return;
    l->d = d;
    l->n = d ? n : 0;
    l->pos = 0;
}

static void le_block(const uint8_t* b, WrtcRtcpBlock* r)
{
    uint32_t c = ((uint32_t)b[5] << 16) | ((uint32_t)b[6] << 8) | b[7];
    r->ssrc = wrtc_be32(b);
    r->fraction = b[4];
    r->lost_count = (c & 0x800000) ? (int32_t)(c | 0xFF000000u) : (int32_t)c;
    r->largest_seq = wrtc_be32(b + 8);
    r->jitter = wrtc_be32(b + 12);
    r->lsr = wrtc_be32(b + 16);
    r->dlsr = wrtc_be32(b + 20);
}

/* TWCC: valida e (se v != NULL) decodifica. Devolve n_status ou erro. */
static int twcc_decode(const uint8_t* f, size_t n, WrtcTwcc* cab, WrtcTwccPacket* v, int max)
{
    if (n < 8) return WRTC_ERROR_SHORT;
    uint16_t base = wrtc_be16(f), total = wrtc_be16(f + 2);
    uint32_t ref = ((uint32_t)f[4] << 16) | ((uint32_t)f[5] << 8) | f[6];
    if (cab)
    {
        cab->base_seq = base;
        cab->n_status = total;
        cab->ref_time = (ref & 0x800000) ? (int32_t)(ref | 0xFF000000u) : (int32_t)ref;
        cab->fb_count = f[7];
    }
    if (v && max < total) return WRTC_ERROR_SUPPORT;
    size_t pos = 8;
    int idx = 0, received_small = 0, received_large = 0;
    while (idx < total)
    {
        if (pos + 2 > n) return WRTC_ERROR_SHORT;
        uint16_t c = wrtc_be16(f + pos);
        pos += 2;
        if (!(c & 0x8000))
        {
            uint8_t s = (uint8_t)((c >> 13) & 3);
            int run = c & 0x1FFF;
            if (s == 3 || run == 0 || idx + run > total) return WRTC_ERROR_FORMAT;   /* reservado, vazio ou alem da contagem */
            for (int k = 0; k < run; k++, idx++)
            {
                if (v) v[idx].symbol = s;
                if (s == 1) received_small++;
                else if (s == 2) received_large++;
            }
        }
        else
        {
            int two = (c & 0x4000) != 0, cap = two ? 7 : 14;
            for (int k = 0; k < cap && idx < total; k++, idx++)
            {
                uint8_t s = two ? (uint8_t)((c >> (2 * (6 - k))) & 3) : (uint8_t)((c >> (13 - k)) & 1);
                if (s == 3) return WRTC_ERROR_FORMAT;
                if (v) v[idx].symbol = s;
                if (s == 1) received_small++;
                else if (s == 2) received_large++;
            }
        }
    }
    if (pos + (size_t)received_small + 2 * (size_t)received_large > n) return WRTC_ERROR_SHORT;
    for (int i = 0; i < total; i++)
    {
        uint8_t s = v ? v[i].symbol : 0;
        if (v)
        {
            v[i].seq = (uint16_t)(base + i);
            v[i].delta = 0;
            if (s == 1) v[i].delta = f[pos++];
            else if (s == 2) { v[i].delta = (int16_t)wrtc_be16(f + pos); pos += 2; }
        }
    }
    if (!v) pos += (size_t)received_small + 2 * (size_t)received_large;
    if (n - pos >= 4) return WRTC_ERROR_FORMAT;                 /* sobra que nao e alinhamento */
    for (size_t i = pos; i < n; i++) if (f[i]) return WRTC_ERROR_FORMAT;
    return total;
}

static int decode(WrtcRtcpPacket* p, const uint8_t* d, size_t util)
{
    int rc = p->fmt;
    switch (p->type)
    {
        case WRTC_RTCP_SR:
        case WRTC_RTCP_RR:
        {
            size_t ini = p->type == WRTC_RTCP_SR ? 28 : 8;
            if (util < ini + 24 * (size_t)rc) return WRTC_ERROR_FORMAT;     /* contagem maior que o pacote */
            p->ssrc = wrtc_be32(d + 4);
            if (p->type == WRTC_RTCP_SR)
            {
                p->ntp = ((uint64_t)wrtc_be32(d + 8) << 32) | wrtc_be32(d + 12);
                p->rtp_ts = wrtc_be32(d + 16);
                p->packets = wrtc_be32(d + 20);
                p->octets = wrtc_be32(d + 24);
            }
            p->n_blocks = rc;
            for (int i = 0; i < rc; i++) le_block(d + ini + 24 * (size_t)i, &p->blocks[i]);
            size_t end = ini + 24 * (size_t)rc;
            if (util > end) { p->extension = d + end; p->n_extension = util - end; }
            return WRTC_OK;
        }
        case WRTC_RTCP_SDES:
        {
            size_t pos = 4;
            if (rc > WRTC_RTCP_MAX_CHUNKS) return WRTC_ERROR_SUPPORT;
            for (int c = 0; c < rc; c++)
            {
                WrtcRtcpSdesChunk* pd = &p->chunks[c];
                if (pos + 4 > util) return WRTC_ERROR_FORMAT;
                pd->ssrc = wrtc_be32(d + pos);
                pos += 4;
                for (;;)
                {
                    if (pos >= util) return WRTC_ERROR_FORMAT;          /* sem o item final (nulo) */
                    if (d[pos] == 0)
                    {
                        pos = ((pos + 1 + 3) & ~(size_t)3);             /* nulo + alinhamento a 32 bits */
                        if (pos > util) return WRTC_ERROR_FORMAT;
                        break;
                    }
                    if (pos + 2 > util || pos + 2 + d[pos + 1] > util) return WRTC_ERROR_FORMAT;
                    if (pd->n_items == WRTC_RTCP_MAX_ITEMS) return WRTC_ERROR_SUPPORT;
                    pd->items[pd->n_items].type = d[pos];
                    pd->items[pd->n_items].n = d[pos + 1];
                    pd->items[pd->n_items].text = d + pos + 2;
                    pd->n_items++;
                    pos += 2 + (size_t)d[pos + 1];
                }
            }
            if (pos != util) return WRTC_ERROR_FORMAT;                  /* sobra depois dos pedacos */
            p->n_chunks = rc;
            if (rc) p->ssrc = p->chunks[0].ssrc;
            return WRTC_OK;
        }
        case WRTC_RTCP_BYE:
        {
            size_t pos = 4 + 4 * (size_t)rc;
            if (util < pos) return WRTC_ERROR_FORMAT;
            p->n_bye = rc;
            for (int i = 0; i < rc; i++) p->bye[i] = wrtc_be32(d + 4 + 4 * (size_t)i);
            if (rc) p->ssrc = p->bye[0];
            if (util > pos)
            {
                uint8_t len = d[pos];
                if (pos + 1 + len > util) return WRTC_ERROR_FORMAT;
                p->reason = d + pos + 1;
                p->n_reason = len;
                for (size_t i = pos + 1 + len; i < util; i++) if (d[i]) return WRTC_ERROR_FORMAT;
            }
            return WRTC_OK;
        }
        case WRTC_RTCP_RTPFB:
        case WRTC_RTCP_PSFB:
        {
            if (util < 12) return WRTC_ERROR_FORMAT;
            p->ssrc = wrtc_be32(d + 4);
            p->ssrc_media = wrtc_be32(d + 8);
            p->fci = d + 12;
            p->n_fci = util - 12;
            if (p->type == WRTC_RTCP_RTPFB && rc == 1 && (p->n_fci == 0 || p->n_fci % 4)) return WRTC_ERROR_FORMAT;   /* NACK */
            if (p->type == WRTC_RTCP_RTPFB && rc == 15)
            {
                int r = twcc_decode(p->fci, p->n_fci, NULL, NULL, 0);
                if (r < 0) return r;
            }
            if (p->type == WRTC_RTCP_PSFB && rc == 1 && p->n_fci) return WRTC_ERROR_FORMAT;                        /* PLI sem FCI */
            if (p->type == WRTC_RTCP_PSFB && rc == 4 && (p->n_fci == 0 || p->n_fci % 8)) return WRTC_ERROR_FORMAT; /* FIR */
            if (p->type == WRTC_RTCP_PSFB && rc == 15 && p->n_fci >= 4 && wrtc_be32(p->fci) == REMB_ID)
            {
                if (p->n_fci < 8 || p->n_fci < 8 + 4 * (size_t)p->fci[4]) return WRTC_ERROR_FORMAT;
            }
            return WRTC_OK;
        }
        default:
            return WRTC_OK;                                             /* XR, APP e outros: crus */
    }
}

int wrtc_rtcp_next(WrtcRtcpReader* l, WrtcRtcpPacket* p)
{
    if (!l || !p) return WRTC_ERROR_ARGUMENT;
    memset(p, 0, sizeof *p);
    if (l->pos >= l->n) return 0;
    const uint8_t* d = l->d + l->pos;
    size_t remains = l->n - l->pos;
    int r = WRTC_OK;
    if (remains < 4) r = WRTC_ERROR_SHORT;
    else if ((d[0] >> 6) != 2) r = WRTC_ERROR_FORMAT;
    size_t tam = 0, util = 0;
    if (r == WRTC_OK)
    {
        tam = ((size_t)wrtc_be16(d + 2) + 1) * 4;
        if (tam > remains) r = WRTC_ERROR_SHORT;
    }
    if (r == WRTC_OK)
    {
        p->type = d[1];
        p->fmt = d[0] & 0x1F;
        p->bytes = d;
        p->n = tam;
        util = tam;
        if (d[0] & 0x20)
        {
            uint8_t c = d[tam - 1];
            if (c == 0 || c > tam - 4) r = WRTC_ERROR_FORMAT;
            else { p->n_padding = c; util = tam - c; }
        }
    }
    if (r == WRTC_OK) r = decode(p, d, util);
    if (r != WRTC_OK) { l->pos = l->n; return r; }                  /* malformado: o resto do composto nao e lido */
    l->pos += tam;
    return 1;
}

int wrtc_rtcp_validate(const uint8_t* d, size_t n)
{
    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    int k = 0, r;
    if (!d || n < 4) return WRTC_ERROR_SHORT;
    wrtc_rtcp_reader(&l, d, n);
    while ((r = wrtc_rtcp_next(&l, &p)) == 1) k++;
    return r < 0 ? r : k;
}

int wrtc_rtcp_nack(const WrtcRtcpPacket* p, uint16_t* seqs, int max)
{
    if (!p || p->type != WRTC_RTCP_RTPFB || p->fmt != 1) return WRTC_ERROR_ARGUMENT;
    int k = 0;
    for (size_t i = 0; i + 4 <= p->n_fci; i += 4)
    {
        uint16_t pid = wrtc_be16(p->fci + i), blp = wrtc_be16(p->fci + i + 2);
        for (int b = -1; b < 16; b++)
        {
            if (b >= 0 && !((blp >> b) & 1)) continue;
            if (k == max) return WRTC_ERROR_SUPPORT;
            if (seqs) seqs[k] = (uint16_t)(pid + b + 1);
            k++;
        }
    }
    return k;
}

int wrtc_rtcp_nack_from(const WrtcRtcpPacket* p, size_t* pos, uint16_t* seqs, int max)
{
    if (!p || !pos || !seqs || max < 17 || p->type != WRTC_RTCP_RTPFB || p->fmt != 1) return WRTC_ERROR_ARGUMENT;
    int k = 0;
    size_t i = *pos;
    for (; i + 4 <= p->n_fci; i += 4)
    {
        uint16_t pid = wrtc_be16(p->fci + i), blp = wrtc_be16(p->fci + i + 2);
        int n = 1;
        for (int b = 0; b < 16; b++) n += (blp >> b) & 1;
        if (k + n > max) break;
        for (int b = -1; b < 16; b++)
            if (b < 0 || ((blp >> b) & 1)) seqs[k++] = (uint16_t)(pid + b + 1);
    }
    *pos = i;
    return k;
}

int wrtc_rtcp_fir(const WrtcRtcpPacket* p, WrtcRtcpFir* v, int max)
{
    if (!p || p->type != WRTC_RTCP_PSFB || p->fmt != 4) return WRTC_ERROR_ARGUMENT;
    int k = 0;
    for (size_t i = 0; i + 8 <= p->n_fci; i += 8)
    {
        if (k == max) return WRTC_ERROR_SUPPORT;
        if (v) { v[k].ssrc = wrtc_be32(p->fci + i); v[k].seq = p->fci[i + 4]; }
        k++;
    }
    return k;
}

int wrtc_rtcp_remb(const WrtcRtcpPacket* p, uint64_t* bps, uint32_t* ssrcs, int max)
{
    if (!p || p->type != WRTC_RTCP_PSFB || p->fmt != 15 || p->n_fci < 8 || wrtc_be32(p->fci) != REMB_ID) return WRTC_ERROR_ARGUMENT;
    int num = p->fci[4];
    uint8_t exp = p->fci[5] >> 2;
    uint32_t mant = ((uint32_t)(p->fci[5] & 3) << 16) | ((uint32_t)p->fci[6] << 8) | p->fci[7];
    if (bps) *bps = (uint64_t)mant << exp;
    if (num > max && ssrcs) return WRTC_ERROR_SUPPORT;
    for (int i = 0; i < num && ssrcs; i++) ssrcs[i] = wrtc_be32(p->fci + 8 + 4 * (size_t)i);
    return num;
}

int wrtc_rtcp_twcc(const WrtcRtcpPacket* p, WrtcTwcc* cab, WrtcTwccPacket* v, int max)
{
    if (!p || p->type != WRTC_RTCP_RTPFB || p->fmt != 15) return WRTC_ERROR_ARGUMENT;
    if (cab) { memset(cab, 0, sizeof *cab); cab->ssrc = p->ssrc; cab->ssrc_media = p->ssrc_media; }
    return twcc_decode(p->fci, p->n_fci, cab, v, max);
}

/* ================================================================== escrita */

void wrtc_rtcp_writer(WrtcRtcpWriter* w, uint8_t* buf, size_t cap)
{
    if (!w) return;
    w->buf = buf;
    w->cap = buf ? cap : 0;
    w->n = 0;
    w->error = WRTC_OK;
}

static void put(WrtcRtcpWriter* w, const void* d, size_t n)
{
    if (w->error) return;
    if (w->n + n > w->cap) { w->error = WRTC_ERROR_SHORT; return; }
    if (d) memcpy(w->buf + w->n, d, n);
    else memset(w->buf + w->n, 0, n);
    w->n += n;
}

static void put8(WrtcRtcpWriter* w, uint8_t v) { put(w, &v, 1); }
static void put16(WrtcRtcpWriter* w, uint16_t v) { uint8_t b[2]; wrtc_put_be16(b, v); put(w, b, 2); }
static void put24(WrtcRtcpWriter* w, uint32_t v) { uint8_t b[3] = { (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; put(w, b, 3); }
static void put32(WrtcRtcpWriter* w, uint32_t v) { uint8_t b[4]; wrtc_put_be32(b, v); put(w, b, 4); }

static size_t open_message(WrtcRtcpWriter* w, uint8_t fmt, uint8_t pt)
{
    size_t ini = w->n;
    put8(w, (uint8_t)(0x80 | (fmt & 0x1F)));
    put8(w, pt);
    put16(w, 0);
    return ini;
}

/* Completa o tamanho (palavras - 1). Com 'preencher', alinha a 32 bits com o bit P, como o
 * libwebrtc faz no TWCC; sem, alinha com zeros dentro do pacote. */
static int do_close(WrtcRtcpWriter* w, size_t ini, int fill)
{
    size_t n = w->n - ini, missing = (4 - n % 4) % 4;
    if (missing && fill)
    {
        put(w, NULL, missing - 1);
        put8(w, (uint8_t)missing);
        if (!w->error) w->buf[ini] |= 0x20;
    }
    else if (missing) put(w, NULL, missing);
    if (w->error) { w->n = ini; return w->error; }
    wrtc_put_be16(w->buf + ini + 2, (uint16_t)((w->n - ini) / 4 - 1));
    return WRTC_OK;
}

static void put_block(WrtcRtcpWriter* w, const WrtcRtcpBlock* b)
{
    put32(w, b->ssrc);
    put8(w, b->fraction);
    put24(w, (uint32_t)b->lost_count & 0xFFFFFF);
    put32(w, b->largest_seq);
    put32(w, b->jitter);
    put32(w, b->lsr);
    put32(w, b->dlsr);
}

int wrtc_rtcp_put_sr(WrtcRtcpWriter* w, uint32_t ssrc, uint64_t ntp, uint32_t rtp_ts, uint32_t packets, uint32_t octets,
                     const WrtcRtcpBlock* b, int n)
{
    if (!w || n < 0 || n > WRTC_RTCP_MAX_BLOCKS || (n && !b)) return WRTC_ERROR_ARGUMENT;
    size_t ini = open_message(w, (uint8_t)n, WRTC_RTCP_SR);
    put32(w, ssrc);
    put32(w, (uint32_t)(ntp >> 32));
    put32(w, (uint32_t)ntp);
    put32(w, rtp_ts);
    put32(w, packets);
    put32(w, octets);
    for (int i = 0; i < n; i++) put_block(w, &b[i]);
    return do_close(w, ini, 0);
}

int wrtc_rtcp_put_rr(WrtcRtcpWriter* w, uint32_t ssrc, const WrtcRtcpBlock* b, int n)
{
    if (!w || n < 0 || n > WRTC_RTCP_MAX_BLOCKS || (n && !b)) return WRTC_ERROR_ARGUMENT;
    size_t ini = open_message(w, (uint8_t)n, WRTC_RTCP_RR);
    put32(w, ssrc);
    for (int i = 0; i < n; i++) put_block(w, &b[i]);
    return do_close(w, ini, 0);
}

int wrtc_rtcp_put_sdes(WrtcRtcpWriter* w, const WrtcRtcpSdesChunk* chunks, int n)
{
    if (!w || n < 0 || n > 31 || (n && !chunks)) return WRTC_ERROR_ARGUMENT;
    size_t ini = open_message(w, (uint8_t)n, WRTC_RTCP_SDES);
    for (int c = 0; c < n; c++)
    {
        put32(w, chunks[c].ssrc);
        for (int i = 0; i < chunks[c].n_items; i++)
        {
            put8(w, chunks[c].items[i].type);
            put8(w, chunks[c].items[i].n);
            put(w, chunks[c].items[i].text, chunks[c].items[i].n);
        }
        put8(w, 0);                                           /* fim dos itens */
        size_t rel = w->n - ini;
        put(w, NULL, (4 - rel % 4) % 4);                      /* alinhamento do pedaco */
    }
    return do_close(w, ini, 0);
}

int wrtc_rtcp_put_cname(WrtcRtcpWriter* w, uint32_t ssrc, const char* cname)
{
    WrtcRtcpSdesChunk p;
    size_t n = cname ? strlen(cname) : 0;
    if (!n || n > 255) return WRTC_ERROR_ARGUMENT;
    memset(&p, 0, sizeof p);
    p.ssrc = ssrc;
    p.n_items = 1;
    p.items[0].type = 1;                                      /* CNAME */
    p.items[0].n = (uint8_t)n;
    p.items[0].text = (const uint8_t*)cname;
    return wrtc_rtcp_put_sdes(w, &p, 1);
}

int wrtc_rtcp_put_bye(WrtcRtcpWriter* w, const uint32_t* ssrcs, int n, const char* reason, size_t n_reason)
{
    if (!w || n < 0 || n > 31 || (n && !ssrcs) || n_reason > 255 || (n_reason && !reason)) return WRTC_ERROR_ARGUMENT;
    size_t ini = open_message(w, (uint8_t)n, WRTC_RTCP_BYE);
    for (int i = 0; i < n; i++) put32(w, ssrcs[i]);
    if (n_reason) { put8(w, (uint8_t)n_reason); put(w, reason, n_reason); }
    return do_close(w, ini, 0);
}

int wrtc_rtcp_put_nack(WrtcRtcpWriter* w, uint32_t ssrc, uint32_t ssrc_media, const uint16_t* seqs, int n)
{
    if (!w || n <= 0 || !seqs) return WRTC_ERROR_ARGUMENT;
    size_t ini = open_message(w, 1, WRTC_RTCP_RTPFB);
    put32(w, ssrc);
    put32(w, ssrc_media);
    /* como o libwebrtc (Nack::Pack): na ordem dada, cada PID cobre os 16 seguintes no BLP */
    for (int i = 0; i < n;)
    {
        uint16_t pid = seqs[i++], blp = 0;
        while (i < n)
        {
            uint16_t d = (uint16_t)(seqs[i] - pid - 1);
            if (d > 15) break;
            blp |= (uint16_t)(1u << d);
            i++;
        }
        put16(w, pid);
        put16(w, blp);
    }
    return do_close(w, ini, 0);
}

int wrtc_rtcp_put_pli(WrtcRtcpWriter* w, uint32_t ssrc, uint32_t ssrc_media)
{
    if (!w) return WRTC_ERROR_ARGUMENT;
    size_t ini = open_message(w, 1, WRTC_RTCP_PSFB);
    put32(w, ssrc);
    put32(w, ssrc_media);
    return do_close(w, ini, 0);
}

int wrtc_rtcp_put_fir(WrtcRtcpWriter* w, uint32_t ssrc, const WrtcRtcpFir* v, int n)
{
    if (!w || n <= 0 || !v) return WRTC_ERROR_ARGUMENT;
    size_t ini = open_message(w, 4, WRTC_RTCP_PSFB);
    put32(w, ssrc);
    put32(w, 0);                                              /* SSRC da midia: 0 no FIR (RFC 5104 4.3.1) */
    for (int i = 0; i < n; i++) { put32(w, v[i].ssrc); put8(w, v[i].seq); put24(w, 0); }
    return do_close(w, ini, 0);
}

int wrtc_rtcp_put_remb(WrtcRtcpWriter* w, uint32_t ssrc, uint64_t bps, const uint32_t* ssrcs, int n)
{
    if (!w || n < 0 || n > 255 || (n && !ssrcs)) return WRTC_ERROR_ARGUMENT;
    /* como o libwebrtc (Remb::Create): menor expoente com bps <= 0x3FFFF << exp */
    uint8_t exp = 0;
    while (exp < 46 && bps > ((uint64_t)0x3FFFF << exp)) exp++;
    if (bps > ((uint64_t)0x3FFFF << exp)) return WRTC_ERROR_ARGUMENT;
    uint32_t mant = (uint32_t)(bps >> exp);
    size_t ini = open_message(w, 15, WRTC_RTCP_PSFB);
    put32(w, ssrc);
    put32(w, 0);
    put32(w, REMB_ID);
    put8(w, (uint8_t)n);
    put8(w, (uint8_t)((exp << 2) | (mant >> 16)));
    put16(w, (uint16_t)mant);
    for (int i = 0; i < n; i++) put32(w, ssrcs[i]);
    return do_close(w, ini, 0);
}

/* ---- TWCC: blocos como o libwebrtc (TransportFeedback::LastChunk) ---- */

#define CAP_TWO 7
#define CAP_UM   14
#define CAP_RUN  0x1FFF

typedef struct Last { uint8_t s[CAP_UM]; int n; int equal; int large; } Last;

static void last_clear(Last* u) { u->n = 0; u->equal = 1; u->large = 0; }

static int last_fits(const Last* u, uint8_t ds)
{
    if (u->n < CAP_TWO) return 1;
    if (u->n < CAP_UM && !u->large && ds != 2) return 1;
    if (u->n < CAP_RUN && u->equal && u->s[0] == ds) return 1;
    return 0;
}

static void last_put(Last* u, uint8_t ds)
{
    if (u->n < CAP_UM) u->s[u->n] = ds;
    u->equal = u->n == 0 ? 1 : (u->equal && ds == u->s[0]);
    u->large = u->large || ds == 2;
    u->n++;
}

static uint16_t last_run(const Last* u) { return (uint16_t)((u->s[0] << 13) | u->n); }

static uint16_t last_um_bit(const Last* u)
{
    uint16_t c = 0x8000;
    for (int i = 0; i < u->n; i++) c |= (uint16_t)(u->s[i] << (13 - i));
    return c;
}

static uint16_t last_two_bits(const Last* u, int k)
{
    uint16_t c = 0xC000;
    for (int i = 0; i < k; i++) c |= (uint16_t)(u->s[i] << (2 * (6 - i)));
    return c;
}

static uint16_t last_emit(Last* u)
{
    uint16_t c;
    if (u->equal) { c = last_run(u); last_clear(u); return c; }
    if (u->n == CAP_UM) { c = last_um_bit(u); last_clear(u); return c; }
    c = last_two_bits(u, CAP_TWO);                         /* 7 em dois bits; o resto continua */
    int rest = u->n - CAP_TWO;
    for (int i = 0; i < rest; i++) u->s[i] = u->s[CAP_TWO + i];
    u->n = rest;
    u->equal = 1;
    u->large = 0;
    for (int i = 0; i < rest; i++) { u->equal = u->equal && u->s[i] == u->s[0]; u->large = u->large || u->s[i] == 2; }
    return c;
}

static uint16_t last_final(const Last* u)
{
    if (u->equal) return last_run(u);
    if (u->n <= CAP_TWO) return last_two_bits(u, u->n);
    return last_um_bit(u);
}

int wrtc_rtcp_put_twcc(WrtcRtcpWriter* w, const WrtcTwcc* cab, const WrtcTwccPacket* v, int n)
{
    if (!w || !cab || n <= 0 || n > 0xFFFF || !v) return WRTC_ERROR_ARGUMENT;
    for (int i = 0; i < n; i++)
    {
        if (v[i].symbol > 2) return WRTC_ERROR_ARGUMENT;
        if (v[i].symbol == 1 && (v[i].delta < 0 || v[i].delta > 255)) return WRTC_ERROR_ARGUMENT;
    }
    size_t ini = open_message(w, 15, WRTC_RTCP_RTPFB);
    put32(w, cab->ssrc);
    put32(w, cab->ssrc_media);
    put16(w, cab->base_seq);
    put16(w, (uint16_t)n);
    put24(w, (uint32_t)cab->ref_time & 0xFFFFFF);
    put8(w, cab->fb_count);
    Last u;
    last_clear(&u);
    for (int i = 0; i < n; i++)
    {
        if (!last_fits(&u, v[i].symbol)) put16(w, last_emit(&u));
        last_put(&u, v[i].symbol);
    }
    if (u.n) put16(w, last_final(&u));
    for (int i = 0; i < n; i++)
    {
        if (v[i].symbol == 1) put8(w, (uint8_t)v[i].delta);
        else if (v[i].symbol == 2) put16(w, (uint16_t)v[i].delta);
    }
    return do_close(w, ini, 1);
}

int wrtc_rtcp_put_raw(WrtcRtcpWriter* w, const WrtcRtcpPacket* p)
{
    if (!w || !p || !p->bytes) return WRTC_ERROR_ARGUMENT;
    put(w, p->bytes, p->n);
    return w->error;
}

int wrtc_rtcp_rewrite(WrtcRtcpWriter* w, const WrtcRtcpPacket* p)
{
    if (!w || !p) return WRTC_ERROR_ARGUMENT;
    int has_extra = p->n_padding || p->n_extension;
    switch (p->type)
    {
        case WRTC_RTCP_SR:
            if (has_extra) break;
            return wrtc_rtcp_put_sr(w, p->ssrc, p->ntp, p->rtp_ts, p->packets, p->octets, p->blocks, p->n_blocks);
        case WRTC_RTCP_RR:
            if (has_extra) break;
            return wrtc_rtcp_put_rr(w, p->ssrc, p->blocks, p->n_blocks);
        case WRTC_RTCP_SDES:
            if (has_extra) break;
            return wrtc_rtcp_put_sdes(w, p->chunks, p->n_chunks);
        case WRTC_RTCP_BYE:
            if (has_extra) break;
            return wrtc_rtcp_put_bye(w, p->bye, p->n_bye, (const char*)p->reason, p->n_reason);
        case WRTC_RTCP_RTPFB:
            if (p->fmt == 1 && !p->n_padding)
            {
                uint16_t seqs[512];
                int k = wrtc_rtcp_nack(p, seqs, 512);
                if (k > 0) return wrtc_rtcp_put_nack(w, p->ssrc, p->ssrc_media, seqs, k);
            }
            if (p->fmt == 15)
            {
                WrtcTwcc cab;
                int total = wrtc_rtcp_twcc(p, &cab, NULL, 0);
                WrtcTwccPacket* v = total > 0 ? (WrtcTwccPacket*)wrtc_alloc(sizeof(WrtcTwccPacket) * (size_t)total) : NULL;
                int r = WRTC_ERROR_MEMORY;
                if (v && wrtc_rtcp_twcc(p, &cab, v, total) == total) r = wrtc_rtcp_put_twcc(w, &cab, v, total);
                wrtc_free(v);
                if (r != WRTC_ERROR_MEMORY) return r;
            }
            break;
        case WRTC_RTCP_PSFB:
            if (p->n_padding) break;
            if (p->fmt == 1) return wrtc_rtcp_put_pli(w, p->ssrc, p->ssrc_media);
            if (p->fmt == 4 && p->ssrc_media == 0)
            {
                WrtcRtcpFir v[64];
                int k = wrtc_rtcp_fir(p, v, 64);
                if (k > 0) return wrtc_rtcp_put_fir(w, p->ssrc, v, k);
            }
            if (p->fmt == 15 && p->n_fci >= 8 && wrtc_be32(p->fci) == REMB_ID && p->ssrc_media == 0)
            {
                uint32_t ssrcs[255];
                uint64_t bps = 0;
                int k = wrtc_rtcp_remb(p, &bps, ssrcs, 255);
                if (k >= 0) return wrtc_rtcp_put_remb(w, p->ssrc, bps, ssrcs, k);
            }
            break;
        default:
            break;
    }
    return wrtc_rtcp_put_raw(w, p);
}
