//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (rtp): pacote RTP (ver wrtc_rtp.h).

#include "rtp/wrtc_rtp.h"
#include "base/wrtc_bytes.h"
#include <string.h>

int wrtc_rtp_looks_like(const uint8_t* d, size_t n) { return d && n >= 12 && (d[0] >> 6) == 2; }

int wrtc_rtp_e_rtcp(const uint8_t* d, size_t n)
{
    return d && n >= 4 && (d[0] >> 6) == 2 && d[1] >= 192 && d[1] <= 223;
}

/* Elementos da extensao (RFC 8285 4.2 e 4.3). */
static int le_elements(WrtcRtp* p)
{
    const uint8_t* b = p->ext_block;
    size_t n = p->n_ext_block, i = 0;
    int um = p->profile_ext == WRTC_RTP_ONE_BYTE;
    if (!um && (p->profile_ext & 0xFFF0) != WRTC_RTP_TWO_BYTES) return WRTC_OK;     /* perfil desconhecido: so cru */
    while (i < n)
    {
        uint8_t id, len;
        if (um)
        {
            /* ID 0 e preenchimento, nunca identificador (RFC 8285 4.2): pula o byte qualquer que
             * seja o L, como o libwebrtc */
            if ((b[i] >> 4) == 0) { i++; continue; }
            id = b[i] >> 4;
            if (id == 15) break;                                  /* reservado: para de ler (8285 4.2) */
            len = (uint8_t)((b[i] & 0x0F) + 1);
            i++;
        }
        else
        {
            if (b[i] == 0) { i++; continue; }
            if (i + 1 >= n) return WRTC_ERROR_FORMAT;
            id = b[i];
            len = b[i + 1];
            i += 2;
        }
        if (i + len > n) return WRTC_ERROR_FORMAT;
        if (p->n_ext == WRTC_RTP_MAX_EXT) return WRTC_ERROR_SUPPORT;
        p->ext[p->n_ext].id = id;
        p->ext[p->n_ext].n = len;
        p->ext[p->n_ext].data = b + i;
        p->n_ext++;
        i += len;
    }
    return WRTC_OK;
}

int wrtc_rtp_read(WrtcRtp* p, const uint8_t* d, size_t n)
{
    if (!p || !d) return WRTC_ERROR_ARGUMENT;
    memset(p, 0, sizeof *p);
    if (n < 12) return WRTC_ERROR_SHORT;
    if ((d[0] >> 6) != 2) return WRTC_ERROR_FORMAT;
    int has_p = (d[0] >> 5) & 1, has_x = (d[0] >> 4) & 1;
    p->n_csrc = d[0] & 0x0F;
    p->marker = d[1] >> 7;
    p->pt = d[1] & 0x7F;
    p->seq = wrtc_be16(d + 2);
    p->ts = wrtc_be32(d + 4);
    p->ssrc = wrtc_be32(d + 8);
    size_t h = 12 + 4 * (size_t)p->n_csrc;
    if (h > n) return WRTC_ERROR_SHORT;
    for (int i = 0; i < p->n_csrc; i++) p->csrc[i] = wrtc_be32(d + 12 + 4 * i);
    if (has_x)
    {
        if (h + 4 > n) return WRTC_ERROR_SHORT;
        p->profile_ext = wrtc_be16(d + h);
        size_t words = wrtc_be16(d + h + 2);
        if (h + 4 + 4 * words > n) return WRTC_ERROR_SHORT;
        p->ext_block = d + h + 4;
        p->n_ext_block = 4 * words;
        h += 4 + 4 * words;
        if (!p->profile_ext) return WRTC_ERROR_FORMAT;          /* perfil 0 reservado para "sem extensao" aqui */
        int r = le_elements(p);
        if (r != WRTC_OK) return r;
    }
    size_t end = n;
    if (has_p)
    {
        uint8_t c = d[n - 1];
        if (c == 0 || c > n - h) return WRTC_ERROR_FORMAT;      /* contagem zero ou maior que a carga */
        p->n_padding = c;
        p->padding = d + n - c;
        end = n - c;
    }
    p->payload = d + h;
    p->n_payload = end - h;
    return WRTC_OK;
}

const WrtcRtpExt* wrtc_rtp_ext(const WrtcRtp* p, uint8_t id)
{
    if (!p) return NULL;
    for (int i = 0; i < p->n_ext; i++) if (p->ext[i].id == id) return &p->ext[i];
    return NULL;
}

int wrtc_rtp_put_ext(WrtcRtp* p, uint8_t id, const void* data, uint8_t n)
{
    if (!p || !id || (n && !data)) return WRTC_ERROR_ARGUMENT;
    if (p->n_ext == WRTC_RTP_MAX_EXT) return WRTC_ERROR_SUPPORT;
    p->ext[p->n_ext].id = id;
    p->ext[p->n_ext].n = n;
    p->ext[p->n_ext].data = (const uint8_t*)data;
    p->n_ext++;
    return WRTC_OK;
}

int wrtc_rtp_ext_value(const WrtcRtp* p, uint8_t id, uint32_t* v)
{
    const WrtcRtpExt* e = wrtc_rtp_ext(p, id);
    if (!e || !v || e->n < 1 || e->n > 4) return WRTC_ERROR_FORMAT;
    uint32_t x = 0;
    for (int i = 0; i < e->n; i++) x = (x << 8) | e->data[i];
    *v = x;
    return WRTC_OK;
}

/* Perfil que a escrita usa: o lido; ou, montando do zero, 1 byte se couber, senao 2 bytes. */
static uint16_t profile_writer(const WrtcRtp* p)
{
    if (p->profile_ext) return p->profile_ext;
    if (!p->n_ext) return 0;
    for (int i = 0; i < p->n_ext; i++)
        if (p->ext[i].id < 1 || p->ext[i].id > 14 || p->ext[i].n < 1 || p->ext[i].n > 16) return WRTC_RTP_TWO_BYTES;
    return WRTC_RTP_ONE_BYTE;
}

static size_t size_ext(const WrtcRtp* p, uint16_t profile)
{
    if (!profile) return 0;
    size_t n = 0;
    if (profile == WRTC_RTP_ONE_BYTE) for (int i = 0; i < p->n_ext; i++) n += 1 + p->ext[i].n;
    else if ((profile & 0xFFF0) == WRTC_RTP_TWO_BYTES) for (int i = 0; i < p->n_ext; i++) n += 2 + p->ext[i].n;
    else n = p->n_ext_block;
    return 4 + ((n + 3) & ~(size_t)3);
}

int wrtc_rtp_header_size(const WrtcRtp* p)
{
    if (!p || p->n_csrc > WRTC_RTP_MAX_CSRC) return WRTC_ERROR_ARGUMENT;
    return (int)(12 + 4 * (size_t)p->n_csrc + size_ext(p, profile_writer(p)));
}

int wrtc_rtp_write(const WrtcRtp* p, uint8_t* buf, size_t cap)
{
    if (!p || !buf || p->n_csrc > WRTC_RTP_MAX_CSRC || (p->n_payload && !p->payload)) return WRTC_ERROR_ARGUMENT;
    uint16_t profile = profile_writer(p);
    size_t ext = size_ext(p, profile);
    size_t h = 12 + 4 * (size_t)p->n_csrc + ext;
    size_t total = h + p->n_payload + p->n_padding;
    if (total > cap) return WRTC_ERROR_SHORT;
    if (profile == WRTC_RTP_ONE_BYTE)
        for (int i = 0; i < p->n_ext; i++)
            if (p->ext[i].id < 1 || p->ext[i].id > 14 || p->ext[i].n < 1 || p->ext[i].n > 16) return WRTC_ERROR_ARGUMENT;
    if (p->payload && p->n_payload) memmove(buf + h, p->payload, p->n_payload);   /* a carga pode estar no proprio buffer */
    buf[0] = (uint8_t)(0x80 | (p->n_padding ? 0x20 : 0) | (profile ? 0x10 : 0) | p->n_csrc);
    buf[1] = (uint8_t)((p->marker ? 0x80 : 0) | (p->pt & 0x7F));
    wrtc_put_be16(buf + 2, p->seq);
    wrtc_put_be32(buf + 4, p->ts);
    wrtc_put_be32(buf + 8, p->ssrc);
    size_t o = 12;
    for (int i = 0; i < p->n_csrc; i++, o += 4) wrtc_put_be32(buf + o, p->csrc[i]);
    if (profile)
    {
        wrtc_put_be16(buf + o, profile);
        wrtc_put_be16(buf + o + 2, (uint16_t)((ext - 4) / 4));
        size_t e = o + 4;
        if (profile == WRTC_RTP_ONE_BYTE || (profile & 0xFFF0) == WRTC_RTP_TWO_BYTES)
        {
            for (int i = 0; i < p->n_ext; i++)
            {
                if (profile == WRTC_RTP_ONE_BYTE) buf[e++] = (uint8_t)((p->ext[i].id << 4) | (p->ext[i].n - 1));
                else { buf[e++] = p->ext[i].id; buf[e++] = p->ext[i].n; }
                if (p->ext[i].n) memcpy(buf + e, p->ext[i].data, p->ext[i].n);   /* a de 2 bytes pode ter 0 */
                e += p->ext[i].n;
            }
        }
        else if (p->n_ext_block)
        {
            memcpy(buf + e, p->ext_block, p->n_ext_block);
            e += p->n_ext_block;
        }
        memset(buf + e, 0, o + ext - e);                       /* preenchimento do bloco ate 4 bytes */
        o += ext;
    }
    o += p->n_payload;
    if (p->n_padding)
    {
        if (p->padding) memmove(buf + o, p->padding, p->n_padding);
        else { memset(buf + o, 0, p->n_padding); buf[o + p->n_padding - 1] = p->n_padding; }
        o += p->n_padding;
    }
    return (int)o;
}
