//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Amostras dos testes: video (test/data/media/, generate_samples.py) e comparacao de quadros,
//  capturas do Chrome (test/data/rtp/) e o Opus real tirado delas. Usadas pelos grupos Midia
//  (2.8), Fluxo (2.9) e Integracao (3.2).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "test_samples.h"
#include "test_util.h"
#include "rtp/wrtc_rtp.h"
#include "sdp/wrtc_sdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_UN WRTC_PACKETIZER_MAX_UNITS

static const uint8_t START4[4] = { 0, 0, 0, 1 };

const char* file_sample(WrtcFormat f)
{
    switch (f)
    {
        case WRTC_FMT_H264: return "media/h264.264";
        case WRTC_FMT_H265: return "media/h265.265";
        case WRTC_FMT_VP8:  return "media/vp8.ivf";
        case WRTC_FMT_VP9:  return "media/vp9.ivf";
        default:            return "media/av1.ivf";
    }
}

void sample_free(Sample* a)
{
    if (!a) return;
    free(a->bruto);
    free(a);
}

/* Annex-B: cada quadro comeca no seu AUD (H.264 tipo 9, H.265 tipo 35), com o codigo de inicio. */
static int divide_aud(Sample* a, int h265)
{
    const uint8_t* b = (const uint8_t*)a->bruto;
    size_t start[SAMPLE_MAX_FRAMES + 1];
    int k = 0;
    for (size_t i = 0; i + 3 < a->n; i++)
    {
        if (b[i] || b[i + 1] || b[i + 2] != 1) continue;
        int type = h265 ? (b[i + 3] >> 1) & 0x3F : b[i + 3] & 0x1F;
        if (type == (h265 ? 35 : 9))
        {
            if (k == SAMPLE_MAX_FRAMES) return 0;
            start[k++] = (i > 0 && b[i - 1] == 0) ? i - 1 : i;
        }
        i += 2;
    }
    start[k] = a->n;
    for (int j = 0; j < k; j++) { a->q[j] = b + start[j]; a->tq[j] = start[j + 1] - start[j]; }
    a->nq = k;
    return k > 0;
}

static int divide_ivf(Sample* a)
{
    const uint8_t* b = (const uint8_t*)a->bruto;
    if (a->n < 32 || memcmp(b, "DKIF", 4) != 0) return 0;
    size_t i = (size_t)b[6] | ((size_t)b[7] << 8);
    a->nq = 0;
    while (i + 12 <= a->n && a->nq < SAMPLE_MAX_FRAMES)
    {
        size_t t = (size_t)b[i] | ((size_t)b[i + 1] << 8) | ((size_t)b[i + 2] << 16) | ((size_t)b[i + 3] << 24);
        if (i + 12 + t > a->n) return 0;
        a->q[a->nq] = b + i + 12;
        a->tq[a->nq++] = t;
        i += 12 + t;
    }
    return a->nq > 0;
}

Sample* sample_read(WrtcFormat f)
{
    Sample* a = (Sample*)calloc(1, sizeof *a);
    if (!a) return NULL;
    a->bruto = wrtc_test_read_data(file_sample(f), &a->n);
    int ok = a->bruto && ((f == WRTC_FMT_H264 || f == WRTC_FMT_H265) ? divide_aud(a, f == WRTC_FMT_H265) : divide_ivf(a));
    if (!ok) { sample_free(a); return NULL; }
    return a;
}

/* AUD ou SEI (o que vai no primeiro pacote do quadro-chave junto com os parametros e nao e
 * repetido na copia deles) */
static int aud_ou_sei(const uint8_t* nal, int h265)
{
    int t = h265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F;
    return h265 ? t == 35 || t == 39 || t == 40 : t == 6 || t == 9;
}

static int slice(const uint8_t* nal, int h265) { int t = h265 ? (nal[0] >> 1) & 0x3F : nal[0] & 0x1F; return h265 ? t <= 31 : t >= 1 && t <= 5; }

/* As NALs de 'a' (menos as puladas) sao as de 'b', na ordem, byte a byte. pula_antes: pula AUD e
 * SEI de 'a' antes da primeira fatia. */
static int compare_nals(const uint8_t* a, const WrtcUnit* ua, int ka, const uint8_t* b, const WrtcUnit* ub, int kb, int h265, int skip_before,
                        char* reason, size_t cap)
{
    int j = 0, before = 1;
    for (int i = 0; i < ka; i++)
    {
        if (slice(a + ua[i].pos, h265)) before = 0;
        if (skip_before && before && aud_ou_sei(a + ua[i].pos, h265)) continue;
        if (j >= kb) { snprintf(reason, cap, "%d NALs in the input, %d in the output", ka, kb); return 0; }
        if (ua[i].n != ub[j].n || memcmp(a + ua[i].pos, b + ub[j].pos, ua[i].n) != 0)
        { snprintf(reason, cap, "NAL %d differs (%zu and %zu bytes)", i, ua[i].n, ub[j].n); return 0; }
        if (ub[j].pos < 4 || memcmp(b + ub[j].pos - 4, START4, 4) != 0)
        { snprintf(reason, cap, "output NAL %d without the 4-byte start code", j); return 0; }
        j++;
    }
    if (j != kb) { snprintf(reason, cap, "%d NALs in the input, %d in the output", ka, kb); return 0; }
    return 1;
}

long long g_frames_by_copy;

static int same_nals(const uint8_t* a, size_t na, const uint8_t* b, size_t nb, int h265, char* reason, size_t cap)
{
    WrtcUnit ua[MAX_UN], ub[MAX_UN];
    int ka = wrtc_nal_units(a, na, WRTC_INPUT_ANNEX_B, ua, MAX_UN);
    int kb = wrtc_nal_units(b, nb, WRTC_INPUT_ANNEX_B, ub, MAX_UN);
    if (ka <= 0 || kb <= 0) { snprintf(reason, cap, "%d NALs in the input, %d in the output", ka, kb); return 0; }
    if (compare_nals(a, ua, ka, b, ub, kb, h265, 0, reason, cap)) return 1;
    /* quadro-chave montado a partir da copia dos parametros (o primeiro pacote, com AUD/SEI, se
     * perdeu; wrtc_fmt_nal.c): tudo igual menos o AUD e o SEI da frente. So esse caso */
    char m2[96];
    if (compare_nals(a, ua, ka, b, ub, kb, h265, 1, m2, sizeof m2)) { g_frames_by_copy++; return 1; }
    return 0;
}

static int type_obu(uint8_t h) { return (h >> 3) & 0x0F; }

/* Os OBUs de 'a' (menos delimitador e lista de tiles) estao em 'b' com obu_size, depois do delimitador. */
static int same_obus(const uint8_t* a, size_t na, const uint8_t* b, size_t nb, char* reason, size_t cap)
{
    WrtcUnit ua[MAX_UN], ub[MAX_UN];
    int ka = wrtc_av1_obus(a, na, ua, MAX_UN), kb = wrtc_av1_obus(b, nb, ub, MAX_UN);
    if (ka <= 0 || kb <= 0) { snprintf(reason, cap, "OBUs: %d in the input, %d in the output", ka, kb); return 0; }
    if (type_obu(b[0]) != 2 || ub[0].n != 2 || b[0] != 0x12) { snprintf(reason, cap, "the output does not start with the temporal delimiter"); return 0; }
    int j = 1;
    for (int i = 0; i < ka; i++)
    {
        const uint8_t* oa = a + ua[i].pos;
        int t = type_obu(oa[0]);
        if (t == 2 || t == 8) continue;
        if (j >= kb) { snprintf(reason, cap, "OBUs missing in the output (%d)", kb); return 0; }
        const uint8_t* ob = b + ub[j].pos;
        size_t nc = (oa[0] & 0x04) ? 2 : 1;
        if (!(ob[0] & 0x02)) { snprintf(reason, cap, "output OBU %d without obu_size", j); return 0; }
        if ((uint8_t)(oa[0] | 0x02) != ob[0] || (nc == 2 && oa[1] != ob[1])) { snprintf(reason, cap, "header of OBU %d differs", j); return 0; }
        size_t ca = ua[i].n - nc - ua[i].skip, cb = ub[j].n - nc - ub[j].skip;
        if (ca != cb || memcmp(oa + nc + ua[i].skip, ob + nc + ub[j].skip, ca) != 0)
        { snprintf(reason, cap, "body of OBU %d differs (%zu and %zu bytes)", j, ca, cb); return 0; }
        j++;
    }
    if (j != kb) { snprintf(reason, cap, "extra OBUs in the output (%d of %d)", kb - j, kb); return 0; }
    return 1;
}

int same_frame(WrtcFormat f, const uint8_t* a, size_t na, const uint8_t* b, size_t nb, char* reason, size_t cap)
{
    if (f == WRTC_FMT_H264 || f == WRTC_FMT_H265) return same_nals(a, na, b, nb, f == WRTC_FMT_H265, reason, cap);
    if (f == WRTC_FMT_AV1) return same_obus(a, na, b, nb, reason, cap);
    if (na != nb || memcmp(a, b, na) != 0) { snprintf(reason, cap, "frame differs (%zu and %zu bytes)", na, nb); return 0; }
    return 1;
}

/* ================================================================== capturas do Chrome (2.8) */

void capture_free(Capture* c)
{
    if (!c) return;
    free(c->bruto);
    wrtc_sdp_destroy(c->response);
    free(c);
}

static int equal(const char* a, const char* b)
{
    for (; *a && *b; a++, b++) if ((*a | 0x20) != (*b | 0x20)) return 0;
    return *a == *b;
}

Capture* capture_read(const char* codec)
{
    static const struct { const char* name; WrtcFormat f; } NOMES[] = {
        { "VP8", WRTC_FMT_VP8 }, { "VP9", WRTC_FMT_VP9 }, { "H264", WRTC_FMT_H264 }, { "H265", WRTC_FMT_H265 }, { "AV1", WRTC_FMT_AV1 } };
    char name[96];
    size_t ns = 0;
    Capture* c = (Capture*)calloc(1, sizeof *c);
    if (!c) return NULL;
    snprintf(name, sizeof name, "rtp/chrome155_%s_capture.bin", codec);
    c->bruto = wrtc_test_read_data(name, &c->n);
    snprintf(name, sizeof name, "rtp/chrome155_%s_answer.sdp", codec);
    char* sdp = wrtc_test_read_data(name, &ns);
    c->response = wrtc_sdp_create();
    int ok = c->bruto && sdp && c->response && wrtc_sdp_read(c->response, sdp, ns) == WRTC_OK;
    free(sdp);
    c->pt_video = c->pt_audio = -1;
    for (int i = 0; ok && i < c->response->n_medias; i++)
    {
        const WrtcSdpMedia* m = &c->response->medias[i];
        if (m->type == WRTC_SDP_AUDIO && c->pt_audio < 0 && m->n_codecs && equal(m->codecs[0].name, "opus")) c->pt_audio = m->codecs[0].pt;
        if (m->type != WRTC_SDP_VIDEO) continue;
        for (int k = 0; k < m->n_codecs && c->pt_video < 0; k++)
            for (size_t j = 0; j < sizeof NOMES / sizeof NOMES[0]; j++)
                if (equal(m->codecs[k].name, NOMES[j].name)) { c->pt_video = m->codecs[k].pt; c->f = NOMES[j].f; }
    }
    if (!ok || c->pt_video < 0) { capture_free(c); return NULL; }
    return c;
}

int capture_next(const Capture* c, size_t* i, WrtcRtp* p)
{
    const uint8_t* b = (const uint8_t*)c->bruto;
    while (*i + 3 <= c->n)
    {
        char type = (char)b[*i];
        size_t t = ((size_t)b[*i + 1] << 8) | b[*i + 2];
        const uint8_t* d = b + *i + 3;
        if (*i + 3 + t > c->n) return 0;
        *i += 3 + t;
        if (type == 'R' && wrtc_rtp_read(p, d, t) == WRTC_OK) return 1;
    }
    return 0;
}

/* ================================================================== Opus real (3.2) */

void sample_opus_free(SampleOpus* a)
{
    if (!a) return;
    capture_free(a->cap);
    free(a);
}

SampleOpus* sample_opus_read(void)
{
    SampleOpus* a = (SampleOpus*)calloc(1, sizeof *a);
    if (!a) return NULL;
    a->cap = capture_read("vp8");
    if (!a->cap || a->cap->pt_audio < 0) { sample_opus_free(a); return NULL; }
    /* na ordem do seq (desdobrado a partir do primeiro), sem repetidos */
    int64_t seq[SAMPLE_MAX_OPUS];
    size_t i = 0;
    int64_t base = -1, last = 0;
    WrtcRtp p;
    while (capture_next(a->cap, &i, &p))
    {
        if (p.pt != a->cap->pt_audio || !p.n_payload) continue;
        if (base < 0) { base = p.seq; last = p.seq; }
        int64_t s = last + (int16_t)(uint16_t)(p.seq - (uint16_t)last);
        last = s;
        int k = a->np;
        while (k > 0 && seq[k - 1] > s) k--;
        if (k > 0 && seq[k - 1] == s) continue;
        if (a->np == SAMPLE_MAX_OPUS) break;
        memmove(&seq[k + 1], &seq[k], (size_t)(a->np - k) * sizeof seq[0]);
        memmove(&a->p[k + 1], &a->p[k], (size_t)(a->np - k) * sizeof a->p[0]);
        memmove(&a->tp[k + 1], &a->tp[k], (size_t)(a->np - k) * sizeof a->tp[0]);
        seq[k] = s;
        a->p[k] = p.payload;
        a->tp[k] = p.n_payload;
        a->np++;
    }
    if (!a->np) { sample_opus_free(a); return NULL; }
    return a;
}
