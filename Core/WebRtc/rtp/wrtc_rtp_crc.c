//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (rtp): verificacao de integridade sem chave por CRC32c (sessao direta,
//  modo "verificado"). Ver wrtc_rtp_crc.h.

#include "rtp/wrtc_rtp_crc.h"
#include "rtp/wrtc_rtp.h"
#include "base/wrtc_crc.h"
#include "base/wrtc_bytes.h"
#include <string.h>

#define APP_PT    204
#define APP_TAM   16                      /* cabecalho 4 + SSRC 4 + nome 4 + CRC 4 */

/* Posicao do elemento 'id' de 4 bytes (offset dos dados no pacote) ou -1. */
static long find(const WrtcRtp* r, const uint8_t* p, uint8_t id)
{
    const WrtcRtpExt* e = wrtc_rtp_ext(r, id);
    if (!e || e->n != 4) return -1;
    return (long)(e->data - p);
}

static void write_crc(uint8_t* p, size_t n, size_t pos)
{
    memset(p + pos, 0, 4);
    wrtc_put_be32(p + pos, wrtc_crc32c(0, p, n));
}

int wrtc_rtp_crc_put(uint8_t* p, size_t n, size_t cap, uint8_t id)
{
    WrtcRtp r;
    if (!p || !id) return WRTC_ERROR_ARGUMENT;
    int lr = wrtc_rtp_read(&r, p, n);
    if (lr != WRTC_OK) return lr;
    long pos = find(&r, p, id);
    if (pos >= 0) { write_crc(p, n, (size_t)pos); return (int)n; }   /* espaco ja reservado por quem escreveu */
    size_t hx = 12 + 4 * (size_t)r.n_csrc;                    /* onde fica (ou ficara) o bloco de extensao */
    if (!r.profile_ext)
    {
        if (id > 14) return WRTC_ERROR_ARGUMENT;
        if (n + 12 > cap) return WRTC_ERROR_SHORT;
        memmove(p + hx + 12, p + hx, n - hx);
        uint8_t* b = p + hx;
        wrtc_put_be16(b, WRTC_RTP_ONE_BYTE);
        wrtc_put_be16(b + 2, 2);
        b[4] = (uint8_t)((id << 4) | 3);
        memset(b + 5, 0, 7);
        p[0] |= 0x10;
        n += 12;
        write_crc(p, n, hx + 5);
        return (int)n;
    }
    int um = r.profile_ext == WRTC_RTP_ONE_BYTE;
    if (!um && (r.profile_ext & 0xFFF0) != WRTC_RTP_TWO_BYTES) return WRTC_ERROR_SUPPORT;
    if (um && id > 14) return WRTC_ERROR_ARGUMENT;
    size_t data = hx + 4;                                    /* inicio dos elementos */
    size_t used = 0;
    if (r.n_ext)
    {
        const WrtcRtpExt* u = &r.ext[r.n_ext - 1];
        used = (size_t)(u->data - p) + u->n - data;
    }
    size_t block = r.n_ext_block;
    size_t elem = um ? 5 : 6;
    size_t fresh = (used + elem + 3) & ~(size_t)3;
    size_t grow = fresh > block ? fresh - block : 0;
    if (n + grow > cap) return WRTC_ERROR_SHORT;
    if (grow)
    {
        memmove(p + data + block + grow, p + data + block, n - (data + block));
        memset(p + data + block, 0, grow);
        wrtc_put_be16(p + hx + 2, (uint16_t)((block + grow) / 4));
        n += grow;
    }
    uint8_t* e = p + data + used;
    size_t pos_crc;
    if (um) { e[0] = (uint8_t)((id << 4) | 3); pos_crc = data + used + 1; }
    else { e[0] = id; e[1] = 4; pos_crc = data + used + 2; }
    memset(p + data + used + elem, 0, (block + grow) - (used + elem));   /* resto do bloco: preenchimento */
    write_crc(p, n, pos_crc);
    return (int)n;
}

int wrtc_rtp_crc_check(uint8_t* p, size_t n, uint8_t id)
{
    WrtcRtp r;
    if (!p || !id) return WRTC_ERROR_ARGUMENT;
    int lr = wrtc_rtp_read(&r, p, n);
    if (lr != WRTC_OK) return lr;
    long pos = find(&r, p, id);
    if (pos < 0) return WRTC_ERROR_FORMAT;                    /* sem o CRC: nao da para conferir */
    uint32_t came = wrtc_be32(p + pos);
    memset(p + pos, 0, 4);
    uint32_t computed = wrtc_crc32c(0, p, n);
    wrtc_put_be32(p + pos, came);
    return computed == came ? WRTC_OK : WRTC_ERROR_CRYPTO;
}

int wrtc_rtcp_crc_put(uint8_t* p, size_t n, size_t cap)
{
    if (!p) return WRTC_ERROR_ARGUMENT;
    if (n < 8 || (p[0] >> 6) != 2) return WRTC_ERROR_FORMAT;
    if (n + APP_TAM > cap) return WRTC_ERROR_SHORT;
    uint8_t* a = p + n;
    a[0] = 0x80;                                              /* V=2, P=0, subtipo 0 */
    a[1] = APP_PT;
    wrtc_put_be16(a + 2, (uint16_t)(APP_TAM / 4 - 1));
    memcpy(a + 4, p + 4, 4);                                  /* SSRC do primeiro pacote do composto */
    memcpy(a + 8, "WCRC", 4);
    wrtc_put_be32(a + 12, wrtc_crc32c(0, p, n + APP_TAM - 4));
    return (int)(n + APP_TAM);
}

int wrtc_rtcp_crc_check(const uint8_t* p, size_t n)
{
    if (!p) return WRTC_ERROR_ARGUMENT;
    if (n < 8 + APP_TAM) return WRTC_ERROR_FORMAT;
    const uint8_t* a = p + n - APP_TAM;
    if ((a[0] >> 6) != 2 || a[1] != APP_PT || wrtc_be16(a + 2) != (uint16_t)(APP_TAM / 4 - 1) || memcmp(a + 8, "WCRC", 4) != 0) return WRTC_ERROR_FORMAT;
    if (wrtc_crc32c(0, p, n - 4) != wrtc_be32(a + 12)) return WRTC_ERROR_CRYPTO;
    return (int)(n - APP_TAM);
}
