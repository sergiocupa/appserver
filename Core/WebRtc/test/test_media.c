//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Midia (etapa 2.8): formatos de carga RTP (H.264, H.265, VP8, VP9, AV1, Opus, G.711).
//
//  Amostras em test/data/media/ (generate_samples.py, pelo FFmpeg): 30 quadros 320x240 de cada
//  codec de video, quadro-chave no 0 e no 15. Ida e volta: cada quadro e empacotado com varias
//  cargas maximas e desempacotado; volta o mesmo bitstream (H.26x: as mesmas NALs; AV1: os
//  mesmos OBUs, com delimitador temporal e obu_size).
//
//  Fixturas reais em test/data/rtp/chrome155_<codec>_capture.bin (capture_rtp.py --codec): o
//  RTP que o Chrome 155 mandou em VP8, VP9, H.264 e AV1. O desempacotador monta todos os quadros
//  (o FFmpeg decodificou o que ele montou, na ferramenta) e cada quadro, refeito pelo nosso
//  empacotador e desempacotado de novo, volta igual.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "test_samples.h"
#include "media/wrtc_format.h"
#include "rtp/wrtc_rtp.h"
#include "sdp/wrtc_sdp.h"
#include "base/wrtc_time.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PAC      8192
#define LOAD_BIG 65000
#define TMP_CAP      (1u << 20)
#define MAX_UN       WRTC_PACKETIZER_MAX_UNITS

static const uint8_t START4[4] = { 0, 0, 0, 1 };

static int verbose(void) { return getenv("WRTC_TEST_VERBOSE") != NULL; }

static const char* name_fmt(WrtcFormat f)
{
    switch (f)
    {
        case WRTC_FMT_H264: return "H.264";
        case WRTC_FMT_H265: return "H.265";
        case WRTC_FMT_VP8:  return "VP8";
        case WRTC_FMT_VP9:  return "VP9";
        case WRTC_FMT_AV1:  return "AV1";
        case WRTC_FMT_OPUS: return "Opus";
        default:            return "G.711";
    }
}

static const WrtcFormat VIDEO[5] = { WRTC_FMT_H264, WRTC_FMT_H265, WRTC_FMT_VP8, WRTC_FMT_VP9, WRTC_FMT_AV1 };

/* ================================================================== contexto de um caso */

typedef struct Ctx
{
    Sample*            a;
    Capture*            cap;
    WrtcPacketizer*    e;
    WrtcDepacketizer* d;
    WrtcDepacketizer* d2;
    uint8_t*            tmp;
} Ctx;

static Ctx* ctx_create(void)
{
    Ctx* x = (Ctx*)calloc(1, sizeof *x);
    if (!x) return NULL;
    x->e = (WrtcPacketizer*)calloc(1, sizeof *x->e);
    x->tmp = (uint8_t*)malloc(TMP_CAP);
    if (!x->e || !x->tmp) { free(x->e); free(x->tmp); free(x); return NULL; }
    return x;
}

static void ctx_free(Ctx* x)
{
    sample_free(x->a);
    capture_free(x->cap);
    wrtc_depacketizer_destroy(x->d);
    wrtc_depacketizer_destroy(x->d2);
    free(x->e);
    free(x->tmp);
    free(x);
}

/* Troca o desempacotador do contexto por um novo. */
static WrtcDepacketizer* new_depack(WrtcDepacketizer** d, WrtcFormat f, size_t limit)
{
    wrtc_depacketizer_destroy(*d);
    *d = wrtc_depacketizer_create(f, limit);
    return *d;
}

typedef void (*Body)(TestResult* r, Ctx* x, WrtcFormat f, int opcao);

static void run(TestResult* r, Body body, WrtcFormat f, int opcao)
{
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    body(r, x, f, opcao);
    ctx_free(x);
}

/* ================================================================== pacotes gerados */

static uint8_t g_buf[4u << 20];
static size_t  g_used;
static int     g_np;
static size_t  g_pos[MAX_PAC], g_tam[MAX_PAC];
static int     g_ult[MAX_PAC], g_qd[MAX_PAC];

static void packets_clear(void) { g_np = 0; g_used = 0; }
static const uint8_t* pac(int j) { return g_buf + g_pos[j]; }

/* Empacota um quadro e acrescenta os pacotes em g_*. Confere carga maxima e marcador. Devolve
 * quantos pacotes, ou 0 com o motivo. */
static int packetize(WrtcPacketizer* e, const uint8_t* q, size_t n, int input, int frame, char* reason, size_t cap)
{
    int r = wrtc_packetizer_frame(e, q, n, input);
    if (r != WRTC_OK) { snprintf(reason, cap, "wrtc_packetizer_frame devolveu %d", r); return 0; }
    int last = 0, k = 0;
    while (!last)
    {
        if (g_np == MAX_PAC || sizeof g_buf - g_used < 2 * (e->payload_max + 16)) { snprintf(reason, cap, "too many packets in the test"); return 0; }
        int m = wrtc_packetizer_next(e, g_buf + g_used, e->payload_max + 16, &last);
        if (m <= 0) { snprintf(reason, cap, "wrtc_packetizer_next returned %d at packet %d, without reaching the last", m, k); return 0; }
        if ((size_t)m > e->payload_max) { snprintf(reason, cap, "packet %d with %d bytes, above the maximum payload %zu", k, m, e->payload_max); return 0; }
        g_pos[g_np] = g_used;
        g_tam[g_np] = (size_t)m;
        g_ult[g_np] = last;
        g_qd[g_np] = frame;
        g_np++;
        g_used += (size_t)m;
        k++;
    }
    int u = 0;
    if (wrtc_packetizer_next(e, g_buf + g_used, e->payload_max + 16, &u) != 0) { snprintf(reason, cap, "payload still came after the last packet"); return 0; }
    return k;
}

static int type_obu(uint8_t h) { return (h >> 3) & 0x0F; }

/* Estrutura de um quadro entregue: o bitstream le do jeito do codec (e do jeito do Chrome). */
static int frame_valid(WrtcFormat f, const uint8_t* q, size_t n, int key, char* reason, size_t cap)
{
    if (f == WRTC_FMT_VP8)
    {
        if (n < 3) { snprintf(reason, cap, "VP8 with %zu bytes", n); return 0; }
        int k = !(q[0] & 1);
        size_t parte = ((size_t)q[0] | ((size_t)q[1] << 8) | ((size_t)q[2] << 16)) >> 5;
        if (k != key) { snprintf(reason, cap, "keyframe: %d in the frame tag, %d in the depacketizer", k, key); return 0; }
        if (parte + (k ? 10 : 3) > n) { snprintf(reason, cap, "first partition of %zu bytes in a frame of %zu", parte, n); return 0; }
        if (k && (q[3] != 0x9d || q[4] != 0x01 || q[5] != 0x2a)) { snprintf(reason, cap, "VP8 keyframe without the 9d 01 2a code"); return 0; }
        if (k && (((q[6] | (q[7] << 8)) & 0x3FFF) != 320 || ((q[8] | (q[9] << 8)) & 0x3FFF) != 240)) { snprintf(reason, cap, "VP8 keyframe without 320x240"); return 0; }
        return 1;
    }
    if (f == WRTC_FMT_VP9)
    {
        int k = 0;
        uint16_t l = 0, a = 0;
        int r = wrtc_vp9_header(q, n, &k, &l, &a);
        if (r != WRTC_OK) { snprintf(reason, cap, "cannot read the VP9 header (%d)", r); return 0; }
        if (k != key) { snprintf(reason, cap, "keyframe: %d in the header, %d in the depacketizer", k, key); return 0; }
        if (k && (l != 320 || a != 240)) { snprintf(reason, cap, "VP9 keyframe with %ux%u", l, a); return 0; }
        return 1;
    }
    if (f == WRTC_FMT_H264 || f == WRTC_FMT_H265)
    {
        WrtcUnit u[MAX_UN];
        int h265 = f == WRTC_FMT_H265, vcl = 0, has[64];
        memset(has, 0, sizeof has);
        int k = wrtc_nal_units(q, n, WRTC_INPUT_ANNEX_B, u, MAX_UN);
        if (k <= 0) { snprintf(reason, cap, "NALs cannot be read (%d)", k); return 0; }
        for (int i = 0; i < k; i++)
        {
            uint8_t h = q[u[i].pos];
            int t = h265 ? (h >> 1) & 0x3F : h & 0x1F;
            if (h & 0x80) { snprintf(reason, cap, "NAL %d with the forbidden bit", i); return 0; }
            has[t] = 1;
            if (h265 ? t < 32 : (t >= 1 && t <= 5)) vcl++;
        }
        if (!vcl) { snprintf(reason, cap, "frame without slice"); return 0; }
        if (key && !(h265 ? (has[32] && has[33] && has[34]) : (has[7] && has[8] && has[5])))
        { snprintf(reason, cap, "keyframe without parameter sets"); return 0; }
        return 1;
    }
    if (f == WRTC_FMT_AV1)
    {
        WrtcUnit u[MAX_UN];
        int k = wrtc_av1_obus(q, n, u, MAX_UN), sh = 0, frame = 0;
        if (k <= 0 || q[0] != 0x12 || u[0].n != 2) { snprintf(reason, cap, "temporal unit cannot be read (%d) or without delimiter", k); return 0; }
        for (int i = 0; i < k; i++)
        {
            int t = type_obu(q[u[i].pos]);
            if (!(q[u[i].pos] & 0x02)) { snprintf(reason, cap, "OBU %d without obu_size", i); return 0; }
            if (t == 1) sh = 1;
            if (t == 6 || t == 3 || t == 4) frame = 1;
        }
        if (!frame) { snprintf(reason, cap, "temporal unit without a frame"); return 0; }
        if (key && !sh) { snprintf(reason, cap, "keyframe without sequence header"); return 0; }
        return 1;
    }
    return n > 0;
}

/* ================================================================== ida e volta */

static size_t to_avcc(const uint8_t* q, size_t n, uint8_t* out, size_t cap)
{
    WrtcUnit u[MAX_UN];
    int k = wrtc_nal_units(q, n, WRTC_INPUT_ANNEX_B, u, MAX_UN);
    size_t o = 0;
    for (int i = 0; i < k; i++)
    {
        if (o + 4 + u[i].n > cap) return 0;
        out[o++] = (uint8_t)(u[i].n >> 24); out[o++] = (uint8_t)(u[i].n >> 16);
        out[o++] = (uint8_t)(u[i].n >> 8);  out[o++] = (uint8_t)u[i].n;
        memcpy(out + o, q + u[i].pos, u[i].n);
        o += u[i].n;
    }
    return k > 0 ? o : 0;
}

/* Empacota e desempacota um quadro: sai inteiro no ultimo pacote, com o mesmo conteudo. */
static int run_loop(Ctx* x, WrtcFormat f, const uint8_t* q, size_t n, int input, const uint8_t* original, size_t n_orig,
                 uint16_t* seq, uint32_t ts, int* packets, char* reason, size_t cap)
{
    packets_clear();
    int k = packetize(x->e, q, n, input, 0, reason, cap);
    if (!k) return 0;
    WrtcFrame s;
    int left = 0;
    for (int j = 0; j < k; j++)
    {
        int pr = wrtc_depacketizer_put(x->d, (*seq)++, ts, g_ult[j], pac(j), g_tam[j], &s);
        if (pr < 0) { snprintf(reason, cap, "the depacketizer refused packet %d of %d (%zu bytes): %d", j, k, g_tam[j], pr); return 0; }
        if (pr == 1 && j != k - 1) { snprintf(reason, cap, "the frame came out at packet %d of %d", j, k); return 0; }
        left = pr == 1;
    }
    if (!left) { snprintf(reason, cap, "the frame did not come out at the last packet (%d packets)", k); return 0; }
    if (s.key != wrtc_packetizer_is_keyframe(x->e) || s.ts != ts)
    { snprintf(reason, cap, "keyframe %d/%d, ts %u/%u (packetizer/depacketizer)", wrtc_packetizer_is_keyframe(x->e), s.key, ts, s.ts); return 0; }
    *packets += k;
    return same_frame(f, original, n_orig, s.data, s.n, reason, cap);
}

static void body_there_e_return(TestResult* r, Ctx* x, WrtcFormat f, int avcc)
{
    static const size_t loads[] = { 32, 100, 500, 1200, LOAD_BIG };
    char reason[256];
    x->a = sample_read(f);
    T_ASSERT(r, x->a != NULL, "sample test/data/%s (generate with test/tools/generate_samples.py)", file_sample(f));
    T_ASSERT(r, x->a->nq == 30, "%d frames in sample %s (expected 30)", x->a->nq, file_sample(f));
    for (size_t c = 0; c < sizeof loads / sizeof loads[0]; c++)
    {
        uint16_t seq = 65500;                                 /* passa pela volta do numero de sequencia */
        int packets = 0;
        wrtc_packetizer_init(x->e, f, loads[c]);
        T_ASSERT(r, new_depack(&x->d, f, 0) != NULL, "desempacotador");
        for (int k = 0; k < x->a->nq; k++)
        {
            const uint8_t* q = x->a->q[k];
            size_t n = x->a->tq[k];
            int input = WRTC_INPUT_ANNEX_B;
            if (avcc)
            {
                n = to_avcc(q, n, x->tmp, TMP_CAP);
                T_ASSERT(r, n > 0, "frame %d to AVCC", k);
                q = x->tmp;
                input = WRTC_INPUT_SIZE;
            }
            T_ASSERT(r, run_loop(x, f, q, n, input, x->a->q[k], x->a->tq[k], &seq, (uint32_t)k * 3000u, &packets, reason, sizeof reason),
                     "%s%s, max payload %zu, frame %d: %s", name_fmt(f), avcc ? " (AVCC)" : "", loads[c], k, reason);
        }
        const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(x->d);
        T_ASSERT(r, ct->frames == 30 && ct->keys == 2 && ct->losses == 0 && ct->broken_count == 0 && ct->held == 0 && ct->malformed == 0,
                 "%s, max payload %zu: %lld frames and %lld keyframes (expected 30 and 2), %lld losses, %lld broken, %lld held, %lld malformed",
                 name_fmt(f), loads[c], ct->frames, ct->keys, ct->losses, ct->broken_count, ct->held, ct->malformed);
        if (verbose()) printf("  %s%s max payload %zu: %d packets for 30 frames\n", name_fmt(f), avcc ? " AVCC" : "", loads[c], packets);
    }
}

void test_media_there_return_h264(TestResult* r)      { run(r, body_there_e_return, WRTC_FMT_H264, 0); }
void test_media_there_return_h264_avcc(TestResult* r) { run(r, body_there_e_return, WRTC_FMT_H264, 1); }
void test_media_there_return_h265(TestResult* r)      { run(r, body_there_e_return, WRTC_FMT_H265, 0); }
void test_media_there_return_vp8(TestResult* r)       { run(r, body_there_e_return, WRTC_FMT_VP8, 0); }
void test_media_there_return_vp9(TestResult* r)       { run(r, body_there_e_return, WRTC_FMT_VP9, 0); }
void test_media_there_return_av1(TestResult* r)       { run(r, body_there_e_return, WRTC_FMT_AV1, 0); }

/* ================================================================== utilitarios de bitstream */

void test_media_leb128(TestResult* r)
{
    static const uint64_t V[] = { 0, 1, 127, 128, 300, 16383, 16384, 0xFFFFFFFFull, (1ull << 56) - 1 };
    static const int T[] = { 1, 1, 1, 2, 2, 2, 3, 5, 8 };
    uint8_t b[16];
    uint64_t v = 0;
    t_start(r);
    for (size_t i = 0; i < sizeof V / sizeof V[0]; i++)
    {
        int n = wrtc_leb128_write(V[i], b, 8);
        T_ASSERT(r, n == T[i], "%llu written in %d bytes (expected %d)", (unsigned long long)V[i], n, T[i]);
        T_ASSERT(r, wrtc_leb128_read(b, (size_t)n, &v) == n && v == V[i], "%llu read as %llu", (unsigned long long)V[i], (unsigned long long)v);
        T_ASSERT(r, n == 1 || wrtc_leb128_read(b, (size_t)n - 1, &v) < 0, "%llu truncated was read", (unsigned long long)V[i]);
    }
    static const uint8_t long_item[3] = { 0x80, 0x80, 0x00 };         /* nao minimo: vale 0 */
    T_ASSERT(r, wrtc_leb128_read(long_item, 3, &v) == 3 && v == 0, "non-minimal LEB128");
    memset(b, 0xFF, sizeof b);
    T_ASSERT(r, wrtc_leb128_read(b, 16, &v) < 0, "a LEB128 longer than 8 bytes was accepted");
    T_ASSERT(r, wrtc_leb128_read(b, 0, &v) < 0, "an empty LEB128 was accepted");
    T_ASSERT(r, wrtc_leb128_write(300, b, 1) == WRTC_ERROR_SHORT, "wrote 300 in 1 byte");
    T_ASSERT(r, wrtc_leb128_write(1ull << 56, b, 8) == WRTC_ERROR_SHORT, "wrote 2^56 in 8 bytes");
}

void test_media_units(TestResult* r)
{
    WrtcUnit u[8];
    t_start(r);
    /* Annex-B: codigos de 3 e 4 bytes, zeros no fim de NAL (trailing_zero_8bits) */
    static const uint8_t ab[] = { 0, 0, 0, 1, 0x67, 0xAA, 0, 0, 1, 0x68, 0xBB, 0, 0, 0, 0, 0, 1, 0x65, 0xCC, 0xDD, 0, 0 };
    int k = wrtc_nal_units(ab, sizeof ab, WRTC_INPUT_ANNEX_B, u, 8);
    T_ASSERT(r, k == 3 && u[0].pos == 4 && u[0].n == 2 && u[1].pos == 9 && u[1].n == 2 && u[2].pos == 17 && u[2].n == 3,
             "Annex-B: %d NALs (%zu+%zu, %zu+%zu, %zu+%zu)", k, u[0].pos, u[0].n, u[1].pos, u[1].n, u[2].pos, u[2].n);
    T_ASSERT(r, wrtc_nal_units(ab, sizeof ab, WRTC_INPUT_ANNEX_B, u, 2) == WRTC_ERROR_SUPPORT, "more NALs than the maximum");
    static const uint8_t silence[] = { 0x67, 0xAA, 0, 1, 0x68 };
    T_ASSERT(r, wrtc_nal_units(silence, sizeof silence, WRTC_INPUT_ANNEX_B, u, 8) == WRTC_ERROR_FORMAT, "Annex-B without start code");
    static const uint8_t avcc[] = { 0, 0, 0, 2, 0x67, 0xAA, 0, 0, 0, 3, 0x65, 0xCC, 0xDD };
    k = wrtc_nal_units(avcc, sizeof avcc, WRTC_INPUT_SIZE, u, 8);
    T_ASSERT(r, k == 2 && u[0].pos == 4 && u[0].n == 2 && u[1].pos == 10 && u[1].n == 3, "AVCC: %d NALs", k);
    T_ASSERT(r, wrtc_nal_units(avcc, sizeof avcc - 1, WRTC_INPUT_SIZE, u, 8) == WRTC_ERROR_FORMAT, "AVCC cut");
    static const uint8_t zero[] = { 0, 0, 0, 0, 0, 0, 0, 1, 0x41 };
    T_ASSERT(r, wrtc_nal_units(zero, sizeof zero, WRTC_INPUT_SIZE, u, 8) == WRTC_ERROR_FORMAT, "AVCC with an empty NAL");
    /* AV1: delimitador, OBU com extensao e obu_size, ultimo OBU sem obu_size */
    static const uint8_t av1[] = { 0x12, 0x00, 0x36, 0x28, 0x02, 0xAB, 0xCD, 0x20, 0x01, 0x02, 0x03 };
    k = wrtc_av1_obus(av1, sizeof av1, u, 8);
    T_ASSERT(r, k == 3 && u[0].pos == 0 && u[0].n == 2 && u[0].skip == 1 && u[1].pos == 2 && u[1].n == 5 && u[1].skip == 1
                && u[2].pos == 7 && u[2].n == 4 && u[2].skip == 0, "AV1: %d OBUs", k);
    static const uint8_t forbidden[] = { 0x92, 0x00 };
    T_ASSERT(r, wrtc_av1_obus(forbidden, 2, u, 8) == WRTC_ERROR_FORMAT, "OBU with the forbidden bit");
    static const uint8_t beyond[] = { 0x32, 0x05, 0x11 };
    T_ASSERT(r, wrtc_av1_obus(beyond, 3, u, 8) < 0, "obu_size past the end");
    /* VP9: cabecalho do quadro-chave e de um quadro comum da amostra */
    Sample* a = sample_read(WRTC_FMT_VP9);
    T_ASSERT(r, a != NULL && a->nq == 30, "VP9 sample");
    int key = 0, key1 = 1;
    uint16_t l = 0, al = 0, l1 = 0, a1 = 0;
    int r0 = wrtc_vp9_header(a->q[0], a->tq[0], &key, &l, &al);
    int r1 = wrtc_vp9_header(a->q[1], a->tq[1], &key1, &l1, &a1);
    sample_free(a);
    T_ASSERT(r, r0 == WRTC_OK && key == 1 && l == 320 && al == 240, "VP9 frame 0: %d keyframe %d %ux%u", r0, key, l, al);
    T_ASSERT(r, r1 == WRTC_OK && key1 == 0, "VP9 frame 1: %d keyframe %d", r1, key1);
}

void test_media_arguments(TestResult* r)
{
    WrtcPacketizer e;
    uint8_t q[4] = { 1, 2, 3, 4 }, c[64];
    t_start(r);
    T_ASSERT(r, wrtc_depacketizer_create((WrtcFormat)0, 0) == NULL && wrtc_depacketizer_create((WrtcFormat)99, 0) == NULL, "invalid format created a depacketizer");
    wrtc_packetizer_init(&e, WRTC_FMT_VP8, 31);
    T_ASSERT(r, wrtc_packetizer_frame(&e, q, 4, 0) == WRTC_ERROR_ARGUMENT, "a max payload below 32 accepted");
    wrtc_packetizer_init(&e, WRTC_FMT_VP8, 100);
    T_ASSERT(r, wrtc_packetizer_frame(&e, q, 0, 0) == WRTC_ERROR_ARGUMENT && wrtc_packetizer_frame(&e, NULL, 4, 0) == WRTC_ERROR_ARGUMENT, "an empty frame accepted");
    T_ASSERT(r, wrtc_packetizer_next(&e, c, sizeof c, NULL) == 0, "payload without frame");
    T_ASSERT(r, wrtc_depacketizer_put(NULL, 0, 0, 1, q, 4, NULL) == WRTC_ERROR_ARGUMENT, "null depacketizer");
    T_ASSERT(r, wrtc_depacketizer_request_keyframe(NULL) == 0 && wrtc_depacketizer_counters(NULL) == NULL, "queries with null");
    wrtc_depacketizer_destroy(NULL);
}

/* ================================================================== audio */

void test_media_audio(TestResult* r)
{
    static uint8_t q[1400], c[1500];
    WrtcPacketizer e;
    WrtcFrame s;
    int u = 0;
    t_start(r);
    for (size_t i = 0; i < sizeof q; i++) q[i] = (uint8_t)(i * 13 + 5);
    WrtcDepacketizer* d = wrtc_depacketizer_create(WRTC_FMT_OPUS, 0);
    T_ASSERT(r, d != NULL, "desempacotador Opus");
    static const size_t T[] = { 3, 120, 1200 };
    wrtc_packetizer_init(&e, WRTC_FMT_OPUS, 1200);
    int error = 0;
    for (int i = 0; i < 3 && !error; i++)
    {
        int m = wrtc_packetizer_frame(&e, q, T[i], 0) == WRTC_OK ? wrtc_packetizer_next(&e, c, sizeof c, &u) : -1;
        if (m != (int)T[i] || !u || memcmp(c, q, T[i]) != 0 || wrtc_packetizer_next(&e, c, sizeof c, &u) != 0) error = 1 + i;
        /* o marcador do audio e outro (comeco de fala): o quadro sai com ou sem ele */
        else if (wrtc_depacketizer_put(d, (uint16_t)(10 + i), (uint32_t)i * 960, 0, c, (size_t)m, &s) != 1 || s.n != T[i] || memcmp(s.data, q, T[i]) != 0) error = 10 + i;
    }
    if (!error && wrtc_packetizer_frame(&e, q, 1201, 0) != WRTC_ERROR_SUPPORT) error = 20;
    /* pacote so de padding: nao e quadro */
    if (!error && wrtc_depacketizer_put(d, 13, 2880, 0, c, 0, &s) != 0) error = 21;
    const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(d);
    if (!error && (ct->frames != 3 || ct->packets != 4)) error = 22;
    wrtc_depacketizer_destroy(d);
    T_ASSERT(r, !error, "Opus: step %d", error);

    /* G.711: quadros de 20 ms; a perda de um pacote nao para os seguintes nem pede nada */
    d = wrtc_depacketizer_create(WRTC_FMT_G711, 0);
    T_ASSERT(r, d != NULL, "desempacotador G.711");
    wrtc_packetizer_init(&e, WRTC_FMT_G711, 1200);
    int deliveredCount = 0, requested = 0;
    for (int i = 0; i < 5; i++)
    {
        if (i == 2) continue;                                 /* perdido */
        int m = wrtc_packetizer_frame(&e, q + i, 160, 0) == WRTC_OK ? wrtc_packetizer_next(&e, c, sizeof c, &u) : -1;
        if (m == 160 && wrtc_depacketizer_put(d, (uint16_t)(100 + i), (uint32_t)i * 160, 0, c, 160, &s) == 1 && memcmp(s.data, q + i, 160) == 0) deliveredCount++;
        requested |= wrtc_depacketizer_request_keyframe(d);
    }
    ct = wrtc_depacketizer_counters(d);
    long long losses = ct->losses, broken_count = ct->broken_count;
    wrtc_depacketizer_destroy(d);
    T_ASSERT(r, deliveredCount == 4 && losses == 1 && broken_count == 0 && !requested, "G.711: %d delivered, %lld losses, %lld broken, asked %d", deliveredCount, losses, broken_count, requested);
}

/* ================================================================== cabecalhos e divisao */

/* Poe uma NAL sintetica de 'total' bytes (cabecalho h0[, h1]) com codigo de inicio de 4 bytes. */
static size_t build_nal(uint8_t* b, size_t o, uint8_t h0, int h1, size_t total)
{
    memcpy(b + o, START4, 4);
    o += 4;
    size_t i = 0;
    b[o + i++] = h0;
    if (h1 >= 0) b[o + i++] = (uint8_t)h1;
    for (; i < total; i++) b[o + i] = (uint8_t)(0x11 + i * 7);   /* nunca dois zeros seguidos */
    b[o + total - 1] = 0x80;
    return o + total;
}

static int check_return(Ctx* x, WrtcFormat f, const uint8_t* q, size_t n, uint16_t* seq, uint32_t ts, char* reason, size_t cap)
{
    WrtcFrame s;
    int left = 0;
    for (int j = 0; j < g_np; j++)
    {
        int pr = wrtc_depacketizer_put(x->d, (*seq)++, ts, g_ult[j], pac(j), g_tam[j], &s);
        if (pr < 0) { snprintf(reason, cap, "packet %d refused (%d)", j, pr); return 0; }
        left = pr == 1;
    }
    if (!left) { snprintf(reason, cap, "the frame did not come out"); return 0; }
    return same_frame(f, q, n, s.data, s.n, reason, cap);
}

void test_media_aggregation(TestResult* r)
{
    static uint8_t q[8192];
    char reason[256];
    uint16_t seq = 1;
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int error = 0;
    size_t n;
    /* H.264: SPS, PPS e SEI juntos num STAP-A (NRI = o maior); a copia dos parametros do quadro-chave
     * (SPS e PPS) num STAP-A proprio; o IDR em 3 FU-A de 1000 bytes */
    wrtc_packetizer_init(x->e, WRTC_FMT_H264, 1200);
    new_depack(&x->d, WRTC_FMT_H264, 0);
    n = build_nal(q, 0, 0x67, -1, 12);
    n = build_nal(q, n, 0x68, -1, 5);
    n = build_nal(q, n, 0x06, -1, 9);
    n = build_nal(q, n, 0x65, -1, 3001);
    packets_clear();
    if (packetize(x->e, q, n, 0, 0, reason, sizeof reason) != 5) error = 1;
    else if (g_tam[0] != 33 || pac(0)[0] != 0x78 || pac(0)[1] != 0 || pac(0)[2] != 12 || pac(0)[15] != 0 || pac(0)[16] != 5 || pac(0)[23] != 9) error = 2;
    else if (g_tam[1] != 22 || pac(1)[0] != 0x78 || pac(1)[2] != 12 || pac(1)[3] != 0x67 || pac(1)[16] != 5 || pac(1)[17] != 0x68) error = 18;
    else if (g_tam[2] != 1002 || g_tam[3] != 1002 || g_tam[4] != 1002) error = 3;
    else if (pac(2)[0] != 0x7C || pac(2)[1] != 0x85 || pac(3)[1] != 0x05 || pac(4)[1] != 0x45 || g_ult[0] || g_ult[1] || g_ult[2] || g_ult[3] || !g_ult[4]) error = 4;
    else if (!check_return(x, WRTC_FMT_H264, q, n, &seq, 0, reason, sizeof reason)) error = 5;
    /* perdido o primeiro pacote (SPS, PPS e SEI), o quadro-chave sai a partir da copia: SPS, PPS e
     * o IDR iguais aos mandados, sem o SEI (que nao e repetido) */
    if (!error)
    {
        WrtcFrame sq;
        int left = 0;
        WrtcDepacketizer* d2 = wrtc_depacketizer_create(WRTC_FMT_H264, 0);
        uint16_t s0 = 500;
        if (!d2) error = 21;
        else
        {
            wrtc_depacketizer_put(d2, s0, 7000, 1, pac(4), 0, &sq);          /* um pacote antes (vazio): a sequencia ja anda */
            for (int j = 1; j < 5; j++) left += wrtc_depacketizer_put(d2, (uint16_t)(s0 + 1 + j), 9000, g_ult[j], pac(j), g_tam[j], &sq) == 1;
            /* o esperado: SPS(12), PPS(5) e o IDR(3001), cada um com o codigo de inicio de 4 bytes */
            if (left != 1 || !sq.key || sq.n != 4 + 12 + 4 + 5 + 4 + 3001 || sq.data[4] != 0x67 || sq.data[20] != 0x68 || sq.data[29] != 0x65
                || memcmp(sq.data + 4, q + 4, 12) != 0 || memcmp(sq.data + 29, q + 4 + 12 + 4 + 5 + 4 + 9 + 4, 3001) != 0) error = 20;
            wrtc_depacketizer_destroy(d2);
        }
    }
    /* F e o OU dos agregados; NRI o maior */
    if (!error)
    {
        n = build_nal(q, 0, 0x86, -1, 9);
        n = build_nal(q, n, 0x28, -1, 5);
        n = build_nal(q, n, 0x41, -1, 50);
        packets_clear();
        if (packetize(x->e, q, n, 0, 1, reason, sizeof reason) != 1 || pac(0)[0] != 0xD8) error = 6;
        else if (!check_return(x, WRTC_FMT_H264, q, n, &seq, 3000, reason, sizeof reason)) error = 7;
    }
    /* uma NAL so vai sozinha; se as duas nao cabem juntas, cada uma vai sozinha */
    if (!error)
    {
        n = build_nal(q, 0, 0x41, -1, 100);
        packets_clear();
        if (packetize(x->e, q, n, 0, 2, reason, sizeof reason) != 1 || g_tam[0] != 100 || memcmp(pac(0), q + 4, 100) != 0) error = 8;
        else if (!check_return(x, WRTC_FMT_H264, q, n, &seq, 6000, reason, sizeof reason)) error = 9;
    }
    if (!error)
    {
        n = build_nal(q, 0, 0x67, -1, 12);
        n = build_nal(q, n, 0x65, -1, 1195);
        packets_clear();
        /* o SPS, a copia dele (nao cabe junto com o IDR) e o IDR, cada um sozinho */
        if (packetize(x->e, q, n, 0, 3, reason, sizeof reason) != 3 || g_tam[0] != 12 || pac(0)[0] != 0x67 || g_tam[1] != 12 || pac(1)[0] != 0x67
            || g_tam[2] != 1195 || pac(2)[0] != 0x65) error = 10;
        else if (!check_return(x, WRTC_FMT_H264, q, n, &seq, 9000, reason, sizeof reason)) error = 11;
    }
    /* H.265: VPS, SPS e PPS num AP; a copia deles noutro; o IDR em 3 FU de 866 bytes */
    if (!error)
    {
        wrtc_packetizer_init(x->e, WRTC_FMT_H265, 1200);
        new_depack(&x->d, WRTC_FMT_H265, 0);
        n = build_nal(q, 0, 0x40, 0x01, 20);
        n = build_nal(q, n, 0x42, 0x01, 30);
        n = build_nal(q, n, 0x44, 0x01, 8);
        n = build_nal(q, n, 0x26, 0x01, 2600);
        packets_clear();
        if (packetize(x->e, q, n, 0, 0, reason, sizeof reason) != 5) error = 12;
        else if (g_tam[0] != 66 || pac(0)[0] != 0x60 || pac(0)[1] != 0x01 || pac(0)[2] != 0 || pac(0)[3] != 20) error = 13;
        else if (g_tam[1] != 66 || pac(1)[0] != 0x60 || pac(1)[3] != 20 || pac(1)[4] != 0x40 || pac(1)[25] != 30 || pac(1)[26] != 0x42) error = 19;
        else if (g_tam[2] != 869 || g_tam[3] != 869 || g_tam[4] != 869 || pac(2)[0] != 0x62 || pac(2)[1] != 0x01) error = 14;
        else if (pac(2)[2] != 0x93 || pac(3)[2] != 0x13 || pac(4)[2] != 0x53) error = 15;
        else if (!check_return(x, WRTC_FMT_H265, q, n, &seq, 12000, reason, sizeof reason)) error = 16;
    }
    /* AP: LayerId e TID sao os menores dos agregados */
    if (!error)
    {
        n = build_nal(q, 0, 0x02, 0x0A, 10);                  /* tipo 1, camada 1, TID 2 */
        n = build_nal(q, n, 0x02, 0x11, 10);                  /* tipo 1, camada 2, TID 1 */
        packets_clear();
        if (packetize(x->e, q, n, 0, 1, reason, sizeof reason) != 1 || pac(0)[0] != 0x60 || pac(0)[1] != 0x09) error = 17;
    }
    ctx_free(x);
    T_ASSERT(r, error != 20, "step 20: without the first packet the keyframe did not come out whole (SPS, PPS and IDR) from the parameter copy");
    T_ASSERT(r, !error, "step %d: %s", error, error == 5 || error == 7 || error == 9 || error == 11 || error == 16 ? reason : "packets different from expected");
}

static int difference(int from, int ate)
{
    size_t mn = (size_t)-1, mx = 0;
    for (int j = from; j < ate; j++) { if (g_tam[j] < mn) mn = g_tam[j]; if (g_tam[j] > mx) mx = g_tam[j]; }
    return (int)(mx - mn);
}

void test_media_chunks(TestResult* r)
{
    static uint8_t q[16384];
    char reason[256];
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int error = 0, d = 0;
    /* FU-A: 10 bytes em 4 pedacos teriam sido 3,3,3,1; ficam 3,3,2,2 */
    wrtc_packetizer_init(x->e, WRTC_FMT_H264, 32);
    size_t loads[] = { 32, 33, 100, 1200 };
    size_t tamanhos[] = { 41, 3001, 7873, 12000 };
    for (size_t c = 0; c < 4 && !error; c++)
        for (size_t t = 0; t < 4 && !error; t++)
        {
            wrtc_packetizer_init(x->e, WRTC_FMT_H264, loads[c]);
            size_t n = build_nal(q, 0, 0x65, -1, tamanhos[t]);
            packets_clear();
            int k = packetize(x->e, q, n, 0, 0, reason, sizeof reason);
            if (k <= 0) error = 1;
            else if (k > 1 && (d = difference(0, k)) > 1) error = 2;
        }
    /* VP8 e VP9 (com o SS no primeiro pacote do quadro-chave): quadros da amostra */
    for (int v = 0; v < 2 && !error; v++)
    {
        WrtcFormat f = v ? WRTC_FMT_VP9 : WRTC_FMT_VP8;
        sample_free(x->a);
        x->a = sample_read(f);
        if (!x->a) { error = 3; break; }
        for (size_t c = 0; c < 4 && !error; c++)
            for (int k = 0; k < 4 && !error; k++)
            {
                wrtc_packetizer_init(x->e, f, loads[c]);
                packets_clear();
                int np = packetize(x->e, x->a->q[k], x->a->tq[k], 0, k, reason, sizeof reason);
                if (np <= 0) error = 4;
                else if (np > 1 && (d = difference(0, np)) > 1) error = 5;
            }
    }
    ctx_free(x);
    T_ASSERT(r, !error, "step %d: %s (difference of %d bytes between packets)", error, error == 1 || error == 4 ? reason : "", d);
}

void test_media_descriptors_vpx(TestResult* r)
{
    char reason[256];
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int error = 0;
    /* VP8: X=1, I=1 com PictureID de 15 bits; S so no primeiro; o PictureID sobe por quadro e da a volta */
    x->a = sample_read(WRTC_FMT_VP8);
    if (!x->a) error = 1;
    if (!error)
    {
        wrtc_packetizer_init(x->e, WRTC_FMT_VP8, 1200);
        x->e->picture_id = 0x7FFE;
        packets_clear();
        int k0 = packetize(x->e, x->a->q[0], x->a->tq[0], 0, 0, reason, sizeof reason);
        int k1 = packetize(x->e, x->a->q[1], x->a->tq[1], 0, 1, reason, sizeof reason);
        if (k0 < 2 || k1 < 1) error = 2;
        else if (pac(0)[0] != 0x90 || pac(0)[1] != 0x80 || pac(0)[2] != 0xFF || pac(0)[3] != 0xFF) error = 3;
        else
        {
            for (int j = 1; j < k0 && !error; j++) if (pac(j)[0] != 0x80 || pac(j)[1] != 0x80 || pac(j)[2] != 0xFF || pac(j)[3] != 0xFF) error = 4;
            if (!error && (pac(k0)[0] != 0x90 || pac(k0)[2] != 0x80 || pac(k0)[3] != 0x00)) error = 5;
        }
    }
    /* VP9: I com 15 bits, B no primeiro, E no ultimo, P fora do quadro-chave; SS (320x240) no
     * primeiro pacote do quadro-chave */
    if (!error)
    {
        sample_free(x->a);
        x->a = sample_read(WRTC_FMT_VP9);
        if (!x->a) error = 6;
    }
    if (!error)
    {
        wrtc_packetizer_init(x->e, WRTC_FMT_VP9, 1200);
        x->e->picture_id = 0x7FFE;
        packets_clear();
        int k0 = packetize(x->e, x->a->q[0], x->a->tq[0], 0, 0, reason, sizeof reason);
        int k1 = packetize(x->e, x->a->q[1], x->a->tq[1], 0, 1, reason, sizeof reason);
        static const uint8_t ss[5] = { 0x10, 0x01, 0x40, 0x00, 0xF0 };
        if (k0 < 3 || k1 < 2) error = 7;
        else if (pac(0)[0] != 0x8A || pac(0)[1] != 0xFF || pac(0)[2] != 0xFF || memcmp(pac(0) + 3, ss, 5) != 0) error = 8;
        else if (pac(1)[0] != 0x80 || pac(k0 - 1)[0] != 0x84) error = 9;
        else if (pac(k0)[0] != 0xC8 || pac(k0)[1] != 0x80 || pac(k0)[2] != 0x00 || pac(k0 + k1 - 1)[0] != 0xC4) error = 10;
    }
    ctx_free(x);
    T_ASSERT(r, !error, "step %d (%s)", error, reason);
}

/* Descritores que nem o Chrome nem o nosso empacotador geram: cada pacote e um quadro inteiro e a
 * carga tem de sair igual (o descritor inteiro foi pulado). */
typedef struct Descriptor { WrtcFormat f; const char* name; uint8_t d[24]; uint8_t nd; int key; } Descriptor;

static const Descriptor DESCRIPTORS[] = {
    { WRTC_FMT_VP8, "VP8 with 7-bit I, L, T and K",  { 0x90, 0xF0, 0x05, 0x33, 0xE5 }, 5, 1 },
    { WRTC_FMT_VP8, "VP8 with K only",                   { 0x90, 0x10, 0x25 }, 3, 0 },
    { WRTC_FMT_VP8, "VP8 with 15-bit I and L",       { 0x90, 0xC0, 0x81, 0x23, 0x44 }, 5, 0 },
    { WRTC_FMT_VP8, "VP8 without X",                      { 0x10 }, 1, 0 },
    { WRTC_FMT_VP9, "non-flexible VP9 with L",         { 0xAC, 0x07, 0x00, 0x12 }, 4, 1 },
    { WRTC_FMT_VP9, "flexible VP9 with 2 P_DIFF",      { 0xDC, 0x81, 0x23, 0x03, 0x04 }, 5, 0 },
    { WRTC_FMT_VP9, "flexible VP9 with L and 3 P_DIFF",  { 0xFC, 0x08, 0x20, 0x03, 0x05, 0x06 }, 6, 0 },
    { WRTC_FMT_VP9, "VP9 with a 2-group SS",         { 0x8E, 0x09, 0x18, 0x01, 0x40, 0x00, 0xF0, 0x02, 0x04, 0x01, 0x08, 0x01, 0x02 }, 13, 1 },
    { WRTC_FMT_VP9, "VP9 with a 2-layer SS without Y",  { 0x8E, 0x0A, 0x20 }, 3, 1 },
};

void test_media_descriptors_received(TestResult* r)
{
    uint8_t p[64];
    WrtcFrame s;
    t_start(r);
    memset(&s, 0, sizeof s);
    WrtcDepacketizer* d = NULL;
    WrtcFormat current = (WrtcFormat)0;
    uint16_t seq = 0;
    int bad = -1, ret = 0;
    for (size_t i = 0; i < sizeof DESCRIPTORS / sizeof DESCRIPTORS[0] && bad < 0; i++)
    {
        const Descriptor* c = &DESCRIPTORS[i];
        if (c->f != current)
        {
            current = c->f;
            if (!new_depack(&d, c->f, 0)) { bad = (int)i; break; }
        }
        /* carga: VP8 com o bit P do frame tag; VP9 qualquer (o quadro-chave vem do descritor) */
        static const uint8_t payload[6] = { 0x50, 0x01, 0x00, 0x9d, 0x01, 0x2a };
        memcpy(p, c->d, c->nd);
        memcpy(p + c->nd, payload, sizeof payload);
        if (c->f == WRTC_FMT_VP8) p[c->nd] = (uint8_t)(c->key ? 0x50 : 0x51);
        ret = wrtc_depacketizer_put(d, seq++, (uint32_t)i * 3000u, 1, p, c->nd + sizeof payload, &s);
        if (ret != 1 || s.key != c->key || s.n != sizeof payload || memcmp(s.data, p + c->nd, sizeof payload) != 0) bad = (int)i;
    }
    wrtc_depacketizer_destroy(d);
    T_ASSERT(r, bad < 0, "%s: returned %d (frame of %zu bytes, keyframe %d)", bad >= 0 ? DESCRIPTORS[bad].name : "", ret, s.n, s.key);
}

void test_media_av1_aggregation(TestResult* r)
{
    char reason[256] = "";
    WrtcFrame s;
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int error = 0;
    /* o delimitador e a lista de tiles nao vao; obu_size sai; N no TU com sequence header; W = 0 */
    static const uint8_t tu[] = { 0x12, 0x00, 0x42, 0x01, 0x77, 0x0A, 0x03, 0xA1, 0xA2, 0xA3, 0x32, 0x05, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5 };
    static const uint8_t expected[] = { 0x08, 0x04, 0x08, 0xA1, 0xA2, 0xA3, 0x06, 0x30, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5 };
    static const uint8_t return_tu[] = { 0x12, 0x00, 0x0A, 0x03, 0xA1, 0xA2, 0xA3, 0x32, 0x05, 0xB1, 0xB2, 0xB3, 0xB4, 0xB5 };
    wrtc_packetizer_init(x->e, WRTC_FMT_AV1, 1200);
    new_depack(&x->d, WRTC_FMT_AV1, 0);
    packets_clear();
    if (packetize(x->e, tu, sizeof tu, 0, 0, reason, sizeof reason) != 1 || g_tam[0] != sizeof expected || memcmp(pac(0), expected, sizeof expected) != 0) error = 1;
    else if (wrtc_depacketizer_put(x->d, 1, 0, 1, pac(0), g_tam[0], &s) != 1 || !s.key || s.n != sizeof return_tu || memcmp(s.data, return_tu, sizeof return_tu) != 0) error = 2;
    /* W = 3 com OBU de extensao e OBU que ja traz obu_size; depois um OBU em dois pacotes (Y/Z) */
    static const uint8_t w3[] = { 0x38, 0x03, 0x08, 0xA1, 0xA2, 0x03, 0x1C, 0x08, 0xB1, 0x22, 0x02, 0xC1, 0xC2 };
    static const uint8_t w3_return[] = { 0x12, 0x00, 0x0A, 0x02, 0xA1, 0xA2, 0x1E, 0x08, 0x01, 0xB1, 0x22, 0x02, 0xC1, 0xC2 };
    if (!error && (wrtc_depacketizer_put(x->d, 2, 3000, 1, w3, sizeof w3, &s) != 1 || !s.key || s.n != sizeof w3_return || memcmp(s.data, w3_return, sizeof w3_return) != 0)) error = 3;
    static const uint8_t f1[] = { 0x50, 0x30, 0xD1, 0xD2 }, f2[] = { 0x90, 0xD3, 0xD4, 0xD5, 0xD6 };
    static const uint8_t f_return[] = { 0x12, 0x00, 0x32, 0x06, 0xD1, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6 };
    if (!error && wrtc_depacketizer_put(x->d, 3, 6000, 0, f1, sizeof f1, &s) != 0) error = 4;
    if (!error && (wrtc_depacketizer_put(x->d, 4, 6000, 1, f2, sizeof f2, &s) != 1 || s.key || s.n != sizeof f_return || memcmp(s.data, f_return, sizeof f_return) != 0)) error = 5;
    /* fragmentacao do quadro-chave da amostra: Z de cada pacote = Y do anterior, N so no primeiro */
    if (!error)
    {
        x->a = sample_read(WRTC_FMT_AV1);
        if (!x->a) error = 6;
    }
    if (!error)
    {
        wrtc_packetizer_init(x->e, WRTC_FMT_AV1, 100);
        packets_clear();
        int k = packetize(x->e, x->a->q[0], x->a->tq[0], 0, 0, reason, sizeof reason);
        if (k < 10) error = 7;
        for (int j = 0; j < k && !error; j++)
        {
            uint8_t a = pac(j)[0];
            int z = a >> 7, y = (a >> 6) & 1, w = (a >> 4) & 3, nn = (a >> 3) & 1;
            int y_ant = j ? (pac(j - 1)[0] >> 6) & 1 : 0;
            if (w != 0 || nn != (j == 0) || z != y_ant || (j == k - 1 && y)) error = 8;
        }
    }
    ctx_free(x);
    T_ASSERT(r, !error, "step %d %s", error, reason);
}

/* ================================================================== perda e quadros quebrados */

static void body_loss(TestResult* r, Ctx* x, WrtcFormat f, int opcao)
{
    char reason[256];
    int ini[31], entregue[30];
    (void)opcao;
    x->a = sample_read(f);
    T_ASSERT(r, x->a != NULL && x->a->nq == 30, "sample %s", file_sample(f));
    wrtc_packetizer_init(x->e, f, 300);
    packets_clear();
    for (int k = 0; k < 30; k++)
    {
        ini[k] = g_np;
        T_ASSERT(r, packetize(x->e, x->a->q[k], x->a->tq[k], 0, k, reason, sizeof reason) >= 2, "%s frame %d: %s", name_fmt(f), k, reason);
    }
    ini[30] = g_np;
    /* perde o ultimo pacote do quadro 5, o quadro 17 inteiro e o segundo pacote do 20 */
    int lose1 = ini[6] - 1, lose2 = ini[20] + 1, n17 = ini[18] - ini[17];
    T_ASSERT(r, new_depack(&x->d, f, 0) != NULL, "desempacotador");
    memset(entregue, 0, sizeof entregue);
    for (int j = 0; j < g_np; j++)
    {
        if (j == lose1 || j == lose2 || g_qd[j] == 17) continue;
        WrtcFrame s;
        int pr = wrtc_depacketizer_put(x->d, (uint16_t)(40000 + j), (uint32_t)g_qd[j] * 3000u, g_ult[j], pac(j), g_tam[j], &s);
        T_ASSERT(r, pr >= 0, "%s: packet %d (frame %d) refused: %d", name_fmt(f), j, g_qd[j], pr);
        if (pr == 1)
        {
            T_ASSERT(r, s.ts == (uint32_t)g_qd[j] * 3000u, "%s: frame delivered with the wrong ts", name_fmt(f));
            T_ASSERT(r, same_frame(f, x->a->q[g_qd[j]], x->a->tq[g_qd[j]], s.data, s.n, reason, sizeof reason), "%s frame %d: %s", name_fmt(f), g_qd[j], reason);
            entregue[g_qd[j]] = 1;
        }
        int request = wrtc_depacketizer_request_keyframe(x->d);
        if (j == lose1 + 1 || j == lose2 + 1 || j == ini[18]) T_ASSERT(r, request, "%s: the loss before packet %d did not request a keyframe", name_fmt(f), j);
        if (g_qd[j] >= 15 && g_qd[j] < 17) T_ASSERT(r, !request, "%s: requested a keyframe at frame %d, after the keyframe", name_fmt(f), g_qd[j]);
    }
    for (int k = 0; k < 30; k++)
    {
        int expected = k < 5 || k == 15 || k == 16;
        T_ASSERT(r, entregue[k] == expected, "%s: frame %d %s", name_fmt(f), k, expected ? "was not delivered" : "was delivered (it depends on what was lost)");
    }
    /* no AV1 o comeco de um quadro comum nao tem prova na carga (so o N do quadro-chave): o primeiro
     * quadro depois de cada lacuna (o 6 e o 18) sai como quebrado em vez de retido */
    const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(x->d);
    int broken_count = f == WRTC_FMT_AV1 ? 4 : 2;
    T_ASSERT(r, ct->losses == 2 + n17 && ct->broken_count == broken_count && ct->held == 22 - broken_count && ct->frames == 7 && ct->malformed == 0,
             "%s: %lld losses, %lld broken, %lld held, %lld frames, %lld malformed (expected %d, %d, %d, 7, 0)",
             name_fmt(f), ct->losses, ct->broken_count, ct->held, ct->frames, ct->malformed, 2 + n17, broken_count, 22 - broken_count);
}

void test_media_loss(TestResult* r)
{
    for (int i = 0; i < 5; i++)
    {
        run(r, body_loss, VIDEO[i], 0);
        if (!r->ok) return;
    }
}

void test_media_without_end(TestResult* r)
{
    char reason[256];
    WrtcFrame s;
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int error = 0;
    /* VP8: o quadro 1 sem o marcador no ultimo pacote nao sai; o 2 fica retido (depende do 1) */
    x->a = sample_read(WRTC_FMT_VP8);
    if (!x->a) error = 1;
    if (!error)
    {
        wrtc_packetizer_init(x->e, WRTC_FMT_VP8, 500);
        new_depack(&x->d, WRTC_FMT_VP8, 0);
        packets_clear();
        for (int k = 0; k < 3; k++) if (packetize(x->e, x->a->q[k], x->a->tq[k], 0, k, reason, sizeof reason) <= 0) error = 2;
        int left[3] = { 0, 0, 0 };
        for (int j = 0; j < g_np && !error; j++)
        {
            int marker = g_ult[j] && g_qd[j] != 1;
            if (wrtc_depacketizer_put(x->d, (uint16_t)j, (uint32_t)g_qd[j] * 3000u, marker, pac(j), g_tam[j], &s) == 1) left[g_qd[j]] = 1;
        }
        const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(x->d);
        if (!error && (!left[0] || left[1] || left[2] || ct->broken_count != 1 || ct->held != 1)) error = 3;
    }
    /* H.264: FU-A sem o fragmento final, com o marcador no penultimo: nao sai */
    if (!error)
    {
        static uint8_t q[4096];
        size_t n = build_nal(q, 0, 0x65, -1, 3001);
        wrtc_packetizer_init(x->e, WRTC_FMT_H264, 1200);
        new_depack(&x->d, WRTC_FMT_H264, 0);
        packets_clear();
        if (packetize(x->e, q, n, 0, 0, reason, sizeof reason) != 3) error = 4;
        else if (wrtc_depacketizer_put(x->d, 1, 0, 0, pac(0), g_tam[0], &s) != 0 || wrtc_depacketizer_put(x->d, 2, 0, 1, pac(1), g_tam[1], &s) != 0) error = 5;
        else if (wrtc_depacketizer_counters(x->d)->broken_count != 1 || !wrtc_depacketizer_request_keyframe(x->d)) error = 6;
    }
    ctx_free(x);
    T_ASSERT(r, !error, "step %d", error);
}

void test_media_padding(TestResult* r)
{
    char reason[256];
    WrtcFrame s;
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int error = 0, left = 0;
    x->a = sample_read(WRTC_FMT_VP8);
    if (!x->a) error = 1;
    if (!error)
    {
        wrtc_packetizer_init(x->e, WRTC_FMT_VP8, 300);
        new_depack(&x->d, WRTC_FMT_VP8, 0);
        packets_clear();
        int k = packetize(x->e, x->a->q[0], x->a->tq[0], 0, 0, reason, sizeof reason);
        uint16_t seq = 7;
        for (int j = 0; j < k && !error; j++)
        {
            if (j == 3 && wrtc_depacketizer_put(x->d, seq++, 0, 0, pac(j), 0, &s) != 0) error = 2;     /* sonda de banda no meio do quadro */
            int pr = wrtc_depacketizer_put(x->d, seq++, 0, g_ult[j], pac(j), g_tam[j], &s);
            if (pr < 0) error = 3;
            if (pr == 1) left = same_frame(WRTC_FMT_VP8, x->a->q[0], x->a->tq[0], s.data, s.n, reason, sizeof reason);
        }
        const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(x->d);
        if (!error && (!left || ct->losses != 0 || ct->packets != k + 1 || ct->frames != 1)) error = 4;
    }
    ctx_free(x);
    T_ASSERT(r, !error, "step %d (came %d)", error, left);
}

void test_media_late(TestResult* r)
{
    char reason[256];
    WrtcFrame s;
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int error = 0, left = 0;
    x->a = sample_read(WRTC_FMT_VP8);
    if (!x->a) error = 1;
    if (!error)
    {
        /* o pacote 2 chega de novo depois do 3, e um pacote antigo aparece no fim: os dois sao ignorados */
        wrtc_packetizer_init(x->e, WRTC_FMT_VP8, 300);
        new_depack(&x->d, WRTC_FMT_VP8, 0);
        packets_clear();
        int k = packetize(x->e, x->a->q[0], x->a->tq[0], 0, 0, reason, sizeof reason);
        for (int j = 0; j < k && !error; j++)
        {
            int pr = wrtc_depacketizer_put(x->d, (uint16_t)(65530 + j), 0, g_ult[j], pac(j), g_tam[j], &s);
            if (pr < 0) error = 2;
            if (pr == 1) left = same_frame(WRTC_FMT_VP8, x->a->q[0], x->a->tq[0], s.data, s.n, reason, sizeof reason);
            if (j == 3 && wrtc_depacketizer_put(x->d, 65532, 0, 0, pac(2), g_tam[2], &s) != 0) error = 3;
        }
        if (!error && wrtc_depacketizer_put(x->d, 65000, 0, 1, pac(0), g_tam[0], &s) != 0) error = 4;
        const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(x->d);
        if (!error && (!left || ct->late_count != 2 || ct->losses != 0 || ct->broken_count != 0 || ct->frames != 1)) error = 5;
    }
    ctx_free(x);
    T_ASSERT(r, !error, "step %d (came %d)", error, left);
}

void test_media_limit(TestResult* r)
{
    char reason[256];
    WrtcFrame s;
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int error = 0, refusals = 0, left[30];
    memset(left, 0, sizeof left);
    x->a = sample_read(WRTC_FMT_VP8);
    if (!x->a || x->a->tq[0] <= 7000 || x->a->tq[15] > 7000) error = 1;
    if (!error)
    {
        /* limite de 7000 bytes: o quadro-chave 0 (7873) nao cabe e e descartado; o 15 cabe */
        wrtc_packetizer_init(x->e, WRTC_FMT_VP8, 1200);
        new_depack(&x->d, WRTC_FMT_VP8, 7000);
        packets_clear();
        for (int k = 0; k < 30 && !error; k++) if (packetize(x->e, x->a->q[k], x->a->tq[k], 0, k, reason, sizeof reason) <= 0) error = 2;
        for (int j = 0; j < g_np && !error; j++)
        {
            int pr = wrtc_depacketizer_put(x->d, (uint16_t)j, (uint32_t)g_qd[j] * 3000u, g_ult[j], pac(j), g_tam[j], &s);
            if (pr == WRTC_ERROR_SUPPORT) refusals++;
            else if (pr < 0) error = 3;
            if (pr == 1) left[g_qd[j]] = 1;
        }
        for (int k = 0; k < 30 && !error; k++) if (left[k] != (k >= 15)) error = 4;
        const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(x->d);
        if (!error && (refusals != 1 || ct->broken_count != 1 || ct->held != 14 || ct->frames != 15)) error = 5;
    }
    ctx_free(x);
    T_ASSERT(r, !error, "step %d (%d refusals)", error, refusals);
}

/* ================================================================== malformados */

typedef struct Bad
{
    WrtcFormat f;
    const char* name;
    uint8_t     a[12];
    uint8_t     na;
    uint8_t     b[12];
    uint8_t     nb;
} Bad;

static const Bad BAD[] = {
    { WRTC_FMT_H264, "STAP-A with a size past the end",      { 0x78, 0x00, 0x05, 0x67, 0x42 }, 5, { 0 }, 0 },
    { WRTC_FMT_H264, "STAP-A with an empty NAL",                { 0x78, 0x00, 0x00, 0x67 }, 4, { 0 }, 0 },
    { WRTC_FMT_H264, "STAP-A without NAL",                      { 0x78 }, 1, { 0 }, 0 },
    { WRTC_FMT_H264, "STAP-A inside STAP-A",             { 0x78, 0x00, 0x02, 0x78, 0x11 }, 5, { 0 }, 0 },
    { WRTC_FMT_H264, "FU-A with S and E",                      { 0x7C, 0xC5, 0x11 }, 3, { 0 }, 0 },
    { WRTC_FMT_H264, "FU-A without the start",                   { 0x7C, 0x45, 0x11 }, 3, { 0 }, 0 },
    { WRTC_FMT_H264, "FU-A without data",                      { 0x7C, 0x85 }, 2, { 0 }, 0 },
    { WRTC_FMT_H264, "FU-A of STAP-A",                      { 0x7C, 0x98, 0x11 }, 3, { 0 }, 0 },
    { WRTC_FMT_H264, "FU-A that changes type",               { 0x7C, 0x85, 0x11 }, 3, { 0x7C, 0x41, 0x22 }, 3 },
    { WRTC_FMT_H264, "FU-A interrupted by a NAL",           { 0x7C, 0x85, 0x11 }, 3, { 0x41, 0x22 }, 2 },
    { WRTC_FMT_H264, "STAP-B",                              { 0x79, 0x00, 0x01, 0x00, 0x01, 0x41 }, 6, { 0 }, 0 },
    { WRTC_FMT_H264, "MTAP16",                              { 0x7A, 0x00, 0x01, 0x41 }, 4, { 0 }, 0 },
    { WRTC_FMT_H264, "FU-B",                                { 0x7D, 0x85, 0x00, 0x01, 0x11 }, 5, { 0 }, 0 },
    { WRTC_FMT_H264, "NAL type 0",                          { 0x60, 0x11 }, 2, { 0 }, 0 },
    { WRTC_FMT_H264, "NAL type 30",                         { 0x7E, 0x11 }, 2, { 0 }, 0 },
    { WRTC_FMT_H265, "AP with a size past the end",          { 0x60, 0x01, 0x00, 0x09, 0x40 }, 5, { 0 }, 0 },
    { WRTC_FMT_H265, "FU with S and E",                        { 0x62, 0x01, 0xD3, 0x11 }, 4, { 0 }, 0 },
    { WRTC_FMT_H265, "FU without the start",                     { 0x62, 0x01, 0x53, 0x11 }, 4, { 0 }, 0 },
    { WRTC_FMT_H265, "PACI",                                { 0x64, 0x01, 0x11 }, 3, { 0 }, 0 },
    { WRTC_FMT_H265, "only the NAL header",               { 0x26, 0x01 }, 2, { 0 }, 0 },
    { WRTC_FMT_VP8,  "PictureID cut",                   { 0x90, 0x80 }, 2, { 0 }, 0 },
    { WRTC_FMT_VP8,  "descriptor without payload",                 { 0x10 }, 1, { 0 }, 0 },
    { WRTC_FMT_VP8,  "continuation without the start",            { 0x00, 0x11, 0x22 }, 3, { 0 }, 0 },
    { WRTC_FMT_VP8,  "two starts in the same frame",        { 0x10, 0x10, 0x02, 0x00 }, 4, { 0x10, 0x55 }, 2 },
    { WRTC_FMT_VP9,  "descriptor without payload",                 { 0x88 }, 1, { 0 }, 0 },
    { WRTC_FMT_VP9,  "PictureID cut",                   { 0x80 }, 1, { 0 }, 0 },
    { WRTC_FMT_VP9,  "more than 3 P_DIFF",                    { 0xD8, 0x80, 0x01, 0x03, 0x03, 0x03, 0x11 }, 7, { 0 }, 0 },
    { WRTC_FMT_VP9,  "SS with truncated groups",               { 0x8A, 0x80, 0x01, 0x18, 0x01, 0x40, 0x00, 0xF0, 0x05 }, 9, { 0 }, 0 },
    { WRTC_FMT_VP9,  "continuation without the start",            { 0x84, 0x80, 0x01, 0x11 }, 4, { 0 }, 0 },
    { WRTC_FMT_AV1,  "Z at the start of the frame",               { 0x90, 0x11 }, 2, { 0 }, 0 },
    { WRTC_FMT_AV1,  "W = 2 with one element",               { 0x20, 0x02, 0x30, 0x11 }, 4, { 0 }, 0 },
    { WRTC_FMT_AV1,  "element past the end",                { 0x00, 0x05, 0x30, 0x11 }, 4, { 0 }, 0 },
    { WRTC_FMT_AV1,  "empty element",                      { 0x00, 0x00 }, 2, { 0 }, 0 },
    { WRTC_FMT_AV1,  "OBU with the forbidden bit",              { 0x10, 0xB0, 0x11 }, 3, { 0 }, 0 },
    { WRTC_FMT_AV1,  "obu_size differs from the element",      { 0x10, 0x32, 0x05, 0x11 }, 4, { 0 }, 0 },
    { WRTC_FMT_AV1,  "only the aggregation header",         { 0x00 }, 1, { 0 }, 0 },
    { WRTC_FMT_AV1,  "Y without the continuation (Z)",             { 0x40, 0x02, 0x30, 0x11 }, 4, { 0x00, 0x02, 0x30, 0x22 }, 4 },
};

void test_media_malformed(TestResult* r)
{
    char reason[256];
    WrtcFrame s;
    t_start(r);
    Ctx* x = ctx_create();
    T_ASSERT(r, x != NULL, "memory");
    int bad = -1, of_step = 0, ret = 0;
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0] && bad < 0; i++)
    {
        const Bad* c = &BAD[i];
        if (!new_depack(&x->d, c->f, 0)) { bad = (int)i; of_step = 1; break; }
        uint16_t seq = 500;
        if (c->nb && (ret = wrtc_depacketizer_put(x->d, seq++, 90, 0, c->a, c->na, &s)) != 0) { bad = (int)i; of_step = 2; break; }
        ret = c->nb ? wrtc_depacketizer_put(x->d, seq++, 90, 1, c->b, c->nb, &s) : wrtc_depacketizer_put(x->d, seq++, 90, 1, c->a, c->na, &s);
        const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(x->d);
        if (ret >= 0 || ct->frames != 0 || ct->malformed != 1) { bad = (int)i; of_step = 3; break; }
        /* depois do lixo, um quadro-chave bom sai normalmente */
        sample_free(x->a);
        x->a = sample_read(c->f);
        wrtc_packetizer_init(x->e, c->f, 1200);
        packets_clear();
        int k = x->a ? packetize(x->e, x->a->q[0], x->a->tq[0], 0, 0, reason, sizeof reason) : 0;
        int left = 0;
        for (int j = 0; j < k; j++) left |= wrtc_depacketizer_put(x->d, seq++, 3090, g_ult[j], pac(j), g_tam[j], &s) == 1;
        if (!left) { bad = (int)i; of_step = 4; break; }
    }
    ctx_free(x);
    T_ASSERT(r, bad < 0, "%s %s: step %d (returned %d)", bad >= 0 ? name_fmt(BAD[bad].f) : "", bad >= 0 ? BAD[bad].name : "", of_step, ret);
}

static uint32_t g_junk = 0x2B8u;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

/* Quadro entregue durante a corrupcao: estrutura minima (o conteudo pode estar adulterado). */
static int frame_are(WrtcFormat f, const WrtcFrame* q)
{
    WrtcUnit u[MAX_UN];
    if (!q->n || q->n > 4u * 1024 * 1024) return 0;
    if (f == WRTC_FMT_H264 || f == WRTC_FMT_H265)
    {
        int k = wrtc_nal_units(q->data, q->n, WRTC_INPUT_ANNEX_B, u, MAX_UN);
        return q->n >= 5 && memcmp(q->data, START4, 4) == 0 && (k > 0 || k == WRTC_ERROR_SUPPORT);
    }
    if (f == WRTC_FMT_AV1)
    {
        int k = wrtc_av1_obus(q->data, q->n, u, MAX_UN);
        return q->data[0] == 0x12 && q->data[1] == 0 && (k > 0 || k == WRTC_ERROR_SUPPORT);
    }
    return 1;
}

static void body_corrupted(TestResult* r, Ctx* x, WrtcFormat f, int opcao)
{
    char reason[256];
    (void)opcao;
    x->a = sample_read(f);
    T_ASSERT(r, x->a != NULL, "sample %s", file_sample(f));
    wrtc_packetizer_init(x->e, f, 1200);
    packets_clear();
    for (int k = 0; k < x->a->nq; k++) T_ASSERT(r, packetize(x->e, x->a->q[k], x->a->tq[k], 0, k, reason, sizeof reason) > 0, "%s", reason);
    T_ASSERT(r, new_depack(&x->d, f, 0) != NULL, "desempacotador");
    int deliveredCount = 0, refused_count = 0;
    uint16_t seq = 0;
    for (int it = 0; it < 8000; it++)
    {
        int j = it % g_np;
        size_t n = g_tam[j];
        uint8_t* b = x->tmp;
        memcpy(b, pac(j), n);
        switch (garbage() % 16)                                  /* 3 em 16 pacotes estragados */
        {
            case 0: n = garbage() % (n + 1); break;                                  /* corte */
            case 1: for (int t = 0; t < 1 + (int)(garbage() % 3); t++) b[garbage() % n] ^= (uint8_t)(1 + garbage() % 255); break;
            case 2: n = 1 + garbage() % 64; for (size_t i = 0; i < n; i++) b[i] = (uint8_t)garbage(); break;   /* lixo */
            default: break;                                                       /* intacto */
        }
        WrtcFrame s;
        uint32_t ts = (uint32_t)(it / g_np) * 90000u + (uint32_t)g_qd[j] * 3000u;
        int pr = wrtc_depacketizer_put(x->d, seq++, ts, g_ult[j], b, n, &s);
        if (pr < 0) refused_count++;
        if (pr == 1)
        {
            deliveredCount++;
            T_ASSERT(r, frame_are(f, &s), "%s: frame without structure delivered at iteration %d (%zu bytes)", name_fmt(f), it, s.n);
        }
        wrtc_depacketizer_request_keyframe(x->d);
    }
    T_ASSERT(r, deliveredCount > 0 && refused_count > 0, "%s: %d delivered, %d refused", name_fmt(f), deliveredCount, refused_count);
    if (verbose()) printf("  %s corrupted: %d frames delivered, %d payloads refused\n", name_fmt(f), deliveredCount, refused_count);
}

void test_media_corrupted(TestResult* r)
{
    for (int i = 0; i < 5; i++)
    {
        run(r, body_corrupted, VIDEO[i], 0);
        if (!r->ok) return;
    }
}

/* ================================================================== Chrome */

static void body_chrome(TestResult* r, Ctx* x, WrtcFormat f, int opcao)
{
    static const char* NOMES[] = { "", "h264", "h265", "vp8", "vp9", "av1" };
    const char* codec = NOMES[f];
    char reason[256];
    (void)opcao;
    x->cap = capture_read(codec);
    T_ASSERT(r, x->cap != NULL, "fixture test/data/rtp/chrome155_%s_capture.bin and _answer.sdp (generate with capture_rtp.py --codec %s)", codec, codec);
    T_ASSERT(r, x->cap->f == f, "the fixture answer has another codec");
    T_ASSERT(r, new_depack(&x->d, f, 0) && new_depack(&x->d2, f, 0), "desempacotadores");
    wrtc_packetizer_init(x->e, f, 1200);
    uint32_t ssrc = 0;
    int has = 0, marcadores = 0, frames = 0, first_key = -1;
    uint16_t seq2 = 0;
    size_t i = 0;
    WrtcRtp p;
    while (capture_next(x->cap, &i, &p))
    {
        if (p.pt != x->cap->pt_video) continue;
        if (!has) { has = 1; ssrc = p.ssrc; }
        if (p.ssrc != ssrc) continue;
        if (p.marker) marcadores++;
        WrtcFrame q;
        int pr = wrtc_depacketizer_put(x->d, p.seq, p.ts, p.marker, p.payload, p.n_payload, &q);
        T_ASSERT(r, pr >= 0, "Chrome packet seq %u refused: %d", p.seq, pr);
        if (pr != 1) continue;
        frames++;
        if (first_key < 0) first_key = q.key;
        T_ASSERT(r, frame_valid(f, q.data, q.n, q.key, reason, sizeof reason), "Chrome frame %d: %s", frames, reason);
        /* refeito pelo nosso empacotador e desempacotado de novo: o mesmo quadro */
        T_ASSERT(r, q.n <= TMP_CAP, "frame too large");
        memcpy(x->tmp, q.data, q.n);
        size_t n = q.n;
        int key = q.key, left = 0;
        packets_clear();
        int k = packetize(x->e, x->tmp, n, WRTC_INPUT_ANNEX_B, frames, reason, sizeof reason);
        T_ASSERT(r, k > 0, "Chrome frame %d in our packetizer: %s", frames, reason);
        for (int j = 0; j < k; j++)
        {
            int pr2 = wrtc_depacketizer_put(x->d2, seq2++, p.ts, g_ult[j], pac(j), g_tam[j], &q);
            T_ASSERT(r, pr2 >= 0, "rebuilt frame %d: packet %d refused (%d)", frames, j, pr2);
            left |= pr2 == 1;
        }
        T_ASSERT(r, left && q.key == key, "rebuilt frame %d: came out %d, keyframe %d/%d", frames, left, key, q.key);
        T_ASSERT(r, same_frame(f, x->tmp, n, q.data, q.n, reason, sizeof reason), "rebuilt frame %d: %s", frames, reason);
    }
    const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(x->d);
    T_ASSERT(r, frames >= 100 && frames == marcadores, "%d frames assembled for %d markers", frames, marcadores);
    T_ASSERT(r, first_key == 1, "Chrome's first frame is not a keyframe");
    T_ASSERT(r, ct->losses == 0 && ct->broken_count == 0 && ct->held == 0 && ct->malformed == 0,
             "%lld perdas, %lld quebrados, %lld retidos, %lld malformados", ct->losses, ct->broken_count, ct->held, ct->malformed);
    if (verbose()) printf("  Chrome %s: %lld packets, %d frames (%lld keyframes)\n", name_fmt(f), ct->packets, frames, ct->keys);
}

void test_media_chrome_vp8(TestResult* r)  { run(r, body_chrome, WRTC_FMT_VP8, 0); }
void test_media_chrome_vp9(TestResult* r)  { run(r, body_chrome, WRTC_FMT_VP9, 0); }
void test_media_chrome_h264(TestResult* r) { run(r, body_chrome, WRTC_FMT_H264, 0); }
void test_media_chrome_av1(TestResult* r)  { run(r, body_chrome, WRTC_FMT_AV1, 0); }

/* Duracao de um pacote Opus pelo TOC (RFC 6716 3.1 e 3.2), em decimos de ms; 0 se malformado. */
static int opus_duration(const uint8_t* p, size_t n)
{
    static const int SILK[4] = { 100, 200, 400, 600 }, CELT[4] = { 25, 50, 100, 200 };
    if (!n) return 0;
    int config = p[0] >> 3, c = p[0] & 3;
    int frame = config < 12 ? SILK[config & 3] : config < 16 ? ((config & 1) ? 200 : 100) : CELT[config & 3];
    if (c == 1 && (n - 1) % 2) return 0;                      /* dois quadros do mesmo tamanho */
    int k = c == 0 ? 1 : c < 3 ? 2 : (n >= 2 ? p[1] & 0x3F : 0);
    return k * frame;
}

static void body_chrome_opus(TestResult* r, Ctx* x, WrtcFormat f, int opcao)
{
    (void)f;
    (void)opcao;
    x->cap = capture_read("vp8");
    T_ASSERT(r, x->cap != NULL && x->cap->pt_audio >= 0, "fixture test/data/rtp/chrome155_vp8_* with Opus in the answer");
    T_ASSERT(r, new_depack(&x->d, WRTC_FMT_OPUS, 0) != NULL, "desempacotador");
    int packets = 0, frames = 0, modes[3] = { 0, 0, 0 }, has_ant = 0;
    uint16_t seq_ant = 0;
    uint32_t ts_ant = 0;
    size_t i = 0;
    WrtcRtp p;
    while (capture_next(x->cap, &i, &p))
    {
        if (p.pt != x->cap->pt_audio) continue;
        WrtcFrame q;
        int pr = wrtc_depacketizer_put(x->d, p.seq, p.ts, p.marker, p.payload, p.n_payload, &q);
        T_ASSERT(r, pr >= 0, "Opus packet seq %u refused: %d", p.seq, pr);
        if (!p.n_payload) continue;
        packets++;
        if (pr != 1) continue;
        frames++;
        T_ASSERT(r, q.n == p.n_payload && memcmp(q.data, p.payload, q.n) == 0 && q.ts == p.ts, "Opus frame differs from the payload");
        /* o Opus troca de modo (SILK, hibrido, CELT) sozinho; o que nao muda e 20 ms por pacote */
        int dur = opus_duration(q.data, q.n), config = q.data[0] >> 3;
        T_ASSERT(r, dur == 200, "Opus packet seq %u with %d.%d ms (TOC %02x)", p.seq, dur / 10, dur % 10, q.data[0]);
        modes[config < 12 ? 0 : config < 16 ? 1 : 2]++;
        if (has_ant && (uint16_t)(seq_ant + 1) == p.seq) T_ASSERT(r, p.ts - ts_ant == 960, "the Opus ts advanced %u (expected 960)", p.ts - ts_ant);
        has_ant = 1;
        seq_ant = p.seq;
        ts_ant = p.ts;
    }
    T_ASSERT(r, frames >= 250 && frames == packets, "%d Opus frames for %d packets", frames, packets);
    if (verbose()) printf("  Chrome Opus: %d frames (SILK %d, hybrid %d, CELT %d)\n", frames, modes[0], modes[1], modes[2]);
}

void test_media_chrome_opus(TestResult* r) { run(r, body_chrome_opus, WRTC_FMT_OPUS, 0); }

/* ================================================================== desempenho */

static void body_performance(TestResult* r, Ctx* x, WrtcFormat f, int opcao)
{
    char reason[256];
    (void)opcao;
    sample_free(x->a);
    x->a = sample_read(f);
    T_ASSERT(r, x->a != NULL, "sample %s", file_sample(f));
    wrtc_packetizer_init(x->e, f, 1200);
    T_ASSERT(r, new_depack(&x->d, f, 0) != NULL, "desempacotador");
    size_t bytes = 0;
    uint16_t seq = 0;
    int frames = 0, leftCount = 0;
    uint64_t t_emp = 0, t_depack = 0;
    for (int rodada = 0; rodada < 20; rodada++)
        for (int k = 0; k < x->a->nq; k++)
        {
            uint64_t t0 = wrtc_now_us();
            packets_clear();
            int np = packetize(x->e, x->a->q[k], x->a->tq[k], 0, k, reason, sizeof reason);
            uint64_t t1 = wrtc_now_us();
            T_ASSERT(r, np > 0, "%s", reason);
            WrtcFrame s;
            for (int j = 0; j < np; j++) leftCount += wrtc_depacketizer_put(x->d, seq++, (uint32_t)(rodada * 30 + k) * 3000u, g_ult[j], pac(j), g_tam[j], &s) == 1;
            t_emp += t1 - t0;
            t_depack += wrtc_now_us() - t1;
            bytes += x->a->tq[k];
            frames++;
        }
    double emp = (double)t_emp / frames, des = (double)t_depack / frames;
    if (verbose())
        printf("  %s: packetizes %.1f us and depacketizes %.1f us per frame (average of %zu bytes): %.0f and %.0f MB/s\n", name_fmt(f), emp, des,
               bytes / (size_t)frames, emp > 0 ? (double)bytes / (double)t_emp : 0.0, des > 0 ? (double)bytes / (double)t_depack : 0.0);
    T_ASSERT(r, leftCount == frames, "%d of %d frames came out", leftCount, frames);
    /* alarme de regressao grosseira, nao meta */
    T_ASSERT(r, emp < 5000.0 && des < 5000.0, "%s: more than 5 ms per frame (%.0f / %.0f us)", name_fmt(f), emp, des);
}

void test_media_performance(TestResult* r)
{
    for (int i = 0; i < 5; i++)
    {
        run(r, body_performance, VIDEO[i], 0);
        if (!r->ok) return;
    }
}
