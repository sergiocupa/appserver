//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): nucleo dos formatos de carga (ver wrtc_format.h): empacotador e
//  desempacotador comuns, audio (Opus e G.711: um quadro por pacote) e utilitarios de bitstream.

#include "media/formats/wrtc_fmt_internal.h"
#include "crypto/wrtc_crypto.h"
#include <string.h>

static WrtcCounter g_alive = WRTC_COUNTER("WrtcDepacketizer");

int wrtc_format_video(WrtcFormat f) { return f == WRTC_FMT_H264 || f == WRTC_FMT_H265 || f == WRTC_FMT_VP8 || f == WRTC_FMT_VP9 || f == WRTC_FMT_AV1; }
int wrtc_format_fragment(WrtcFormat f) { return wrtc_format_video(f) || f == WRTC_FMT_OBJECT; }
uint32_t wrtc_format_clock(WrtcFormat f) { return wrtc_format_fragment(f) ? 90000u : f == WRTC_FMT_G711 ? 8000u : 48000u; }

size_t wrtc_fmt_packets(size_t total, size_t cap) { return cap ? (total + cap - 1) / cap : 0; }

/* ================================================================== utilitarios */

int wrtc_leb128_read(const uint8_t* p, size_t n, uint64_t* v)
{
    uint64_t x = 0;
    for (size_t i = 0; i < n && i < 8; i++)
    {
        x |= (uint64_t)(p[i] & 0x7F) << (7 * i);
        if (!(p[i] & 0x80)) { if (v) *v = x; return (int)i + 1; }
    }
    return WRTC_ERROR_FORMAT;
}

int wrtc_leb128_write(uint64_t v, uint8_t* p, size_t cap)
{
    size_t i = 0;
    do
    {
        if (i == cap) return WRTC_ERROR_SHORT;
        uint8_t b = (uint8_t)(v & 0x7F);
        v >>= 7;
        p[i++] = (uint8_t)(b | (v ? 0x80 : 0));
    } while (v);
    return (int)i;
}

int wrtc_nal_units(const uint8_t* q, size_t n, int input, WrtcUnit* v, int max)
{
    int k = 0;
    if (!q) return WRTC_ERROR_ARGUMENT;
    if (input == WRTC_INPUT_SIZE)
    {
        for (size_t i = 0; i < n;)
        {
            if (i + 4 > n) return WRTC_ERROR_FORMAT;
            size_t t = ((size_t)q[i] << 24) | ((size_t)q[i + 1] << 16) | ((size_t)q[i + 2] << 8) | q[i + 3];
            if (!t || i + 4 + t > n) return WRTC_ERROR_FORMAT;
            if (k == max) return WRTC_ERROR_SUPPORT;
            v[k].pos = i + 4;
            v[k].n = t;
            v[k].skip = 0;
            k++;
            i += 4 + t;
        }
        return k;
    }
    /* Annex-B: cada NAL vai do fim de um 00 00 01 ate o proximo codigo de inicio; os zeros no fim
     * (o zero a mais do codigo de 4 bytes, trailing_zero_8bits) nao fazem parte do NAL */
    size_t i = 0, ini = 0;
    int inside = 0;
    while (i + 3 <= n)
    {
        if (q[i] == 0 && q[i + 1] == 0 && q[i + 2] == 1)
        {
            if (inside)
            {
                size_t end = i;
                while (end > ini && q[end - 1] == 0) end--;
                if (end > ini) { if (k == max) return WRTC_ERROR_SUPPORT; v[k].pos = ini; v[k].n = end - ini; v[k].skip = 0; k++; }
            }
            i += 3;
            ini = i;
            inside = 1;
            continue;
        }
        i++;
    }
    if (!inside) return WRTC_ERROR_FORMAT;                    /* sem codigo de inicio */
    size_t end = n;
    while (end > ini && q[end - 1] == 0) end--;
    if (end > ini) { if (k == max) return WRTC_ERROR_SUPPORT; v[k].pos = ini; v[k].n = end - ini; v[k].skip = 0; k++; }
    return k;
}

int wrtc_av1_obus(const uint8_t* q, size_t n, WrtcUnit* v, int max)
{
    int k = 0;
    if (!q) return WRTC_ERROR_ARGUMENT;
    for (size_t i = 0; i < n;)
    {
        uint8_t h = q[i];
        if (h & 0x80) return WRTC_ERROR_FORMAT;               /* bit proibido */
        size_t cab = (h & 0x04) ? 2 : 1;
        if (i + cab > n) return WRTC_ERROR_SHORT;
        size_t tam;
        int skip = 0;
        if (h & 0x02)
        {
            uint64_t t;
            int l = wrtc_leb128_read(q + i + cab, n - i - cab, &t);
            if (l < 0 || t > n) return WRTC_ERROR_FORMAT;
            cab += (size_t)l;
            tam = (size_t)t;
            skip = l;
        }
        else tam = n - i - cab;                               /* sem obu_size: vai ate o fim */
        if (i + cab + tam > n) return WRTC_ERROR_SHORT;
        if (k == max) return WRTC_ERROR_SUPPORT;
        v[k].pos = i;
        v[k].n = cab + tam;
        v[k].skip = (uint8_t)skip;
        k++;
        i += cab + tam;
    }
    return k;
}

typedef struct Bits { const uint8_t* p; size_t n, pos; } Bits;

static int bit(Bits* b)
{
    if (b->pos >= b->n * 8) return -1;
    int v = (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1;
    b->pos++;
    return v;
}

static long bits(Bits* b, int k)
{
    long v = 0;
    for (int i = 0; i < k; i++) { int x = bit(b); if (x < 0) return -1; v = (v << 1) | x; }
    return v;
}

int wrtc_vp9_header(const uint8_t* q, size_t n, int* key, uint16_t* width, uint16_t* height)
{
    Bits b = { q, n, 0 };
    if (!q || !n) return WRTC_ERROR_ARGUMENT;
    if (bits(&b, 2) != 2) return WRTC_ERROR_FORMAT;           /* frame_marker */
    long profile = bit(&b);
    profile |= (long)bit(&b) << 1;
    if (profile == 3 && bit(&b) != 0) return WRTC_ERROR_FORMAT;
    if (bit(&b) == 1) { if (key) *key = 0; return WRTC_OK; }   /* show_existing_frame */
    long type = bit(&b);
    if (type < 0) return WRTC_ERROR_SHORT;
    if (key) *key = type == 0;
    if (type != 0) return WRTC_OK;
    bits(&b, 2);                                              /* show_frame, error_resilient_mode */
    if (bits(&b, 24) != 0x498342) return WRTC_ERROR_FORMAT;   /* frame_sync_code */
    if (profile >= 2) bit(&b);                                 /* ten_or_twelve_bit */
    long cs = bits(&b, 3);
    if (cs != 7)
    {
        bit(&b);                                              /* color_range */
        if (profile == 1 || profile == 3) bits(&b, 3);
    }
    else if (profile == 1 || profile == 3) bit(&b);
    long l = bits(&b, 16), a = bits(&b, 16);
    if (l < 0 || a < 0) return WRTC_ERROR_SHORT;
    if (width) *width = (uint16_t)(l + 1);
    if (height) *height = (uint16_t)(a + 1);
    return WRTC_OK;
}

/* ================================================================== empacotador */

void wrtc_packetizer_init(WrtcPacketizer* e, WrtcFormat f, size_t payload_max)
{
    if (!e) return;
    memset(e, 0, sizeof *e);
    e->f = f;
    e->payload_max = payload_max;
    e->picture_id = (uint16_t)(wrtc_random_u32() & 0x7FFF);   /* RFC 7741 4.2: comeca em valor aleatorio */
}

int wrtc_packetizer_frame(WrtcPacketizer* e, const uint8_t* q, size_t n, int input)
{
    if (!e || !q || !n) return WRTC_ERROR_ARGUMENT;
    if (e->payload_max < 32) return WRTC_ERROR_ARGUMENT;
    e->q = q;
    e->n = n;
    e->key = 0;
    e->n_unid = 0;
    e->u = 0;
    e->inside = 0;
    e->remain = 0;
    e->packets = 0;
    e->pos = 0;
    e->split = 0;
    switch (e->f)
    {
        case WRTC_FMT_H264:
        case WRTC_FMT_H265: return wrtc_fmt_nal_frame(e, input);
        case WRTC_FMT_VP8:
        case WRTC_FMT_VP9:  return wrtc_fmt_vpx_frame(e);
        case WRTC_FMT_AV1:  return wrtc_fmt_av1_frame(e);
        case WRTC_FMT_OBJECT: return wrtc_fmt_obj_frame(e);
        case WRTC_FMT_OPUS:
        case WRTC_FMT_G711: return n <= e->payload_max ? WRTC_OK : WRTC_ERROR_SUPPORT;   /* audio nao fragmenta */
        default:            return WRTC_ERROR_SUPPORT;
    }
}

int wrtc_packetizer_next(WrtcPacketizer* e, uint8_t* c, size_t cap, int* last)
{
    int u = 0;
    if (!e || !c) return WRTC_ERROR_ARGUMENT;
    if (!last) last = &u;
    *last = 0;
    if (!e->q) return 0;
    int r;
    switch (e->f)
    {
        case WRTC_FMT_H264:
        case WRTC_FMT_H265: r = wrtc_fmt_nal_next(e, c, cap, last); break;
        case WRTC_FMT_VP8:
        case WRTC_FMT_VP9:  r = wrtc_fmt_vpx_next(e, c, cap, last); break;
        case WRTC_FMT_AV1:  r = wrtc_fmt_av1_next(e, c, cap, last); break;
        case WRTC_FMT_OBJECT: r = wrtc_fmt_obj_next(e, c, cap, last); break;
        default:
            if (e->pos) return 0;
            if (e->n > cap) return WRTC_ERROR_SHORT;
            memcpy(c, e->q, e->n);
            e->pos = e->n;
            *last = 1;
            r = (int)e->n;
            break;
    }
    if (r > 0) e->packets++;
    if (r > 0 && (size_t)r > e->payload_max) return WRTC_ERROR;  /* nunca: seria defeito do empacotador */
    return r;
}

int wrtc_packetizer_is_keyframe(const WrtcPacketizer* e) { return e ? e->key : 0; }

/* ================================================================== desempacotador */

WrtcDepacketizer* wrtc_depacketizer_create(WrtcFormat f, size_t limit)
{
    if (f < WRTC_FMT_H264 || f > WRTC_FMT_OBJECT) return NULL;
    WrtcDepacketizer* d = (WrtcDepacketizer*)wrtc_alloc_zero(sizeof(*d));
    if (!d) return NULL;
    wrtc_counter_add(&g_alive);
    d->f = f;
    d->limit = limit ? limit : 4u * 1024 * 1024;
    d->wait_key = wrtc_format_video(f);                  /* video so comeca num quadro-chave */
    return d;
}

void wrtc_depacketizer_destroy(WrtcDepacketizer* d)
{
    if (!d) return;
    if (d->buf) wrtc_free(d->buf);
    if (d->obu) wrtc_free(d->obu);
    wrtc_free(d);
    wrtc_counter_remove(&g_alive);
}

static int grow(uint8_t** b, size_t* cap, size_t needed, size_t limit)
{
    if (needed <= *cap) return WRTC_OK;
    if (needed > limit) return WRTC_ERROR_SUPPORT;
    size_t fresh = *cap ? *cap : 16384;
    while (fresh < needed) fresh *= 2;
    if (fresh > limit) fresh = limit;
    uint8_t* n = (uint8_t*)wrtc_alloc(fresh);
    if (!n) return WRTC_ERROR_MEMORY;
    if (*b) { memcpy(n, *b, *cap); wrtc_free(*b); }
    *b = n;
    *cap = fresh;
    return WRTC_OK;
}

int wrtc_fmt_append(WrtcDepacketizer* d, const void* p, size_t n)
{
    int r = grow(&d->buf, &d->cap, d->n + n, d->limit);
    if (r != WRTC_OK) return r;
    memcpy(d->buf + d->n, p, n);
    d->n += n;
    return WRTC_OK;
}

int wrtc_fmt_append_obu(WrtcDepacketizer* d, const void* p, size_t n)
{
    int r = grow(&d->obu, &d->cap_obu, d->n_obu + n, d->limit);
    if (r != WRTC_OK) return r;
    memcpy(d->obu + d->n_obu, p, n);
    d->n_obu += n;
    return WRTC_OK;
}

/* A carga prova que comeca um quadro? VP8 S com particao 0, VP9 B, AV1 Z = 0 com N, H.264/H.265
 * com AUD ou conjunto de parametros na frente (STAP-A/AP: a primeira NAL agregada). */
static int proof_start(WrtcFormat f, const uint8_t* c, size_t n)
{
    int t;
    switch (f)
    {
        case WRTC_FMT_VP8: return (c[0] & 0x10) && (c[0] & 7) == 0;
        case WRTC_FMT_VP9: return (c[0] & 0x08) != 0;
        case WRTC_FMT_AV1: return !(c[0] & 0x80) && (c[0] & 0x08);
        case WRTC_FMT_H264:
            t = c[0] & 0x1F;
            if (t == 24) t = n >= 4 ? c[3] & 0x1F : 0;
            return t == 9 || t == 7;
        case WRTC_FMT_H265:
            t = (c[0] >> 1) & 0x3F;
            if (t == 48) t = n >= 5 ? (c[4] >> 1) & 0x3F : 0;
            return t == 35 || t == 32 || t == 33;
        case WRTC_FMT_OBJECT: return wrtc_fmt_obj_start(c, n);
        default: return 1;
    }
}

static void begin(WrtcDepacketizer* d, uint32_t ts)
{
    d->assembling = 1;
    d->ts = ts;
    d->n = 0;
    d->n_obu = 0;
    d->broken = 0;
    d->key = 0;
    d->is_open = 0;
}

/* Fecha o quadro em montagem: 1 se ha quadro para entregar. */
static int do_close(WrtcDepacketizer* d, WrtcFrame* q)
{
    int video = wrtc_format_video(d->f);
    d->assembling = 0;
    if (d->is_open) d->broken = 1;                           /* fragmento sem o fim */
    if (wrtc_format_fragment(d->f) && !d->start_ok) d->broken = 1;   /* pode faltar o comeco (perdido antes do 1o pacote) */
    if (d->broken || !d->n)
    {
        if (d->broken) { d->ct.broken_count++; if (video) { d->wait_key = 1; d->request = 1; } }
        return 0;
    }
    if (video && d->wait_key && !d->key) { d->ct.held++; d->request = 1; return 0; }
    if (d->key) d->wait_key = 0;
    q->data = d->buf;
    q->n = d->n;
    q->ts = d->ts;
    q->key = d->key;
    d->ct.frames++;
    if (d->key) d->ct.keys++;
    return 1;
}

int wrtc_depacketizer_put(WrtcDepacketizer* d, uint16_t seq, uint32_t ts, int marker, const uint8_t* c, size_t n, WrtcFrame* q)
{
    WrtcFrame local;
    if (!q) q = &local;
    memset(q, 0, sizeof *q);
    if (!d || (!c && n)) return WRTC_ERROR_ARGUMENT;
    int video = wrtc_format_video(d->f), fragment = wrtc_format_fragment(d->f);
    d->ct.packets++;
    if (d->has_seq && (int16_t)(seq - d->next_seq) < 0) { d->ct.late_count++; return 0; }   /* repetido ou atrasado */
    int continuous = d->has_seq && seq == d->next_seq;
    if (d->has_seq && seq != d->next_seq)
    {
        d->ct.losses += (uint16_t)(seq - d->next_seq);
        if (d->assembling) d->broken = 1;
        if (video) { d->wait_key = 1; d->request = 1; }     /* o que vem depois depende do que se perdeu */
    }
    d->has_seq = 1;
    d->next_seq = (uint16_t)(seq + 1);
    if (!n) return 0;                                         /* so padding (sonda de banda): ocupa a sequencia e nao muda o quadro */

    int ready = 0, ts_changed = 0;
    /* o anterior nunca terminou: outro timestamp, ou (objeto) o primeiro pedaco de outro objeto */
    if (d->assembling && (ts != d->ts || (d->f == WRTC_FMT_OBJECT && wrtc_fmt_obj_start(c, n))))
    {
        d->broken = 1;                                      /* o quadro anterior nunca terminou */
        do_close(d, q);
        ts_changed = 1;
    }
    if (!d->assembling)
    {
        begin(d, ts);
        /* o quadro so e confiavel se o pacote anterior (sem lacuna) era de outro quadro: fechou com
         * o marcador ou tinha outro timestamp; ou se a carga prova o comeco */
        d->start_ok = d->f == WRTC_FMT_OBJECT ? wrtc_fmt_obj_start(c, n)
                        : !video || (continuous && (d->last_marker || ts_changed)) || proof_start(d->f, c, n);
    }
    int error = WRTC_OK;
    if (!d->broken)
    {
        switch (d->f)
        {
            case WRTC_FMT_H264: error = wrtc_fmt_nal_depacketizer(d, c, n, 0); break;
            case WRTC_FMT_H265: error = wrtc_fmt_nal_depacketizer(d, c, n, 1); break;
            case WRTC_FMT_VP8:  error = wrtc_fmt_vp8_depacketizer(d, c, n); break;
            case WRTC_FMT_VP9:  error = wrtc_fmt_vp9_depacketizer(d, c, n); break;
            case WRTC_FMT_AV1:  error = wrtc_fmt_av1_depacketizer(d, c, n, marker); break;
            case WRTC_FMT_OBJECT: error = wrtc_fmt_obj_depacketizer(d, c, n); break;
            default:            error = wrtc_fmt_append(d, c, n); break;
        }
        if (error != WRTC_OK) { d->broken = 1; d->ct.malformed++; }
    }
    d->last_marker = marker;
    if (marker || !fragment) ready = do_close(d, q);         /* audio: cada pacote e um quadro */
    return error != WRTC_OK ? error : ready;
}

int wrtc_depacketizer_request_keyframe(WrtcDepacketizer* d)
{
    if (!d || !d->request) return 0;
    d->request = 0;
    d->ct.key_requests++;
    return 1;
}

const WrtcDepacketizerCounters* wrtc_depacketizer_counters(const WrtcDepacketizer* d) { return d ? &d->ct : NULL; }
