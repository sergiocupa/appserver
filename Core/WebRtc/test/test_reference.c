//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Referencia (etapas 7.4 e 7.5): os formatos de carga conferidos contra uma
//  implementacao independente, o FFmpeg, nos dois sentidos.
//
//  FFmpeg -> nos: test/data/rtp_ref/<formato>.bin sao os pacotes que o muxer rtp do FFmpeg
//  fez do pivo (generate_rtp_ref.py, chamado pelo prepare_data.py: SSRC, sequencia e payload type
//  fixos, sequencia passando pela volta de 65535). O nosso desempacotador tem de devolver
//  exatamente os quadros do pivo: video por NAL (H.26x), por OBU (AV1) ou byte a byte (VP8,
//  VP9), como no grupo Midia; Opus pacote a pacote; G.711 a soma das cargas.
//
//  Nos -> FFmpeg: o nosso empacotador faz os pacotes do mesmo pivo, gravados em
//  test/data/generated/ours_<formato>.bin, e o check_packetization.py manda cada arquivo por
//  UDP ao FFmpeg (com um SDP) e confere que o que ele remonta e o pivo (H.264, H.265, VP8, AV1
//  e Opus; o VP9 fica de fora porque o FFmpeg nao remonta VP9 de RTP, ver o script).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "test_samples.h"
#include "media/wrtc_format.h"
#include "rtp/wrtc_rtp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEQ_INITIAL 65500          /* o mesmo do generate_rtp_ref.py */
#define LOAD_MAX   1188           /* pkt_size 1200 do FFmpeg menos o cabecalho de 12 bytes */
#define MAX_AUDIO   512

typedef struct Ref
{
    const char* name;
    WrtcFormat f;
    uint8_t     pt;
    uint32_t    ssrc;
} Ref;

/* a mesma tabela do generate_rtp_ref.py */
static const Ref REFS[] = {
    { "h264", WRTC_FMT_H264, 96,  0x52450001u }, { "h265", WRTC_FMT_H265, 97,  0x52450002u },
    { "vp8",  WRTC_FMT_VP8,  98,  0x52450003u }, { "vp9",  WRTC_FMT_VP9,  99,  0x52450004u },
    { "av1",  WRTC_FMT_AV1,  100, 0x52450005u }, { "opus", WRTC_FMT_OPUS, 111, 0x52450006u },
    { "pcmu", WRTC_FMT_G711, 0,   0x52450007u }, { "pcma", WRTC_FMT_G711, 8,   0x52450008u },
};

static const Ref* ref_of(const char* name)
{
    for (size_t i = 0; i < sizeof REFS / sizeof REFS[0]; i++) if (strcmp(REFS[i].name, name) == 0) return &REFS[i];
    return NULL;
}

/* Proximo registro 'R' do arquivo (o formato das capturas): 1 e o pacote em p; 0 no fim. */
static int next_value(const uint8_t* b, size_t n, size_t* i, WrtcRtp* p, int* error)
{
    *error = 0;
    while (*i + 3 <= n)
    {
        char type = (char)b[*i];
        size_t t = ((size_t)b[*i + 1] << 8) | b[*i + 2];
        if (*i + 3 + t > n) { *error = 1; return 0; }
        const uint8_t* d = b + *i + 3;
        *i += 3 + t;
        if (type != 'R') continue;
        if (wrtc_rtp_read(p, d, t) != WRTC_OK) { *error = 2; return 0; }
        return 1;
    }
    return 0;
}

/* ================================================================== FFmpeg -> nos */

/* Pacotes de audio do pivo Opus: tamanho de 4 bytes (little-endian) + carga. */
static int pivo_opus(const uint8_t* b, size_t n, const uint8_t** p, size_t* tp, int cap)
{
    int k = 0;
    size_t i = 0;
    while (i + 4 <= n && k < cap)
    {
        size_t t = (size_t)b[i] | ((size_t)b[i + 1] << 8) | ((size_t)b[i + 2] << 16) | ((size_t)b[i + 3] << 24);
        if (i + 4 + t > n) return -1;
        p[k] = b + i + 4;
        tp[k++] = t;
        i += 4 + t;
    }
    return i == n ? k : -1;
}

static void of_ffmpeg(TestResult* r, const char* name)
{
    char arq[96], reason[256];
    const Ref* ref = ref_of(name);
    size_t n = 0, np = 0;
    t_start(r);
    snprintf(arq, sizeof arq, "rtp_ref/%s.bin", name);
    uint8_t* b = (uint8_t*)wrtc_test_read_data(arq, &n);
    T_ASSERT(r, b != NULL, "test/data/%s (prepare_data.py)", arq);
    Sample* a = NULL;
    uint8_t* pivo = NULL;
    size_t npivo = 0;
    const uint8_t* ap[MAX_AUDIO];
    size_t atp[MAX_AUDIO];
    int na = 0;
    if (ref->f == WRTC_FMT_OPUS || ref->f == WRTC_FMT_G711)
    {
        snprintf(arq, sizeof arq, "rtp_ref/%s_pivot.%s", name, ref->f == WRTC_FMT_OPUS ? "bin" : "raw");
        pivo = (uint8_t*)wrtc_test_read_data(arq, &npivo);
        if (pivo && ref->f == WRTC_FMT_OPUS) na = pivo_opus(pivo, npivo, ap, atp, MAX_AUDIO);
    }
    else a = sample_read(ref->f);
    WrtcDepacketizer* d = wrtc_depacketizer_create(ref->f, 0);
    size_t i = 0, pos_g711 = 0;
    int frames = 0, error = 0, ok = d && (a || (pivo && na >= 0));
    if (!ok) snprintf(reason, sizeof reason, "pivot of %s or depacketizer", name);
    WrtcRtp p;
    while (ok && next_value(b, n, &i, &p, &error))
    {
        np++;
        if (p.pt != ref->pt || p.ssrc != ref->ssrc) { snprintf(reason, sizeof reason, "packet %zu with PT %u and SSRC %08x", np, p.pt, p.ssrc); ok = 0; break; }
        if (np == 1 && p.seq != SEQ_INITIAL) { snprintf(reason, sizeof reason, "sequence starts at %u", p.seq); ok = 0; break; }
        WrtcFrame q;
        int pr = wrtc_depacketizer_put(d, p.seq, p.ts, p.marker, p.payload, p.n_payload, &q);
        if (pr < 0) { snprintf(reason, sizeof reason, "packet seq %u refused (%d)", p.seq, pr); ok = 0; break; }
        if (pr != 1) continue;
        if (ref->f == WRTC_FMT_G711)
        {
            if (pos_g711 + q.n > npivo || memcmp(pivo + pos_g711, q.data, q.n) != 0)
            { snprintf(reason, sizeof reason, "G.711: payload of packet %zu differs from the pivot at byte %zu", np, pos_g711); ok = 0; break; }
            pos_g711 += q.n;
        }
        else if (ref->f == WRTC_FMT_OPUS)
        {
            if (frames >= na || q.n != atp[frames] || memcmp(q.data, ap[frames], q.n) != 0)
            { snprintf(reason, sizeof reason, "Opus: packet %d differs from the pivot", frames); ok = 0; break; }
        }
        else
        {
            if (frames >= a->nq) { snprintf(reason, sizeof reason, "extra frames: %d", frames + 1); ok = 0; break; }
            if (frames == 0 && !q.key) { snprintf(reason, sizeof reason, "the first frame did not come out as a keyframe"); ok = 0; break; }
            char m[200];
            if (!same_frame(ref->f, a->q[frames], a->tq[frames], q.data, q.n, m, sizeof m))
            { snprintf(reason, sizeof reason, "frame %d: %s", frames, m); ok = 0; break; }
        }
        frames++;
    }
    if (ok && error) { snprintf(reason, sizeof reason, "malformed packet file (%d)", error); ok = 0; }
    if (ok)
    {
        const WrtcDepacketizerCounters* ct = wrtc_depacketizer_counters(d);
        int expected = a ? a->nq : ref->f == WRTC_FMT_OPUS ? na : -1;
        if (expected >= 0 && frames != expected) { snprintf(reason, sizeof reason, "%d frames for %d of the pivot", frames, expected); ok = 0; }
        else if (ref->f == WRTC_FMT_G711 && pos_g711 != npivo) { snprintf(reason, sizeof reason, "G.711: %zu of %zu bytes of the pivot", pos_g711, npivo); ok = 0; }
        else if (ct->losses || ct->broken_count || ct->held || ct->malformed || ct->late_count)
        { snprintf(reason, sizeof reason, "%lld perdas, %lld quebrados, %lld retidos, %lld malformados, %lld atrasados",
                   ct->losses, ct->broken_count, ct->held, ct->malformed, ct->late_count); ok = 0; }
    }
    wrtc_depacketizer_destroy(d);
    sample_free(a);
    free(pivo);
    free(b);
    T_ASSERT(r, ok, "FFmpeg %s (%zu packets): %s", name, np, reason);
}

void test_ref_h264_of_ffmpeg(TestResult* r) { of_ffmpeg(r, "h264"); }
void test_ref_h265_of_ffmpeg(TestResult* r) { of_ffmpeg(r, "h265"); }
void test_ref_vp8_of_ffmpeg(TestResult* r)  { of_ffmpeg(r, "vp8"); }
void test_ref_vp9_of_ffmpeg(TestResult* r)  { of_ffmpeg(r, "vp9"); }
void test_ref_av1_of_ffmpeg(TestResult* r)  { of_ffmpeg(r, "av1"); }
void test_ref_opus_of_ffmpeg(TestResult* r) { of_ffmpeg(r, "opus"); }
void test_ref_pcmu_of_ffmpeg(TestResult* r) { of_ffmpeg(r, "pcmu"); }
void test_ref_pcma_of_ffmpeg(TestResult* r) { of_ffmpeg(r, "pcma"); }

/* ================================================================== nos -> FFmpeg */

/* Grava test/data/generated/ours_<nome>.bin com os pacotes do nosso empacotador sobre o pivo.
 * Relogio: 90 kHz a 30 quadros/s no video, 960 por pacote no Opus. 1 se gravou; 0 com o motivo. */
static int record_our(const Ref* ref, char* reason, size_t cap)
{
    static uint8_t payload[LOAD_MAX + 16], packet[LOAD_MAX + 64];
    char path[1024];
    snprintf(path, sizeof path, "%s/test/data/generated/ours_%s.bin", WEBRTC_ROOT, ref->name);
    Sample* a = NULL;
    uint8_t* pivo = NULL;
    size_t npivo = 0;
    const uint8_t* ap[MAX_AUDIO];
    size_t atp[MAX_AUDIO];
    int nq = 0;
    if (ref->f == WRTC_FMT_OPUS)
    {
        pivo = (uint8_t*)wrtc_test_read_data("rtp_ref/opus_pivot.bin", &npivo);
        nq = pivo ? pivo_opus(pivo, npivo, ap, atp, MAX_AUDIO) : -1;
    }
    else
    {
        a = sample_read(ref->f);
        if (a) { nq = a->nq; for (int k = 0; k < nq; k++) { ap[k] = a->q[k]; atp[k] = a->tq[k]; } }
    }
    FILE* f = nq > 0 ? fopen(path, "wb") : NULL;
    int ok = f != NULL;
    if (!ok) snprintf(reason, cap, "pivot of %s or %.200s", ref->name, path);
    WrtcPacketizer e;
    wrtc_packetizer_init(&e, ref->f, LOAD_MAX);
    uint16_t seq = SEQ_INITIAL;
    for (int k = 0; ok && k < nq; k++)
    {
        if (wrtc_packetizer_frame(&e, ap[k], atp[k], WRTC_INPUT_ANNEX_B) != WRTC_OK) { snprintf(reason, cap, "frame %d did not packetize", k); ok = 0; break; }
        int last = 0;
        while (ok && !last)
        {
            int m = wrtc_packetizer_next(&e, payload, sizeof payload, &last);
            if (m <= 0) { snprintf(reason, cap, "frame %d: wrtc_packetizer_next returned %d", k, m); ok = 0; break; }
            WrtcRtp p;
            memset(&p, 0, sizeof p);
            p.pt = ref->pt;
            p.ssrc = ref->ssrc;
            p.seq = seq++;
            p.ts = (uint32_t)k * (ref->f == WRTC_FMT_OPUS ? 960u : 3000u);
            p.marker = (uint8_t)(ref->f == WRTC_FMT_OPUS ? 0 : last);
            p.payload = payload;
            p.n_payload = (size_t)m;
            int t = wrtc_rtp_write(&p, packet, sizeof packet);
            if (t <= 0) { snprintf(reason, cap, "RTP did not write (%d)", t); ok = 0; break; }
            uint8_t cab[3] = { 'R', (uint8_t)(t >> 8), (uint8_t)t };
            ok = fwrite(cab, 1, 3, f) == 3 && fwrite(packet, 1, (size_t)t, f) == (size_t)t;
            if (!ok) snprintf(reason, cap, "writing of %.200s", path);
        }
    }
    if (f) ok = fclose(f) == 0 && ok;
    sample_free(a);
    free(pivo);
    return ok;
}

void test_ref_ffmpeg_read_o_our(TestResult* r)
{
    /* sem VP9: o FFmpeg desta geracao nao remonta VP9 de RTP nem com os pacotes dele mesmo
     * (ver check_packetization.py); o VP9 fica no Vp9DoFfmpeg e nas capturas do Chrome */
    static const char* NOMES[] = { "h264", "h265", "vp8", "av1", "opus" };
    char reason[256], command[1400];
    t_start(r);
    for (size_t i = 0; i < sizeof NOMES / sizeof NOMES[0]; i++)
        T_ASSERT(r, record_our(ref_of(NOMES[i]), reason, sizeof reason), "%s: %s", NOMES[i], reason);
#ifdef _WIN32
    const char* py = "python";
#else
    const char* py = "python3";
#endif
    int n = snprintf(command, sizeof command, "%s \"%s/test/tools/check_packetization.py\"", py, WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "command does not fit");
    int rc = system(command);
    T_ASSERT(r, rc == 0, "FFmpeg did not rebuild the pivot from our packets (code %d; details in the output of check_packetization.py)", rc);
}
