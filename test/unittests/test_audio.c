//  Escada de audio do HLS e do DASH (RELEASE.html, item 2.2.3).
//
//  Decidido pelo dono do projeto em 2026-10-14: duas faixas AAC -- 128 kbps (AAC-LC) para as
//  pistas maiores e 64 kbps (HE-AAC) para as de 240p e 144p --, copia sem recodificar quando o AAC
//  da fonte ja cabe na faixa, e aviso (o video segue sem audio) quando a fonte tem audio que nao e
//  AAC. Antes o AAC da fonte ia copiado numa faixa so para todas as pistas: os 260 kbps de uma
//  fonte eram metade da banda da pista de 144p.
//
//  Fonte: video sintetico (quadros crus) com AAC de verdade (fonte_sintetica_aac), no bitrate que
//  cada caso precisa. A sincronia e conferida decodificando o audio de SAIDA e comparando com o PCM
//  que gerou a fonte: o deslocamento achado pela correlacao tem de ser de no maximo 2 amostras.

#include "tests.h"
#include "synthetic_source.h"
#include "media_codec.h"
#include "sync_gateway.h"
#include "frag_process.h"
#include "mp4_timing.h"
#include "gw_path.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FOLDER_AUDIO t_tmp("audio")   /* por processo no CTest (ctest_core.h) */
#define SEG_FRAMES 96                     // 4 s a 24 qps
#define SAMPLES_4S (4 * SOURCE_SYNTH_RATE)

typedef struct { int error, ready, warnings; char msg[300], warning[300]; } EvAud;

static void on_event_aud(void* user, const GwEvent* e)
{
    EvAud* ev = (EvAud*)user;
    if (e->Kind == GW_EV_ERROR) { ev->error = 1; if (!ev->msg[0] && e->Message) snprintf(ev->msg, sizeof(ev->msg), "%s", e->Message); }
    if (e->Kind == GW_EV_WARNING) { ev->warnings++; if (!ev->warning[0] && e->Message) snprintf(ev->warning, sizeof(ev->warning), "%s", e->Message); }
    if (e->Kind == GW_EV_DONE) ev->ready = 1;
}

static void on_frag_aud(void* user, const FragRun* run, const GwEvent* e) { (void)run; on_event_aud(user, e); }

static unsigned char* nread(const char* dir, const char* name, long* n)
{
    char p[900]; FILE* f; unsigned char* d;
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    f = fopen(p, "rb"); *n = 0;
    if (!f) return 0;
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    d = (unsigned char*)malloc((size_t)*n + 1);
    if (d && fread(d, 1, (size_t)*n, f) != (size_t)*n) { free(d); d = 0; }
    if (d) d[*n] = 0;
    fclose(f);
    return d;
}

static int exists(const char* dir, const char* name) { char p[900]; if (snprintf(p, sizeof(p), "%s/%s", dir, name) >= (int)sizeof(p)) return 0; return gw_file_exists(p); }

static uint32_t be32(const unsigned char* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static long find(const unsigned char* d, long n, const char* type, long from)
{
    for (long i = from; i + 4 <= n; i++) if (!memcmp(d + i, type, 4)) return i;
    return -1;
}

// Linha da playlist mestre que comeca por 'ini' e contem 'tem' (0 = qualquer).
static int line_with(const char* txt, const char* ini, const char* has1, const char* has2)
{
    for (const char* l = txt; l && *l; )
    {
        const char* end = strchr(l, '\n'); size_t n = end ? (size_t)(end - l) : strlen(l);
        char b[600]; if (n >= sizeof(b)) n = sizeof(b) - 1; memcpy(b, l, n); b[n] = 0;
        if (!strncmp(b, ini, strlen(ini)) && (!has1 || strstr(b, has1)) && (!has2 || strstr(b, has2))) return 1;
        l = end ? end + 1 : 0;
    }
    return 0;
}

// A variante (EXT-X-STREAM-INF) cuja playlist e '<pista>.m3u8' anuncia este grupo e este codec?
static int variant(const char* master, const char* rendition, const char* group, const char* codec)
{
    char target[64]; snprintf(target, sizeof(target), "\n%s.m3u8", rendition);
    const char* p = strstr(master, target);
    if (!p) return 0;
    const char* ini = p; while (ini > master && ini[-1] != '\n') ini--;   // inicio da linha do STREAM-INF
    if (ini > master) { ini--; while (ini > master && ini[-1] != '\n') ini--; }
    char l[600]; size_t n = (size_t)(p - ini); if (n >= sizeof(l)) n = sizeof(l) - 1; memcpy(l, ini, n); l[n] = 0;
    return strstr(l, group) && strstr(l, codec);
}

// Tipo de objeto do AudioSpecificConfig gravado no init (esds, DecSpecificInfo).
static int aot_of_init(const char* dir, const char* name)
{
    long n; unsigned char* d = nread(dir, name, &n); int aot = -1;
    long e = d ? find(d, n, "esds", 0) : -1;
    if (e >= 0)
        for (long i = e + 8; i + 2 < n && i < e + 80; i++)
            if (d[i] == 0x05) { long j = i + 1; while (j < n && (d[j] & 0x80)) j++; if (j + 1 < n) aot = d[j + 1] >> 3; break; }
    free(d);
    return aot;
}

typedef struct { int n; long long bytes; double dur_s; } Track;

// Soma dos segmentos <prefixo>-N.m4s (tamanho e duracao, da tfdt/trun) -- o que o player baixa.
static void measure_track(const char* dir, const char* prefix, int scale, Track* f)
{
    memset(f, 0, sizeof(*f));
    for (int k = 0; k < 1000; k++)
    {
        char name[96]; long n; unsigned char* d;
        snprintf(name, sizeof(name), "%s-%d.m4s", prefix, k);
        d = nread(dir, name, &n);
        if (!d) break;
        long t = find(d, n, "trun", 0);
        if (t >= 0 && t + 16 <= n)
        {
            uint32_t fl = be32(d + t + 4) & 0xFFFFFF, cnt = be32(d + t + 8);
            long p = t + 12 + ((fl & 1) ? 4 : 0) + ((fl & 4) ? 4 : 0);
            for (uint32_t i = 0; i < cnt && p + 4 <= n; i++)
            {
                if (fl & 0x100) { f->dur_s += (double)be32(d + p) / scale; p += 4; }
                if (fl & 0x200) p += 4;
                if (fl & 0x400) p += 4;
                if (fl & 0x800) p += 4;
            }
        }
        f->bytes += n; f->n++;
        free(d);
    }
}

// Decodifica a faixa de saida (init + segmentos) e poe o PCM no tempo de cada amostra (tfdt +
// duracoes). 'pcm' tem AMOSTRAS_4S amostras por canal, estereo.
static int decode_track(const char* dir, const char* prefix, float* pcm, long long* first_t)
{
    char name[96]; long n; unsigned char* d; int frames = 0;
    MediaDecoder* dec = media_decoder_open(MEDIA_CODEC_AAC);
    *first_t = -1;
    snprintf(name, sizeof(name), "init-%s.mp4", prefix);
    d = nread(dir, name, &n);
    if (!dec || !d) { if (dec) dec->Close(dec); free(d); return -1; }
    {
        long e = find(d, n, "esds", 0), i; MediaPacket cfg; int ok = 0;
        for (i = e + 8; e >= 0 && i + 2 < n && i < e + 80; i++)
            if (d[i] == 0x05) { long j = i + 1; int sz = 0; while (j < n && (d[j] & 0x80)) { sz = (sz << 7) | (d[j] & 0x7F); j++; } sz = (sz << 7) | (d[j] & 0x7F);
                                memset(&cfg, 0, sizeof(cfg)); cfg.Data = d + j + 1; cfg.Size = sz; ok = dec->SendPacket(dec, &cfg) == 0; break; }
        free(d);
        if (!ok) { dec->Close(dec); return -1; }
    }
    for (int k = 0; k < 1000; k++)
    {
        snprintf(name, sizeof(name), "%s-%d.m4s", prefix, k);
        d = nread(dir, name, &n);
        if (!d) break;
        long tf = find(d, n, "tfdt", 0), tr = find(d, n, "trun", 0), moof = find(d, n, "moof", 0) - 4;
        if (tf >= 0 && tr >= 0 && moof >= 0)
        {
            long long t = ((long long)be32(d + tf + 8) << 32) | be32(d + tf + 12);
            uint32_t fl = be32(d + tr + 4) & 0xFFFFFF, cnt = be32(d + tr + 8);
            long datum = moof + (long)be32(d + tr + 12), p = tr + 16 + ((fl & 4) ? 4 : 0);
            if (*first_t < 0) *first_t = t;
            for (uint32_t i = 0; i < cnt && p + 12 <= n; i++)
            {
                uint32_t dur = be32(d + p), tam = be32(d + p + 4); p += 12 + ((fl & 0x800) ? 4 : 0);
                MediaPacket q; MediaFrame o;
                memset(&q, 0, sizeof(q)); q.Data = d + datum; q.Size = (int)tam;
                if (datum + (long)tam <= n && dec->SendPacket(dec, &q) == 0 && dec->ReceiveFrame(dec, &o) == 1 && o.Channels == 2)
                    for (int s = 0; s < o.PcmSamples; s++)
                    { long long at = t + s; if (at >= 0 && at < SAMPLES_4S) { pcm[2 * at] = o.Pcm[2 * s]; pcm[2 * at + 1] = o.Pcm[2 * s + 1]; } }
                datum += tam; t += dur; frames++;
            }
        }
        free(d);
    }
    dec->Close(dec);
    return frames;
}

// Deslocamento (amostras) entre o PCM da fonte e o de saida, pela correlacao no trecho 1 s..3 s.
static int offset(const float* output, double* corr)
{
    int16_t* ref = (int16_t*)malloc(sizeof(int16_t) * 2 * SAMPLES_4S); int best = 0; double m = -2;
    if (!ref) return 99999;
    source_synthetic_pcm(ref, 0, SAMPLES_4S);
    for (int lag = -4000; lag <= 4000; lag++)
    {
        double s = 0, ea = 0, eb = 0;
        for (int i = SOURCE_SYNTH_RATE; i < 3 * SOURCE_SYNTH_RATE; i += 2)
        { int j = i + lag; if (j < 0 || j >= SAMPLES_4S) continue; double x = ref[2 * i], y = output[2 * j]; s += x * y; ea += x * x; eb += y * y; }
        double c = (ea > 0 && eb > 0) ? s / sqrt(ea * eb) : 0;
        if (c > m) { m = c; best = lag; }
    }
    free(ref); *corr = m;
    return best;
}

static const PipeTrack LADDER_3[3] = { { 640, 360, 600000, 0, "360p" }, { 426, 240, 300000, 0, "240p" }, { 256, 144, 200000, 0, "144p" } };

static void profile_ladder(MediaProfile* p, Container c, MediaCodec v, int source_bps)
{
    memset(p, 0, sizeof(*p));
    p->Container = c; p->VideoCodec = v; p->AudioCodec = c == CONT_DASH_WEBM ? MEDIA_CODEC_OPUS : MEDIA_CODEC_AAC;
    p->SegmentMs = 2000; p->Mode = GW_VOD; p->Renditions = LADDER_3; p->RenditionCount = 3;
    p->AudioMainBps = FRAG_AUDIO_BPS; p->AudioLowBps = FRAG_AUDIO_LOW_BPS; p->AudioLowSide = FRAG_AUDIO_LOW_SIDE; p->AudioSourceBps = source_bps;
}

static int prepare(const char* sub, int source_bps, Container c, MediaCodec v, char* dir, int dir_tam, EvAud* ev)
{
    MediaSource* src = source_synthetic_aac(640, 360, 24, SEG_FRAMES, source_bps);
    MediaProfile p; GwFeedback fb; int rc;
    snprintf(dir, (size_t)dir_tam, "%s/%s", FOLDER_AUDIO, sub);
    gw_rmtree(dir); gw_mkdir_p(dir);
    memset(ev, 0, sizeof(*ev));
    if (!src) { snprintf(ev->msg, sizeof(ev->msg), "no AAC encoder to build the source"); return -100; }
    profile_ladder(&p, c, v, source_bps);
    memset(&fb, 0, sizeof(fb)); fb.Fn = on_event_aud; fb.User = ev;
    rc = gateway_run(src, &p, dir, &fb, 0);
    src->Close(src);
    return rc;
}

// ---- Audio.TwoRenditionsInTheHlsLadder -------------------------------------------------------------
// Fonte com AAC a 192 kbps (nao cabe em faixa nenhuma): AAC-LC a 128 kbps para a 360p e HE-AAC a
// 64 kbps para a 240p e a 144p, cada uma no seu grupo do master; o master.mpd com as duas.
void test_two_renditions_in_the_hls_ladder(TestResult* r)
{
    char dir[400]; EvAud ev; long n; char* master; char* mpd; Track a, b; int rc, aot_a, aot_b;
    t_start(r);
    rc = prepare("two_hls", 192000, CONT_HLS_FMP4, MEDIA_CODEC_H264, dir, sizeof(dir), &ev);
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "the preparation failed (code %d): %s", rc, ev.msg);
    T_ASSERT(r, exists(dir, "audio.m3u8") && exists(dir, "init-audio.mp4") && exists(dir, "audio-he.m3u8") && exists(dir, "init-audio-he.mp4"),
             "the two audio renditions (audio and audio-he) are missing in %s", dir);
    master = (char*)nread(dir, "master.m3u8", &n);
    T_ASSERT(r, master != 0, "no master.m3u8");
    {
        int ok_groups = line_with(master, "#EXT-X-MEDIA:TYPE=AUDIO", "GROUP-ID=\"aud\"", "URI=\"audio.m3u8\"") &&
                        line_with(master, "#EXT-X-MEDIA:TYPE=AUDIO", "GROUP-ID=\"aud-audio-he\"", "URI=\"audio-he.m3u8\"");
        int ok_360 = variant(master, "360p", "AUDIO=\"aud\"", "mp4a.40.2");
        int ok_240 = variant(master, "240p", "AUDIO=\"aud-audio-he\"", "mp4a.40.5");
        int ok_144 = variant(master, "144p", "AUDIO=\"aud-audio-he\"", "mp4a.40.5");
        free(master);
        T_ASSERT(r, ok_groups, "the master should have one audio group per rendition (aud and aud-audio-he)");
        T_ASSERT(r, ok_360 && ok_240 && ok_144, "360p should carry the aud group (mp4a.40.2) and 240p and 144p aud-audio-he (mp4a.40.5): 360p %d, 240p %d, 144p %d", ok_360, ok_240, ok_144);
    }
    aot_a = aot_of_init(dir, "init-audio.mp4"); aot_b = aot_of_init(dir, "init-audio-he.mp4");
    T_ASSERT(r, aot_a == 2 && aot_b == 5, "the init of the main rendition should be AAC-LC (2) and the low one HE-AAC (5); got %d and %d", aot_a, aot_b);
    measure_track(dir, "audio", SOURCE_SYNTH_RATE, &a); measure_track(dir, "audio-he", SOURCE_SYNTH_RATE, &b);
    {
        double ka = a.dur_s > 0 ? a.bytes * 8.0 / a.dur_s / 1000.0 : 0, kb = b.dur_s > 0 ? b.bytes * 8.0 / b.dur_s / 1000.0 : 0;
        printf("Audio.TwoRenditionsInTheHlsLadder: main %d segments, %.3f s, %.1f kbps; low %d segments, %.3f s, %.1f kbps\n", a.n, a.dur_s, ka, b.n, b.dur_s, kb);
        T_ASSERT(r, ka > 128 * 0.85 && ka < 128 * 1.20, "the main rendition came out at %.1f kbps (128 requested)", ka);
        T_ASSERT(r, kb > 64 * 0.85 && kb < 64 * 1.25, "the low rendition came out at %.1f kbps (64 requested)", kb);
        T_ASSERT(r, fabs(a.dur_s - 4.0) < 0.1 && fabs(b.dur_s - 4.0) < 0.1, "the renditions last %.3f s and %.3f s for 4 s of video", a.dur_s, b.dur_s);
    }
    mpd = (char*)nread(dir, "master.mpd", &n);
    T_ASSERT(r, mpd != 0, "no master.mpd");
    {
        int ok = strstr(mpd, "id=\"audio\" codecs=\"mp4a.40.2\"") && strstr(mpd, "id=\"audio-he\" codecs=\"mp4a.40.5\"") && strstr(mpd, "init-audio-he.mp4");
        free(mpd);
        T_ASSERT(r, ok, "master.mpd should list both audio renditions (audio as mp4a.40.2 and audio-he as mp4a.40.5)");
    }
}

// ---- Audio.InSyncWithTheVideo --------------------------------------------------------------
// As faixas recodificadas comecam no zero e trazem o audio da fonte no tempo certo: decodificadas,
// caem em cima do PCM que gerou a fonte (no maximo 2 amostras de diferenca).
void test_in_sync_with_the_video(TestResult* r)
{
    char dir[400]; EvAud ev; int rc, qa, qb, la, lb; long long ta, tb; double ca, cb;
    float* pa = (float*)calloc((size_t)2 * SAMPLES_4S, sizeof(float));
    float* pb = (float*)calloc((size_t)2 * SAMPLES_4S, sizeof(float));
    t_start(r);
    T_ASSERT(r, pa && pb, "out of memory");
    rc = prepare("sync", 192000, CONT_HLS_FMP4, MEDIA_CODEC_H264, dir, sizeof(dir), &ev);
    if (rc != 0 || !ev.ready) { free(pa); free(pb); }
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "the preparation failed (code %d): %s", rc, ev.msg);
    qa = decode_track(dir, "audio", pa, &ta); qb = decode_track(dir, "audio-he", pb, &tb);
    la = offset(pa, &ca); lb = offset(pb, &cb);
    free(pa); free(pb);
    printf("Audio.InSyncWithTheVideo: main %d frames from %lld, offset %d (correlation %.3f); low %d frames from %lld, offset %d (correlation %.3f)\n",
           qa, ta, la, ca, qb, tb, lb, cb);
    T_ASSERT(r, qa > 0 && qb > 0, "the output renditions did not decode (%d and %d frames)", qa, qb);
    T_ASSERT(r, ta == 0 && tb == 0, "the renditions should start at zero; they start at %lld and %lld samples", ta, tb);
    T_ASSERT(r, la >= -2 && la <= 2 && ca > 0.8, "the main rendition is %d samples off the source time (correlation %.3f)", la, ca);
    T_ASSERT(r, lb >= -2 && lb <= 2 && cb > 0.8, "the low rendition is %d samples off the source time (correlation %.3f)", lb, cb);
}

// ---- Audio.CopiesWhenItFits -------------------------------------------------------------------
// Fonte AAC a 96 kbps: cabe na faixa principal, que e COPIA (os mesmos bytes da fonte); a baixa
// continua HE-AAC a 64 kbps. Fonte a 48 kbps: cabe nas duas, entao fica uma faixa so, copiada,
// para todas as pistas.
void test_copies_when_it_fits(TestResult* r)
{
    char dir[400]; EvAud ev; long n; char* master; int rc, equal_count = 0, total = 0, differs = 0;
    t_start(r);
    rc = prepare("copia96", 96000, CONT_HLS_FMP4, MEDIA_CODEC_H264, dir, sizeof(dir), &ev);
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "the preparation failed (code %d): %s", rc, ev.msg);
    T_ASSERT(r, exists(dir, "audio-he.m3u8"), "source at 96 kbps: the low rendition (HE-AAC) should exist");
    {
        // os pacotes da fonte, na ordem, contra as amostras da faixa principal
        MediaSource* ref = source_synthetic_aac(640, 360, 24, SEG_FRAMES, 96000); GwPacket pk; int k = 0, seg = 0;
        long dn = 0, p = 0, datum = 0; unsigned char* d = 0; uint32_t cnt = 0, i = 0, fl = 0; long tr = -1;
        while (ref && ref->Read(ref, &pk) == 1)
        {
            if (pk.Stream != 1) continue;
            total++;
            while (!d || i >= cnt)
            {
                char name[64]; free(d); d = 0;
                snprintf(name, sizeof(name), "audio-%d.m4s", seg++);
                d = nread(dir, name, &dn); if (!d) break;
                tr = find(d, dn, "trun", 0); fl = be32(d + tr + 4) & 0xFFFFFF; cnt = be32(d + tr + 8);
                datum = find(d, dn, "moof", 0) - 4 + (long)be32(d + tr + 12); p = tr + 16 + ((fl & 4) ? 4 : 0); i = 0;
            }
            if (!d) { differs++; break; }
            uint32_t tam = be32(d + p + 4); p += 12 + ((fl & 0x800) ? 4 : 0); i++;
            if ((int)tam == pk.Size && datum + (long)tam <= dn && !memcmp(d + datum, pk.Data, tam)) equal_count++; else differs++;
            datum += tam; k++;
        }
        free(d);
        if (ref) ref->Close(ref);
        printf("Audio.CopiesWhenItFits: source at 96 kbps, %d of %d packets identical in the main rendition\n", equal_count, total);
        T_ASSERT(r, total > 0 && equal_count == total && differs == 0, "the main rendition should be a copy of the source: %d of %d packets identical", equal_count, total);
    }

    rc = prepare("copia48", 48000, CONT_HLS_FMP4, MEDIA_CODEC_H264, dir, sizeof(dir), &ev);
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "the preparation of the 48 kbps source failed (code %d): %s", rc, ev.msg);
    master = (char*)nread(dir, "master.m3u8", &n);
    T_ASSERT(r, master != 0, "no master.m3u8");
    {
        int ok = !exists(dir, "audio-he.m3u8") && variant(master, "360p", "AUDIO=\"aud\"", "mp4a.40.2") && variant(master, "144p", "AUDIO=\"aud\"", "mp4a.40.2");
        free(master);
        T_ASSERT(r, ok, "source at 48 kbps: there should be a single rendition (aud), copied, for all tracks");
    }
}

// ---- Audio.TwoRenditionsInDash ------------------------------------------------------------------
// DASH: as duas faixas como Representations do mesmo AdaptationSet, nos dois caminhos do gateway
// (VP9 pelo paralelo por segmento, AV1 pelo quadro a quadro).
void test_two_renditions_in_dash(TestResult* r)
{
    static const struct { MediaCodec c; const char* mpd; const char* name; } CASES[2] =
        { { MEDIA_CODEC_VP9, "manifest-vp9.mpd", "VP9" }, { MEDIA_CODEC_AV1, "manifest-av1.mpd", "AV1" } };
    t_start(r);
    for (int k = 0; k < 2; k++)
    {
        char dir[400], sub[32]; EvAud ev; long n; char* mpd; int rc, ok;
        if (!media_codec_available(CASES[k].c)) continue;
        snprintf(sub, sizeof(sub), "dash_%s", CASES[k].name);
        rc = prepare(sub, 192000, CONT_DASH_WEBM, CASES[k].c, dir, sizeof(dir), &ev);
        T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "DASH %s: the preparation failed (code %d): %s", CASES[k].name, rc, ev.msg);
        mpd = (char*)nread(dir, CASES[k].mpd, &n);
        T_ASSERT(r, mpd != 0, "DASH %s: no %s", CASES[k].name, CASES[k].mpd);
        ok = strstr(mpd, "id=\"dash-audio\" codecs=\"mp4a.40.2\"") && strstr(mpd, "id=\"dash-audio-he\" codecs=\"mp4a.40.5\"");
        free(mpd);
        T_ASSERT(r, ok, "DASH %s: the manifest should list dash-audio (mp4a.40.2) and dash-audio-he (mp4a.40.5)", CASES[k].name);
        T_ASSERT(r, exists(dir, "init-dash-audio-he.mp4") && exists(dir, "dash-audio-he-0.m4s"), "DASH %s: the files of the low rendition are missing", CASES[k].name);
        printf("Audio.TwoRenditionsInDash: %s with both renditions\n", CASES[k].name);
    }
}

// ---- Audio.SourceWithOtherAudioWarns -----------------------------------------------------------
// Pela orquestracao (frag_plan, frag_process_hls), com um MP4 de verdade. AAC: o plano diz "aac" e
// mede o bitrate. O mesmo arquivo com o audio marcado como MP3 (objectTypeIndication 0x6B no
// esds): o plano diz "mp3", o preparo avisa e o video sai sem audio. Antes o plano dizia "aac"
// para qualquer audio, e o leitor de AAC aceitava a faixa.
void test_source_with_other_audio_warns(TestResult* r)
{
    char base_folder[400], dir[900], source[900], arq[900], id[80]; EvAud ev; FragPlan pl; long n; unsigned char* d; int rc;
    MediaSource* src; MediaProfile p; GwFeedback fb;
    t_start(r);
    snprintf(base_folder, sizeof(base_folder), "%s/other", FOLDER_AUDIO);
    gw_rmtree(base_folder); gw_mkdir_p(base_folder);

    // um MP4 com H.264 e AAC a 160 kbps, gravado pelo proprio gateway (arquivo unico)
    src = source_synthetic_aac(320, 240, 24, 48, 160000);
    T_ASSERT(r, src != 0, "no AAC encoder to build the source");
    memset(&p, 0, sizeof(p)); p.Container = CONT_MP4_FILE; p.VideoCodec = MEDIA_CODEC_H264; p.AudioCodec = MEDIA_CODEC_AAC; p.SegmentMs = 2000; p.Mode = GW_VOD;
    memset(&ev, 0, sizeof(ev)); memset(&fb, 0, sizeof(fb)); fb.Fn = on_event_aud; fb.User = &ev;
    rc = gateway_run(src, &p, base_folder, &fb, 0);
    src->Close(src);
    T_ASSERT(r, rc == 0 && ev.ready, "did not write the test MP4 (code %d): %s", rc, ev.msg);
    snprintf(arq, sizeof(arq), "%s/output.mp4", base_folder);

    T_ASSERT(r, frag_plan(arq, &pl) == 1, "frag_plan rejected the test MP4");
    printf("Audio.SourceWithOtherAudioWarns: AAC -> plan '%s', %d bps\n", pl.AudioCodec, pl.AudioBitrate);
    T_ASSERT(r, !strcmp(pl.AudioCodec, "aac") && pl.AudioBitrate > 160000 * 0.90 && pl.AudioBitrate < 160000 * 1.10,
             "the plan for the MP4 with AAC at 160 kbps says '%s' at %d bps", pl.AudioCodec, pl.AudioBitrate);

    // o mesmo arquivo, com o audio marcado como MP3
    d = nread(base_folder, "output.mp4", &n);
    T_ASSERT(r, d != 0, "did not read the test MP4");
    {
        long e = find(d, n, "esds", 0), i; int switched = 0;
        for (i = e + 8; e >= 0 && i + 2 < n && i < e + 60; i++)
            if (d[i] == 0x04) { long j = i + 1; while (j < n && (d[j] & 0x80)) j++; if (j + 1 < n && d[j + 1] == 0x40) { d[j + 1] = 0x6B; switched = 1; } break; }
        if (!switched) free(d);
        T_ASSERT(r, switched, "did not find the AAC objectTypeIndication in the esds");
    }

    // sessao com essa fonte
    snprintf(base_folder, sizeof(base_folder), "%s/other_session", FOLDER_AUDIO);
    gw_rmtree(base_folder);
    rc = frag_session_init(base_folder) == 1 && frag_session_create("audio", id, sizeof(id)) == 1 && frag_session_dir(id, dir, sizeof(dir)) == 1 &&
         frag_session_source_path(id, source, sizeof(source)) == 1;
    if (rc) { FILE* f = fopen(source, "wb"); rc = f && fwrite(d, 1, (size_t)n, f) == (size_t)n; if (f) fclose(f); }
    free(d);
    T_ASSERT(r, rc, "did not set up the session with the source");
    T_ASSERT(r, frag_plan(source, &pl) == 1 && !strcmp(pl.AudioCodec, "mp3"), "with the audio marked as MP3, the plan should say 'mp3', it says '%s'", pl.AudioCodec);
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, on_frag_aud, &ev);
    printf("Audio.SourceWithOtherAudioWarns: MP3 -> prep %d, %d warning(s): %s\n", rc, ev.warnings, ev.warning);
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "the HLS preparation of the MP3 source should publish (without audio), returned %d: %s", rc, ev.msg);
    T_ASSERT(r, ev.warnings == 1 && strstr(ev.warning, "mp3"), "the preparation should warn once that the audio (mp3) is not converted; warnings: %d '%s'", ev.warnings, ev.warning);
    {
        char* master = (char*)nread(dir, "master.m3u8", &n);
        int without_audio = master && !strstr(master, "TYPE=AUDIO") && !strstr(master, "mp4a");
        free(master);
        T_ASSERT(r, without_audio && !exists(dir, "audio.m3u8"), "the MP3 source should come out without audio");
    }
}

// ---- Audio.HlsCutDoesNotDependOnVideoLatency (pendencia 3.2, 16/11) -------------------------
// O segmento do HLS fecha no quadro-chave do video (Cut). O audio fechava com o que ja tinha
// chegado naquele instante: com o encoder assincrono por hardware (NVENC) o video sai atrasado e
// mais audio ja entrou, entao a fronteira do audio mudava de uma execucao para outra. Ensaio
// controlado, sem hardware: o MESMO audio e o MESMO video entram no sink_hls em tres ordens -- o
// video em dia, 120 ms atrasado e 400 ms atrasado em relacao ao audio, como sai de um encoder com
// latencia -- e os arquivos de audio (playlist e segmentos) tem de sair identicos, byte a byte,
// com cada fronteira no tempo do quadro-chave.

#include "media_sink.h"

#define C32_QPS     25
#define C32_FRAMES 100          /* 4 s; quadro-chave a cada 25 (1 s): corte a cada 1 s */
#define C32_AAC     (C32_FRAMES * 48000 / 1024 / C32_QPS + 2)

typedef struct { uint8_t* d; int n; int key; } C32Frame;

static int c32_video(C32Frame* q)
{
    MediaEncoderParams p;
    memset(&p, 0, sizeof p);
    p.Codec = MEDIA_CODEC_H264; p.Width = 160; p.Height = 96; p.Fps = C32_QPS; p.BitrateBps = 300000;
    p.Accel = MEDIA_ACCEL_SOFTWARE; p.Threads = 1; p.GopFrames = C32_QPS;
    MediaEncoder* e = media_encoder_open(&p);
    if (!e) return 0;
    static unsigned char y[160 * 96], u[80 * 48], v[80 * 48];
    int n = 0;
    for (int i = 0; i < C32_FRAMES; i++)
    {
        MediaFrame fr; MediaPacket pk;
        memset(y, (unsigned char)(40 + i), sizeof y); memset(u, 128, sizeof u); memset(v, 128, sizeof v);
        memset(&fr, 0, sizeof fr);
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = 160; fr.Height = 96;
        fr.Y = y; fr.StrideY = 160; fr.U = u; fr.StrideU = 80; fr.V = v; fr.StrideV = 80; fr.Pts = i;
        if (e->SendFrame(e, &fr) < 0) break;
        while (n < C32_FRAMES && e->ReceivePacket(e, &pk) == 1 && pk.Size > 0)
        {
            q[n].d = (uint8_t*)malloc((size_t)pk.Size); memcpy(q[n].d, pk.Data, (size_t)pk.Size); q[n].n = pk.Size; q[n].key = pk.KeyFrame; n++;
        }
    }
    e->Close(e);
    return n;
}

/* Um preparo HLS com o video 'atraso_us' atrasado na chegada; o corte no quadro-chave de cada 1 s. */
static int c32_hls(const char* dir, const C32Frame* q, int nq, long long delay_us)
{
    static const uint8_t ASC[2] = { 0x11, 0x90 };          /* AAC-LC, 48 kHz, estereo */
    MediaProfile pr; memset(&pr, 0, sizeof pr);
    pr.Container = CONT_HLS_FMP4; pr.VideoCodec = MEDIA_CODEC_H264; pr.AudioCodec = MEDIA_CODEC_AAC; pr.SegmentMs = 1000; pr.Mode = GW_VOD;
    gw_rmtree(dir); gw_mkdir_p(dir);
    MediaSink* k = media_sink_open(&pr, dir, 0);
    if (!k) return -1;
    MediaTrackOut t[2]; memset(t, 0, sizeof t);
    t[0].Type = MSTREAM_VIDEO; t[0].Codec = MEDIA_CODEC_H264; t[0].Width = 160; t[0].Height = 96; t[0].Fps = C32_QPS; t[0].Bandwidth = 300000; t[0].Name = "video";
    t[1].Type = MSTREAM_AUDIO; t[1].Codec = MEDIA_CODEC_AAC; t[1].SampleRate = 48000; t[1].Channels = 2; t[1].Extra = ASC; t[1].ExtraLen = 2; t[1].Name = "audio";
    if (k->Start(k, t, 2) != 0) { k->Close(k); return -2; }
    int iv = 0, ia = 0;
    uint8_t aac[96];
    while (iv < nq || ia < C32_AAC)
    {
        long long tv = iv < nq ? (long long)iv * 1000000 / C32_QPS + delay_us : -1;
        long long ta = ia < C32_AAC ? (long long)ia * 1024 * 1000000 / 48000 : -1;
        GwPacket pk; memset(&pk, 0, sizeof pk);
        if (iv < nq && (ia >= C32_AAC || tv <= ta))
        {
            pk.Stream = 0; pk.Data = q[iv].d; pk.Size = q[iv].n; pk.KeyFrame = q[iv].key;
            pk.Pts = pk.Dts = (mtime_us)iv * 1000000 / C32_QPS;
            if (q[iv].key && iv > 0) k->Cut(k, pk.Pts);     /* como o gateway: corta antes de escrever o quadro-chave */
            k->Write(k, 0, &pk);
            iv++;
        }
        else
        {
            for (int b = 0; b < (int)sizeof aac; b++) aac[b] = (uint8_t)(ia * 7 + b);
            pk.Stream = 1; pk.Data = aac; pk.Size = (int)sizeof aac; pk.KeyFrame = 1;
            pk.Pts = pk.Dts = (mtime_us)ia * 1024 * 1000000 / 48000; pk.Dur = (mtime_us)1024 * 1000000 / 48000;
            k->Write(k, 1, &pk);
            ia++;
        }
    }
    return k->Close(k);
}

void test_hls_cut_does_not_depend_on_video_latency(TestResult* r)
{
    static C32Frame q[C32_FRAMES];
    static const long long ATRASOS[3] = { 0, 120000, 400000 };
    char dir[3][512], name[64];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 encoder not built in this build");
    int nq = c32_video(q);
    T_ASSERT(r, nq == C32_FRAMES && q[0].key && q[25].key && !q[24].key, "the encoder returned %d frames (keyframes at 0 and 25: %d %d)", nq, nq ? q[0].key : 0, nq > 25 ? q[25].key : 0);
    for (int k = 0; k < 3; k++)
    {
        snprintf(name, sizeof name, "cut32_%d", k);
        snprintf(dir[k], sizeof dir[k], "%s", t_tmp(name));
        int rc = c32_hls(dir[k], q, nq, ATRASOS[k]);
        T_ASSERT(r, rc == 0 && exists(dir[k], "master.m3u8"), "preparation with video %lld ms late: rc %d", ATRASOS[k] / 1000, rc);
    }
    for (int i = 0; i < C32_FRAMES; i++) free(q[i].d);
    /* playlist e cada segmento de audio, iguais nos tres */
    long n0 = 0, n = 0;
    unsigned char* p0 = nread(dir[0], "audio.m3u8", &n0);
    T_ASSERT(r, p0 != 0, "audio.m3u8 of the reference preparation");
    int segs = 0;
    for (const char* x = (const char*)p0; (x = strstr(x, "#EXTINF:")) != 0; x++) segs++;
    printf("Audio.HlsCutDoesNotDependOnVideoLatency: %d audio segments; reference playlist:\n%.*s\n", segs, (int)n0, (const char*)p0);
    for (int k = 1; k < 3; k++)
    {
        unsigned char* p = nread(dir[k], "audio.m3u8", &n);
        int equal = p && n == n0 && memcmp(p, p0, (size_t)n) == 0;
        if (!equal) printf("  with video %lld ms late:\n%.*s\n", ATRASOS[k] / 1000, (int)n, p ? (const char*)p : "");
        free(p);
        T_ASSERT(r, equal, "the audio playlist changed with video %lld ms late", ATRASOS[k] / 1000);
        for (int s = 0; s < segs; s++)
        {
            snprintf(name, sizeof name, "audio-%d.m4s", s);
            long a = 0, b = 0;
            unsigned char* sa = nread(dir[0], name, &a); unsigned char* sb = nread(dir[k], name, &b);
            int ok = sa && sb && a == b && memcmp(sa, sb, (size_t)a) == 0;
            free(sa); free(sb);
            T_ASSERT(r, ok, "segment %s changed with video %lld ms late (%ld and %ld bytes)", name, ATRASOS[k] / 1000, a, b);
        }
    }
    /* cada fronteira no tempo do quadro-chave: os segmentos do meio duram ~1 s (+- um quadro AAC) */
    double d[16]; int nd = 0;
    for (const char* x = (const char*)p0; nd < 16 && (x = strstr(x, "#EXTINF:")) != 0; x++) d[nd++] = atof(x + 8);
    free(p0);
    T_ASSERT(r, segs == 4, "%d audio segments (4 expected, one per second)", segs);
    for (int s = 0; s + 1 < nd; s++)
        T_ASSERT(r, d[s] > 1.0 - 0.0214 && d[s] < 1.0 + 0.0214, "audio segment %d with %.4f s (the keyframe is every 1 s)", s, d[s]);
}

// ---- Upload de WebM (pendencia 3.3, 16/11) ------------------------------------------------------
// O upload grava qualquer arquivo como source.mp4 (o nome fixo da sessao). O plano so lia MP4,
// entao um WebM enviado -- o que o MediaRecorder do navegador grava: VP8/VP9 com Opus -- nao gerava
// plano nem chegava ao demux de WebM; e o audio Opus, mesmo lido, sairia descartado (so o AAC era
// convertido). Agora o plano le o WebM pelo demux, o preparo HLS recodifica o video e o Opus vira
// AAC, no tempo do video.

#include "mux_webm.h"
#include "data_vp8.h"

#define W33_LARG 320
#define W33_HEIGHT  240
#define W33_QPS  24
#define W33_FRAMES 96                         /* 4 s */
#define W33_OPUS (4 * 50)                      /* pacotes de 20 ms em 4 s */

typedef struct { int64_t ms; uint8_t* d; int n; int key; } W33Packet;

/* Opus de 'n' amostras do PCM de referencia (fonte_sintetica_pcm), em pacotes de 20 ms. */
static int w33_opus(W33Packet* out, int max)
{
    MediaEncoderParams p; MediaEncoder* e; int16_t pcm[960 * 2]; int k = 0;
    memset(&p, 0, sizeof p);
    p.Codec = MEDIA_CODEC_OPUS; p.SampleRate = 48000; p.Channels = 2; p.BitrateBps = 96000;
    e = media_encoder_open(&p);
    if (!e) return -1;
    for (int i = 0; i < max; i++)
    {
        MediaFrame fr; MediaPacket pk;
        source_synthetic_pcm(pcm, (long long)i * 960, 960);
        memset(&fr, 0, sizeof fr);
        fr.Kind = MEDIA_KIND_AUDIO; fr.SampleRate = 48000; fr.Channels = 2; fr.Pcm = pcm; fr.PcmSamples = 960;
        e->SendFrame(e, &fr);
        while (k < max && e->ReceivePacket(e, &pk) == 1 && pk.Size > 0)
        {
            out[k].ms = pk.Pts; out[k].key = 1; out[k].n = pk.Size;
            out[k].d = (uint8_t*)malloc((size_t)pk.Size); memcpy(out[k].d, pk.Data, (size_t)pk.Size); k++;
        }
    }
    e->Close(e);
    return k;
}

static int w33_vp9(W33Packet* out, int max)
{
    MediaEncoderParams p; MediaEncoder* e; int k = 0;
    static unsigned char y[W33_LARG * W33_HEIGHT], u[W33_LARG * W33_HEIGHT / 4], v[W33_LARG * W33_HEIGHT / 4];
    memset(&p, 0, sizeof p);
    p.Codec = MEDIA_CODEC_VP9; p.Width = W33_LARG; p.Height = W33_HEIGHT; p.Fps = W33_QPS; p.BitrateBps = 400000;
    p.Threads = 2; p.GopFrames = W33_QPS;
    e = media_encoder_open(&p);
    if (!e) return -1;
    for (int f = 0; f <= W33_FRAMES && k < max; f++)
    {
        MediaFrame fr; MediaPacket pk;
        if (f < W33_FRAMES)
        {
            for (int j = 0; j < W33_HEIGHT; j++) for (int i = 0; i < W33_LARG; i++) y[j * W33_LARG + i] = (unsigned char)((i + j + f * 3) & 0xFF);
            memset(u, 128, sizeof u); memset(v, 128, sizeof v);
            memset(&fr, 0, sizeof fr);
            fr.Kind = MEDIA_KIND_VIDEO; fr.Width = W33_LARG; fr.Height = W33_HEIGHT;
            fr.Y = y; fr.StrideY = W33_LARG; fr.U = u; fr.StrideU = W33_LARG / 2; fr.V = v; fr.StrideV = W33_LARG / 2; fr.Pts = f;
            if (e->SendFrame(e, &fr) < 0) break;
        }
        else e->SendFrame(e, 0);
        while (k < max && e->ReceivePacket(e, &pk) == 1 && pk.Size > 0)
        {
            out[k].ms = (int64_t)k * 1000 / W33_QPS; out[k].key = pk.KeyFrame; out[k].n = pk.Size;
            out[k].d = (uint8_t*)malloc((size_t)pk.Size); memcpy(out[k].d, pk.Data, (size_t)pk.Size); k++;
        }
    }
    e->Close(e);
    return k;
}

static void w33_free(W33Packet* p, int n) { for (int i = 0; i < n; i++) free(p[i].d); }

/* WebM VP9 + Opus de 4 s, os dois intercalados por tempo. 0 = ok; <0 = sem encoder (pula). */
static int w33_webm(const char* arq, char* error, int tam)
{
    static W33Packet vp[W33_FRAMES + 8], au[W33_OPUS + 8];
    uint8_t head[19]; int nv, na, iv = 0, ia = 0; WebmMux* m;
    nv = w33_vp9(vp, W33_FRAMES + 8);
    if (nv < 0) { snprintf(error, (size_t)tam, "no VP9 encoder"); return -1; }
    na = w33_opus(au, W33_OPUS);
    if (na < 0) { w33_free(vp, nv); snprintf(error, (size_t)tam, "no Opus encoder"); return -1; }
    webm_build_opus_head(2, 48000, head);
    m = webm_open(arq, "V_VP9", W33_LARG, W33_HEIGHT, W33_QPS, 1, 48000, 2, head, 19);
    if (!m) { w33_free(vp, nv); w33_free(au, na); snprintf(error, (size_t)tam, "webm_open failed"); return -2; }
    while (iv < nv || ia < na)
    {
        if (iv < nv && (ia >= na || vp[iv].ms <= au[ia].ms)) { webm_write_video(m, vp[iv].ms, vp[iv].key, vp[iv].d, vp[iv].n); iv++; }
        else { webm_write_audio(m, au[ia].ms, au[ia].d, au[ia].n); ia++; }
    }
    int rc = webm_close(m);
    printf("Audio.UploadWebm: VP9 source %d frames + Opus %d packets\n", nv, na);
    w33_free(vp, nv); w33_free(au, na);
    if (rc != 0) { snprintf(error, (size_t)tam, "webm_close failed"); return -2; }
    return 0;
}

/* Sessao nova com 'arq' (ou os bytes d/n) como fonte -- o que o upload faz. */
static int w33_session(const char* sub, const char* arq, const void* d, long n, char* id, int idt, char* dir, int dirt, char* source, int ft)
{
    char base_folder[400];
    snprintf(base_folder, sizeof(base_folder), "%s/%s", FOLDER_AUDIO, sub);
    gw_rmtree(base_folder);
    if (frag_session_init(base_folder) != 1 || frag_session_create("webm", id, (size_t)idt) != 1 ||
        frag_session_dir(id, dir, (size_t)dirt) != 1 || frag_session_source_path(id, source, (size_t)ft) != 1) return 0;
    if (arq) { long m; unsigned char* b; char dir_path[600]; const char* slash = strrchr(arq, '/');
               snprintf(dir_path, sizeof(dir_path), "%.*s", (int)(slash - arq), arq);
               b = nread(dir_path, slash + 1, &m); if (!b) return 0;
               FILE* f = fopen(source, "wb"); int ok = f && fwrite(b, 1, (size_t)m, f) == (size_t)m; if (f) fclose(f); free(b); return ok; }
    FILE* f = fopen(source, "wb"); int ok = f && fwrite(d, 1, (size_t)n, f) == (size_t)n; if (f) fclose(f);
    return ok;
}

/* Soma dos EXTINF de uma playlist. */
static double w33_extinf(const char* dir, const char* name, int* segs)
{
    long n; char* t = (char*)nread(dir, name, &n); double s = 0; const char* p = t;
    *segs = 0;
    if (!t) return -1;
    while ((p = strstr(p, "#EXTINF:")) != 0) { s += atof(p + 8); (*segs)++; p += 8; }
    free(t);
    return s;
}

// ---- Audio.UploadWebmVp9OpusBecomesHls ------------------------------------------------------------
// WebM VP9 + Opus (4 s) como fonte de uma sessao: o plano diz vp9/opus com a resolucao, a duracao
// e as taxas certas; o preparo HLS publica sem erro nem aviso, com a faixa de audio AAC no master,
// 4 s de audio na playlist e o audio no tempo da fonte (correlacao com o PCM que gerou o Opus,
// deslocamento de no maximo 2 amostras -- o que pega um pre-skip errado, de qualquer lado).
void test_upload_webm_vp9_opus_becomes_hls(TestResult* r)
{
    char arq[600], error[120], id[80], dir[900], source[900]; FragPlan pl; EvAud ev; int rc, segs_a, segs_v; double da, dv;
    long n; char* master; long long t0; double corr; int lag, frames; char track[64] = { 0 };
    t_start(r);
    gw_mkdir_p(FOLDER_AUDIO);
    snprintf(arq, sizeof(arq), "%s/source33.webm", FOLDER_AUDIO);
    rc = w33_webm(arq, error, sizeof(error));
    if (rc == -1) T_SKIP(r, error);
    T_ASSERT(r, rc == 0, "did not build the test WebM: %s", error);
    T_ASSERT(r, w33_session("upload_webm", arq, 0, 0, id, sizeof(id), dir, sizeof(dir), source, sizeof(source)), "did not set up the session with the WebM");
    remove(arq);

    T_ASSERT(r, frag_plan(source, &pl) == 1, "frag_plan rejected the uploaded WebM");
    printf("Audio.UploadWebmVp9OpusBecomesHls: plan %dx%d %.2f fps %.3f s, video %s %d bps, audio %s %d Hz %d channels %d bps, %d lanes\n",
           pl.Width, pl.Height, pl.Fps, pl.Duration, pl.VideoCodec, pl.VideoBitrate, pl.AudioCodec, pl.AudioSampleRate, pl.AudioChannels, pl.AudioBitrate, pl.TrackCount);
    T_ASSERT(r, pl.Width == W33_LARG && pl.Height == W33_HEIGHT, "plan resolution %dx%d", pl.Width, pl.Height);
    T_ASSERT(r, !strcmp(pl.VideoCodec, "vp9") && !strcmp(pl.AudioCodec, "opus"), "plan codecs '%s' and '%s'", pl.VideoCodec, pl.AudioCodec);
    T_ASSERT(r, pl.Duration > 3.95 && pl.Duration < 4.05, "plan duration %.3f s (the source has 4 s)", pl.Duration);
    T_ASSERT(r, pl.Fps > 23.5 && pl.Fps < 24.5, "plan frame rate %.2f", pl.Fps);
    T_ASSERT(r, pl.AudioSampleRate == 48000 && pl.AudioChannels == 2, "plan audio %d Hz, %d channels", pl.AudioSampleRate, pl.AudioChannels);
    T_ASSERT(r, pl.VideoBitrate > 0 && pl.AudioBitrate > 40000 && pl.AudioBitrate < 160000, "plan bitrates: video %d, audio %d", pl.VideoBitrate, pl.AudioBitrate);
    T_ASSERT(r, pl.TrackCount >= 1, "the plan has no track");

    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, on_frag_aud, &ev);
    printf("Audio.UploadWebmVp9OpusBecomesHls: prep %d, %d warning(s) %s\n", rc, ev.warnings, ev.warning);
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "the HLS preparation of the WebM failed (code %d): %s", rc, ev.msg);
    T_ASSERT(r, ev.warnings == 0, "the WebM preparation warned: %s", ev.warning);
    master = (char*)nread(dir, "master.m3u8", &n);
    T_ASSERT(r, master != 0, "no master.m3u8");
    {
        // a faixa de audio do master (as pistas daqui sao de 240p para baixo: so a faixa baixa)
        const char* ta = strstr(master, "TYPE=AUDIO"); const char* uri = ta ? strstr(ta, "URI=") : 0;
        int has = ta && uri && strstr(master, "mp4a") && strstr(master, "avc1");
        int rate_ok = strstr(master, "FRAME-RATE=24.000") && !strstr(master, "FRAME-RATE=30");   // o WebM nao declara a taxa: medida
        if (has) { const char* end = strchr(uri + 5, 34); snprintf(track, sizeof(track), "%.*s", end ? (int)(end - uri - 5) : 0, uri + 5); }
        free(master);
        T_ASSERT(r, has && track[0], "the master should have the H.264 video and the AAC audio rendition");
        T_ASSERT(r, rate_ok, "the master should announce 24 qps (the source rate)");
    }
    da = w33_extinf(dir, track, &segs_a);
    if (strstr(track, ".m3u8")) *strstr(track, ".m3u8") = 0;
    {
        char name[64]; snprintf(name, sizeof(name), "%s.m3u8", pl.Tracks[0].Name);
        dv = w33_extinf(dir, name, &segs_v);
    }
    printf("Audio.UploadWebmVp9OpusBecomesHls: video %.3f s in %d segments, audio %.3f s in %d\n", dv, segs_v, da, segs_a);
    T_ASSERT(r, dv > 3.9 && dv < 4.1, "the playlist video lasts %.3f s", dv);
    T_ASSERT(r, da > 3.9 && da < 4.1, "the playlist audio lasts %.3f s", da);

    float* pcm = (float*)calloc((size_t)2 * SAMPLES_4S, sizeof(float));
    T_ASSERT(r, pcm != 0, "out of memory");
    frames = decode_track(dir, track, pcm, &t0);
    lag = offset(pcm, &corr);
    free(pcm);
    printf("Audio.UploadWebmVp9OpusBecomesHls: output AAC %d frames from %lld, offset %d (correlation %.3f)\n", frames, t0, lag, corr);
    T_ASSERT(r, frames > 0 && t0 == 0, "the audio rendition should start at zero (%d frames from %lld)", frames, t0);
    T_ASSERT(r, lag >= -2 && lag <= 2 && corr > 0.8, "the audio is %d samples off the source time (correlation %.3f)", lag, corr);
}

// ---- Audio.UploadWebmVp8WithoutAudio ---------------------------------------------------------------
// O WebM VP8 de data_vp8.h (30 quadros de 96x64, sem audio) como fonte: o plano diz vp8, sem
// audio; o preparo HLS publica uma pista, sem faixa de audio e sem aviso.
void test_upload_webm_vp8_without_audio(TestResult* r)
{
    char id[80], dir[900], source[900]; FragPlan pl; EvAud ev; int rc, segs; double dv; long n;
    t_start(r);
    T_ASSERT(r, w33_session("upload_vp8", 0, VP8_WEBM, (long)sizeof VP8_WEBM, id, sizeof(id), dir, sizeof(dir), source, sizeof(source)), "did not set up the session");
    T_ASSERT(r, frag_plan(source, &pl) == 1, "frag_plan rejected the VP8 WebM");
    printf("Audio.UploadWebmVp8WithoutAudio: plan %dx%d %.2f fps %.3f s, %s, audio '%s', %d lanes (%s)\n",
           pl.Width, pl.Height, pl.Fps, pl.Duration, pl.VideoCodec, pl.AudioCodec, pl.TrackCount, pl.TrackCount ? pl.Tracks[0].Name : "");
    T_ASSERT(r, pl.Width == VP8_LARG && pl.Height == VP8_HEIGHT && !strcmp(pl.VideoCodec, "vp8") && !pl.AudioCodec[0],
             "plan %dx%d '%s' audio '%s'", pl.Width, pl.Height, pl.VideoCodec, pl.AudioCodec);
    T_ASSERT(r, pl.Fps > 0 && pl.Duration > (VP8_FRAMES - 1) / pl.Fps && pl.Duration < (VP8_FRAMES + 1) / pl.Fps,
             "duration %.3f s for %d frames at %.2f qps", pl.Duration, VP8_FRAMES, pl.Fps);
    T_ASSERT(r, pl.TrackCount == 1, "source smaller than the smallest track: a single track, %d", pl.TrackCount);
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, on_frag_aud, &ev);
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error && ev.warnings == 0, "the HLS preparation of the VP8 WebM returned %d (%d warnings): %s %s", rc, ev.warnings, ev.msg, ev.warning);
    {
        char* master = (char*)nread(dir, "master.m3u8", &n); char name[64];
        int ok = master && !strstr(master, "TYPE=AUDIO") && strstr(master, "avc1");
        free(master);
        T_ASSERT(r, ok && !exists(dir, "audio.m3u8"), "the VP8 master should have only the H.264 video");
        snprintf(name, sizeof(name), "%s.m3u8", pl.Tracks[0].Name);
        dv = w33_extinf(dir, name, &segs);
    }
    printf("Audio.UploadWebmVp8WithoutAudio: video %.3f s in %d segment(s)\n", dv, segs);
    T_ASSERT(r, segs >= 1 && dv > pl.Duration - 0.1 && dv < pl.Duration + 0.1, "video playlist with %.3f s (the plan says %.3f)", dv, pl.Duration);
}

// ---- Audio.BadWebmUploadRefused --------------------------------------------------------------
// WebM so com o cabecalho (upload cortado antes do primeiro cluster) e bytes sem formato: o plano
// recusa os dois, e o preparo devolve erro sem publicar nada (e sem travar ou derrubar o processo).
void test_bad_webm_upload_refused(TestResult* r)
{
    char id[80], dir[900], source[900]; FragPlan pl; EvAud ev; int rc; unsigned char junk[4000];
    long cut = 0;
    t_start(r);
    // ate o primeiro Cluster (1F 43 B6 75): cabecalho e faixas inteiros, nenhum quadro
    for (long i = 0; i + 4 <= (long)sizeof VP8_WEBM; i++)
        if (VP8_WEBM[i] == 0x1F && VP8_WEBM[i + 1] == 0x43 && VP8_WEBM[i + 2] == 0xB6 && VP8_WEBM[i + 3] == 0x75) { cut = i; break; }
    T_ASSERT(r, cut > 0, "the test VP8 WebM has no Cluster");
    T_ASSERT(r, w33_session("upload_cut", 0, VP8_WEBM, cut, id, sizeof(id), dir, sizeof(dir), source, sizeof(source)), "did not set up the session");
    T_ASSERT(r, frag_plan(source, &pl) == 0, "the plan accepted a WebM without any frame (%dx%d, %.3f s)", pl.Width, pl.Height, pl.Duration);
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, on_frag_aud, &ev);
    T_ASSERT(r, rc != 0 && ev.error && !ev.ready && !exists(dir, "master.m3u8"), "the preparation of the WebM without frames returned %d (done %d)", rc, ev.ready);

    for (int i = 0; i < (int)sizeof junk; i++) junk[i] = (unsigned char)((i * 131 + 7) ^ (i >> 3));
    junk[0] = 0x1A; junk[1] = 0x45; junk[2] = 0xDF; junk[3] = 0xA3;      // assinatura de EBML, o resto lixo
    T_ASSERT(r, w33_session("upload_garbage", 0, junk, (long)sizeof junk, id, sizeof(id), dir, sizeof(dir), source, sizeof(source)), "did not set up the session");
    T_ASSERT(r, frag_plan(source, &pl) == 0, "the plan accepted bytes with no format (%dx%d)", pl.Width, pl.Height);
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, on_frag_aud, &ev);
    T_ASSERT(r, rc != 0 && !ev.ready && !exists(dir, "master.m3u8"), "the preparation of bytes with no format returned %d (done %d)", rc, ev.ready);
}

// ---- Audio.OpusRoundTrip -----------------------------------------------------------------------
// O decoder de Opus do plugin: o PCM de referencia codificado e decodificado volta no mesmo tempo
// (o pre-skip do OpusHead do mux -- o atraso do encoder -- e descontado), com as amostras todas; e
// o OpusHead com mais de dois canais e recusado.
void test_opus_round_trip(TestResult* r)
{
    static W33Packet au[W33_OPUS + 8];
    uint8_t head[19]; int na, outputs = 0, lag; double corr; MediaDecoder* d; MediaPacket q; MediaFrame o;
    long long written = 0;
    t_start(r);
    if (!media_decoder_available(MEDIA_CODEC_OPUS)) T_SKIP(r, "this build has no Opus decoder");
    na = w33_opus(au, W33_OPUS);
    if (na < 0) T_SKIP(r, "no Opus encoder");
    float* pcm = (float*)calloc((size_t)2 * SAMPLES_4S, sizeof(float));
    d = media_decoder_open(MEDIA_CODEC_OPUS);
    if (!pcm || !d) { w33_free(au, na); free(pcm); if (d) d->Close(d); }
    T_ASSERT(r, pcm && d, "media_decoder_open(OPUS) failed");
    webm_build_opus_head(2, 48000, head);
    memset(&q, 0, sizeof q); q.Data = head; q.Size = 19;
    int cfg = d->SendPacket(d, &q);
    for (int i = 0; i < na; i++)
    {
        memset(&q, 0, sizeof q); q.Data = au[i].d; q.Size = au[i].n;
        if (d->SendPacket(d, &q) == 0 && d->ReceiveFrame(d, &o) == 1)
        {
            outputs++;
            if (o.Channels != 2 || o.SampleRate != 48000) break;
            for (int s = 0; s < o.PcmSamples; s++, written++)
                if (written < SAMPLES_4S) { pcm[2 * written] = o.Pcm[2 * s]; pcm[2 * written + 1] = o.Pcm[2 * s + 1]; }
        }
    }
    d->Close(d);
    w33_free(au, na);
    lag = offset(pcm, &corr);
    free(pcm);
    printf("Audio.OpusRoundTrip: %d packets -> %d frames, %lld samples, offset %d (correlation %.3f)\n", na, outputs, written, lag, corr);
    T_ASSERT(r, cfg == 0, "the decoder rejected the mux's OpusHead");
    T_ASSERT(r, outputs == na, "%d of %d packets decoded", outputs, na);
    T_ASSERT(r, written == (long long)na * 960 - 312, "%lld samples decoded (expected %d, the packets minus the pre-skip)", written, na * 960 - 312);
    T_ASSERT(r, lag >= -2 && lag <= 2 && corr > 0.8, "the decoded Opus is %d samples off time (correlation %.3f)", lag, corr);

    d = media_decoder_open(MEDIA_CODEC_OPUS);
    T_ASSERT(r, d != 0, "media_decoder_open(OPUS) failed the second time");
    head[9] = 6;   // 5.1: o decoder daqui e so mono/estereo
    memset(&q, 0, sizeof q); q.Data = head; q.Size = 19;
    cfg = d->SendPacket(d, &q);
    d->Close(d);
    T_ASSERT(r, cfg != 0, "the decoder accepted a 6-channel OpusHead");
}

// ---- Escala de tempo e duracao do segmento do HLS (pendencia 3.4, 16/11) ------------------------
// O video do HLS era gravado em milissegundos: 30 qps virava duracoes de 33 e 34 ms alternadas, e a
// soma escorregava do tempo da fonte. Agora a faixa de video e em 90000 (3000 por quadro a 30 qps).
// E o alvo de 5 s saia com segmentos de 4 s (quadro-chave a cada 2 s, corte no primeiro depois de
// 3,75 s): o alvo virou 4 s, e o gateway pede um GOP que divide o segmento -- um alvo de 5 s sai
// com 5 s, em H.264 e em H.265.

/* Escala (mdhd) da faixa do init. 0 = nao achou. */
static uint32_t w34_scale(const char* dir, const char* name)
{
    long n; unsigned char* d = nread(dir, name, &n); uint32_t e = 0;
    if (!d) return 0;
    long t = find(d, n, "mdhd", 0);
    if (t >= 0 && t + 20 <= n) e = d[t + 4] == 1 ? be32(d + t + 4 + 20) : be32(d + t + 4 + 12);
    free(d);
    return e;
}

/* Duracoes de cada amostra e o tfdt de cada segmento <prefixo>-N.m4s. Devolve quantos segmentos. */
static int w34_segments(const char* dir, const char* prefix, long long* tfdt, long long* sum, int max,
                         int* durs, int max_durs, int* ndurs)
{
    int k; *ndurs = 0;
    for (k = 0; k < max; k++)
    {
        char name[96]; long n; unsigned char* d;
        snprintf(name, sizeof(name), "%s-%d.m4s", prefix, k);
        d = nread(dir, name, &n);
        if (!d) break;
        long tf = find(d, n, "tfdt", 0), tr = find(d, n, "trun", 0);
        tfdt[k] = -1; sum[k] = 0;
        if (tf >= 0) tfdt[k] = d[tf + 4] == 1 ? (((long long)be32(d + tf + 8) << 32) | be32(d + tf + 12)) : be32(d + tf + 8);
        if (tr >= 0)
        {
            uint32_t fl = be32(d + tr + 4) & 0xFFFFFF, cnt = be32(d + tr + 8);
            long p = tr + 12 + ((fl & 1) ? 4 : 0) + ((fl & 4) ? 4 : 0);
            for (uint32_t i = 0; i < cnt && p + 4 <= n; i++)
            {
                if (fl & 0x100) { int du = (int)be32(d + p); sum[k] += du; if (*ndurs < max_durs) durs[(*ndurs)++] = du; p += 4; }
                if (fl & 0x200) p += 4;
                if (fl & 0x400) p += 4;
                if (fl & 0x800) p += 4;
            }
        }
        free(d);
    }
    return k;
}

/* HLS de uma pista, direto pelo gateway, de uma fonte crua de 'quadros' a 'qps'. */
static int w34_hls(const char* sub, MediaCodec v, int qps, int frames, int seg_ms, char* dir, int dirt, EvAud* ev)
{
    static const PipeTrack ONE = { 320, 240, 500000, 0, "v" };
    MediaSource* src = source_synthetic(320, 240, qps, frames);
    MediaProfile p; GwFeedback fb; int rc;
    snprintf(dir, (size_t)dirt, "%s/%s", FOLDER_AUDIO, sub);
    gw_rmtree(dir); gw_mkdir_p(dir);
    memset(ev, 0, sizeof(*ev));
    if (!src) return -100;
    memset(&p, 0, sizeof(p));
    p.Container = CONT_HLS_FMP4; p.VideoCodec = v; p.AudioCodec = MEDIA_CODEC_AAC; p.SegmentMs = seg_ms; p.Mode = GW_VOD;
    p.Renditions = &ONE; p.RenditionCount = 1;
    memset(&fb, 0, sizeof(fb)); fb.Fn = on_event_aud; fb.User = ev;
    rc = gateway_run(src, &p, dir, &fb, 0);
    src->Close(src);
    return rc;
}

// ---- Video.HlsTimescale90000 ----------------------------------------------------------------------
// 4 s a 30 qps: a faixa de video em 90000, todas as 120 amostras com 3000 (em ms seriam 33/34), o
// tfdt de cada segmento igual a soma dos anteriores e o total exatamente 4 s (360000).
void test_hls_timescale90000(TestResult* r)
{
    char dir[400]; EvAud ev; int rc, nseg, durs[200], nd; long long tf[16], only[16], total = 0; uint32_t esc;
    t_start(r);
    rc = w34_hls("scale90k", MEDIA_CODEC_H264, 30, 120, 2000, dir, sizeof(dir), &ev);
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "the test HLS failed (code %d): %s", rc, ev.msg);
    esc = w34_scale(dir, "init-v.mp4");
    nseg = w34_segments(dir, "v", tf, only, 16, durs, 200, &nd);
    for (int k = 0; k < nseg; k++) total += only[k];
    printf("Video.HlsTimescale90000: timescale %u, %d segments, %d samples, total %lld\n", esc, nseg, nd, total);
    T_ASSERT(r, esc == 90000, "the video rendition has timescale %u (expected 90000)", esc);
    T_ASSERT(r, nd == 120, "%d video samples (expected 120)", nd);
    for (int i = 0; i < nd; i++) T_ASSERT(r, durs[i] == 3000, "sample %d with duration %d (expected 3000: 30 qps at 90000)", i, durs[i]);
    T_ASSERT(r, total == 360000, "the video adds up to %lld (expected 360000 = 4 s)", total);
    for (int k = 0, acc = 0; k < nseg; acc += (int)only[k], k++)
        T_ASSERT(r, tf[k] == acc, "segment %d starts at %lld (expected %d, the sum of the previous ones)", k, tf[k], acc);
}

// ---- Video.HlsSegmentOnTarget -------------------------------------------------------------------
// Pela orquestracao: o plano diz 4 s, e um preparo HLS de 10 s a 24 qps sai com segmentos de 4 s
// (o ultimo, o resto). E o alvo pedido direto ao gateway: 5 s a 24 qps sai com 5 s, em H.264 e
// H.265 -- antes saia com 4 s (o GOP de 2 s do encoder nao divide 5).
void test_hls_segment_on_target(TestResult* r)
{
    char base_folder[400], dir[900], source[900], id[80]; EvAud ev; FragPlan pl; int rc, nseg, durs[400], nd; long long tf[16], only[16];
    MediaSource* src; MediaProfile p; GwFeedback fb; long n; unsigned char* d;
    t_start(r);

    // a fonte: MP4 H.264 + AAC de 10 s a 24 qps, gravado pelo proprio gateway
    snprintf(base_folder, sizeof(base_folder), "%s/target_source", FOLDER_AUDIO);
    gw_rmtree(base_folder); gw_mkdir_p(base_folder);
    src = source_synthetic_aac(320, 240, 24, 240, 128000);
    T_ASSERT(r, src != 0, "no AAC encoder to build the source");
    memset(&p, 0, sizeof(p)); p.Container = CONT_MP4_FILE; p.VideoCodec = MEDIA_CODEC_H264; p.AudioCodec = MEDIA_CODEC_AAC; p.SegmentMs = 2000; p.Mode = GW_VOD;
    memset(&ev, 0, sizeof(ev)); memset(&fb, 0, sizeof(fb)); fb.Fn = on_event_aud; fb.User = &ev;
    rc = gateway_run(src, &p, base_folder, &fb, 0);
    src->Close(src);
    T_ASSERT(r, rc == 0 && ev.ready, "did not write the test MP4 (code %d): %s", rc, ev.msg);
    d = nread(base_folder, "output.mp4", &n);
    T_ASSERT(r, d != 0, "did not read the test MP4");
    snprintf(base_folder, sizeof(base_folder), "%s/target_session", FOLDER_AUDIO);
    gw_rmtree(base_folder);
    rc = frag_session_init(base_folder) == 1 && frag_session_create("target", id, sizeof(id)) == 1 && frag_session_dir(id, dir, sizeof(dir)) == 1 &&
         frag_session_source_path(id, source, sizeof(source)) == 1;
    if (rc) { FILE* f = fopen(source, "wb"); rc = f && fwrite(d, 1, (size_t)n, f) == (size_t)n; if (f) fclose(f); }
    free(d);
    T_ASSERT(r, rc, "did not set up the session");
    T_ASSERT(r, frag_plan(source, &pl) == 1 && pl.SegmentSeconds == 4, "the plan should say 4 s segments, it says %d", pl.SegmentSeconds);
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, on_frag_aud, &ev);
    T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "the HLS preparation failed (code %d): %s", rc, ev.msg);
    {
        char pref[64]; snprintf(pref, sizeof(pref), "%s", pl.Tracks[0].Name);
        nseg = w34_segments(dir, pref, tf, only, 16, durs, 400, &nd);
        printf("Video.HlsSegmentOnTarget: 10 s preparation, track %s: %d segments:", pref, nseg);
        for (int k = 0; k < nseg; k++) printf(" %.3f", only[k] / 90000.0);
        printf("\n");
        T_ASSERT(r, nseg == 3, "%d segments (expected 3: 4 + 4 + 2 s)", nseg);
        T_ASSERT(r, llabs(only[0] - 360000) <= 90 && llabs(only[1] - 360000) <= 90 && llabs(only[2] - 180000) <= 90, /* a fonte MP4 e em ms: ate 1 ms */ "segments of %.3f, %.3f and %.3f s (expected 4, 4 and 2)", only[0] / 90000.0, only[1] / 90000.0, only[2] / 90000.0);
    }

    // alvo de 5 s direto no gateway, nos dois codecs do HLS
    for (int c = 0; c < 2; c++)
    {
        MediaCodec v = c == 0 ? MEDIA_CODEC_H264 : MEDIA_CODEC_H265; char sub[32];
        snprintf(sub, sizeof(sub), "target5_%s", c == 0 ? "h264" : "h265");
        rc = w34_hls(sub, v, 24, 360, 5000, dir, sizeof(dir), &ev);   // 15 s
        if (c == 1 && rc != 0 && strstr(ev.msg, "encoder")) { printf("Video.HlsSegmentOnTarget: no H.265 encoder, only H.264\n"); break; }
        T_ASSERT(r, rc == 0 && ev.ready && !ev.error, "%s: the 5 s HLS failed (code %d): %s", sub, rc, ev.msg);
        nseg = w34_segments(dir, "v", tf, only, 16, durs, 400, &nd);
        printf("Video.HlsSegmentOnTarget: %s, target 5 s: %d segments:", sub, nseg);
        for (int k = 0; k < nseg; k++) printf(" %.3f", only[k] / 90000.0);
        printf("\n");
        T_ASSERT(r, nseg == 3, "%s: %d segments of 15 s with a 5 s target (3 expected)", sub, nseg);
        for (int k = 0; k < nseg; k++) T_ASSERT(r, only[k] == 450000, "%s: segment %d with %.3f s (expected 5)", sub, k, only[k] / 90000.0);
    }
}

// ---- Audio.RecordingWithOpusBecomesAac (fase 8.6) -----------------------------------------------------
// A gravacao do que o navegador manda (frag_recording, 8.5) era so video. Agora o Opus que chega vira
// AAC na mesma linha do tempo do video, pelo instante de captura (o NTP do SR). Ensaio sem rede:
// 100 quadros H.264 de 25 qps e 200 pacotes Opus do PCM de referencia, com a mesma captura no zero.
// Os primeiros 10 quadros de video e os primeiros 20 pacotes de audio vem sem relogio (o SR ainda
// nao chegou): o audio desse trecho espera e entra no lugar que o timestamp RTP da (antes era
// descartado e a gravacao comecava muda). 5 pacotes de audio se perdem no meio (lacuna vira silencio) e um pacote
// velho chega de novo (descartado). Confere, no HLS e no MP4: publicou com a faixa AAC, os
// contadores, e o AAC no tempo da fonte -- deslocamento de 312 amostras, o atraso do codificador
// Opus (o RTP nao carrega o pre-skip; no WebRTC o do navegador e o mesmo), sem escorregar pela perda.

#include "frag_recording.h"

static int g86_record(int hls, const C32Frame* v, int nv, const W33Packet* a, int na, const char* dir_path, FragRecordingCounters* ct)
{
    FragRecordingConfig c;
    memset(&c, 0, sizeof c);
    c.folder = dir_path; c.format = hls ? FRAG_RECORD_HLS : FRAG_RECORD_MP4; c.codec = MEDIA_CODEC_H264;
    c.segment_ms = 1000; c.audio_opus = 2;
    const char* why = NULL;
    FragRecording* g = frag_recording_open(&c, &why);
    if (!g) { printf("Audio.RecordingWithOpusBecomesAac: open: %s\n", why ? why : "?"); return -100; }
    const int64_t CAP0 = 5000000;                       /* captura do quadro 0 e da amostra 0 */
    int iv = 0, ia = 0, repeated_flag = 0;
    while (iv < nv || ia < na)
    {
        int64_t tv = iv < nv ? (int64_t)iv * 40000 : INT64_MAX, ta = ia < na ? (int64_t)ia * 20000 : INT64_MAX;
        if (tv <= ta)
        {
            uint32_t ts = 1000u + (uint32_t)iv * 3600u;
            frag_recording_frame(g, v[iv].d, v[iv].n, ts, v[iv].key);
            if (iv >= 10) frag_recording_clock(g, ts, CAP0 + tv);   /* sem SR nos 10 primeiros */
            iv++;
        }
        else
        {
            /* os 20 primeiros sem captura (sem SR ainda): so o timestamp RTP; esperam e entram no lugar */
            uint32_t tsa = 7000u + (uint32_t)ia * 960u;
            if (!(ia >= 120 && ia < 125)) frag_recording_audio(g, a[ia].d, a[ia].n, tsa, ia < 20 ? -1 : CAP0 + ta);   /* 5 perdidos (2,4 a 2,5 s) */
            if (ia == 150 && !repeated_flag) { frag_recording_audio(g, a[100].d, a[100].n, 7000u + 100u * 960u, CAP0 + 100 * 20000); repeated_flag = 1; }
            ia++;
        }
    }
    return frag_recording_close(g, ct);
}

void test_recording_with_opus_becomes_aac(TestResult* r)
{
    static C32Frame v[C32_FRAMES];
    static W33Packet a[W33_OPUS + 8];
    char dir_path[400], hls[500];
    FragRecordingCounters ct, cm;
    t_start(r);
    int nv = c32_video(v), na = w33_opus(a, W33_OPUS);
    if (na < 0) { for (int i = 0; i < nv; i++) free(v[i].d); T_SKIP(r, "no Opus encoder"); }
    T_ASSERT(r, nv == C32_FRAMES && na == W33_OPUS, "%d frames and %d Opus packets", nv, na);
    gw_mkdir_p(FOLDER_AUDIO);
    snprintf(dir_path, sizeof dir_path, "%s/rec86_hls", FOLDER_AUDIO);
    gw_rmtree(dir_path);
    int rh = g86_record(1, v, nv, a, na, dir_path, &ct);
    char folder_mp4[400];
    snprintf(folder_mp4, sizeof folder_mp4, "%s/rec86_mp4", FOLDER_AUDIO);
    gw_rmtree(folder_mp4);
    int rm = g86_record(0, v, nv, a, na, folder_mp4, &cm);
    for (int i = 0; i < nv; i++) free(v[i].d);
    w33_free(a, na);

    snprintf(hls, sizeof hls, "%s/hls", dir_path);
    float* pcm = (float*)calloc((size_t)2 * SAMPLES_4S, sizeof(float));
    long long t0 = -1; double corr = 0; int lag = 99999, frames = 0;
    if (pcm) { frames = decode_track(hls, "audio", pcm, &t0); lag = offset(pcm, &corr); free(pcm); }
    char mp4[600], ac[8] = { 0 }; int rate = 0, channels = 0;
    snprintf(mp4, sizeof mp4, "%s/source.mp4", folder_mp4);
    int ok_mp4 = mp4_audio_info(mp4, ac, &rate, &channels) >= 0 && !strcmp(ac, "aac") && rate == 48000 && channels == 2;
    printf("Audio.RecordingWithOpusBecomesAac: HLS rc %d, %lld frames, audio %lld received %lld written %lld without reference %lld late %lld errors, %lld ms of silence, up to %.3f s;"
           "AAC %d frames from %lld, offset %d (correlation %.3f); MP4 rc %d '%s' %d Hz %d channels, %lld AAC\n",
           rh, ct.recorded, ct.audio_received, ct.audio_recorded, ct.audio_no_reference, ct.audio_late, ct.audio_errors,
           ct.audio_silence_ms, ct.audio_duration_us / 1e6, frames, t0, lag, corr, rm, ac, rate, channels, cm.audio_recorded);
    T_ASSERT(r, rh == 0 && rm == 0, "the recording with audio did not publish (HLS %d, MP4 %d)", rh, rm);
    T_ASSERT(r, ct.recorded == C32_FRAMES, "%lld video frames written out of %d", ct.recorded, C32_FRAMES);
    T_ASSERT(r, ct.audio_received == W33_OPUS - 5 + 1, "%lld audio packets delivered (expected %d)", ct.audio_received, W33_OPUS - 5 + 1);
    /* o audio sem SR esperou e entrou: nada descartado por falta de relogio */
    T_ASSERT(r, ct.audio_no_reference == 0, "%lld packets dropped without a clock (the 0.4 s without SR should enter by timestamp)", ct.audio_no_reference);
    T_ASSERT(r, ct.audio_late == 1 && ct.audio_errors == 0, "%lld late (expected 1, the repeated one), %lld errors", ct.audio_late, ct.audio_errors);
    /* silencio: so os 100 ms da lacuna */
    T_ASSERT(r, ct.audio_silence_ms >= 90 && ct.audio_silence_ms <= 110, "%lld ms of silence (expected ~100: the gap)", ct.audio_silence_ms);
    T_ASSERT(r, ct.audio_duration_us > 3900000 && ct.audio_duration_us < 4200000, "the AAC goes up to %.3f s (the video has 4 s)", ct.audio_duration_us / 1e6);
    T_ASSERT(r, frames > 0 && t0 == 0, "the HLS AAC rendition should start at zero (%d frames from %lld)", frames, t0);
    T_ASSERT(r, lag >= 300 && lag <= 330 && corr > 0.8, "the recorded audio is %d samples off the source time (expected ~312, the Opus delay; correlation %.3f)", lag, corr);
    T_ASSERT(r, ok_mp4 && cm.audio_recorded > 150, "the recorded MP4 should have 48 kHz stereo AAC ('%s' %d Hz %d channels, %lld AAC)", ac, rate, channels, cm.audio_recorded);
}

// ---- Audio.FileOpusToWebRtc (fase 8.6) ----------------------------------------------------
// O audio de um video da biblioteca para o navegador: o AAC do arquivo vira Opus de 20 ms (gw_opus).
// 1) 48 kHz: o AAC do PCM de referencia (fonte_sintetica_aac), com 3 pacotes perdidos e 1 repetido.
//    Os pacotes Opus saem a cada 20 ms exatos desde o primeiro AAC, sem buraco; a lacuna vira
//    silencio (~64 ms, os 3 quadros AAC) e o repetido e descartado; o Opus decodificado, posto no
//    tempo de cada pacote, fica no tempo da fonte (deslocamento so do atraso do Opus, 312 amostras).
// 2) 44,1 kHz estereo (reamostragem): 2 s de um tom de 1 kHz em AAC a 44,1 kHz; o Opus sai com 2 s e
//    o tom continua em 1 kHz (cruzamentos por zero).

#include "gw_opus.h"

static int o86_decode(MediaDecoder* d, const GwOpusPacket* p, int16_t* output, long long cap, long long* end)
{
    MediaPacket q; MediaFrame f;
    memset(&q, 0, sizeof q); q.Data = (uint8_t*)p->Data; q.Size = p->Size;
    if (d->SendPacket(d, &q) != 0 || d->ReceiveFrame(d, &f) != 1 || !f.Pcm) return 0;
    long long at = (long long)p->Pts * 48000 / 1000000;
    for (int s = 0; s < f.PcmSamples; s++, at++)
        if (at >= 0 && at < cap) { output[2 * at] = f.Pcm[2 * s]; output[2 * at + 1] = f.Pcm[2 * s + 1]; }
    if (at > *end) *end = at;
    return 1;
}

void test_file_opus_to_web_rtc(TestResult* r)
{
    t_start(r);
    if (!media_decoder_available(MEDIA_CODEC_OPUS)) T_SKIP(r, "no Opus decoder");
    /* 1) 48 kHz */
    MediaSource* src = source_synthetic_aac(64, 48, 24, 96, 192000);   /* 4 s */
    T_ASSERT(r, src != 0, "no AAC encoder for the source");
    MediaStreamInfo info[2]; int k = 0;
    src->Info(src, info, 2, &k);
    GwOpus* o = k == 2 ? gw_opus_open(&info[1], 0) : NULL;
    if (!o) src->Close(src);
    T_ASSERT(r, o != 0, "gw_opus_open rejected the source AAC");
    MediaDecoder* d = media_decoder_open(MEDIA_CODEC_OPUS);
    int16_t* pcm = (int16_t*)calloc((size_t)2 * SAMPLES_4S, sizeof(int16_t));
    GwPacket pk, stored; uint8_t stored_d[4096]; int na = 0, repeated_flag = 0, outputs = 0, passos_wrong = 0, decoded = 0;
    mtime_us previous = -1, first = -1; long long end = 0;
    memset(&stored, 0, sizeof stored);
    while (d && pcm && src->Read(src, &pk) == 1)
    {
        if (pk.Stream != 1) continue;
        na++;
        if (na == 10 && pk.Size <= (int)sizeof stored_d) { stored = pk; memcpy(stored_d, pk.Data, (size_t)pk.Size); stored.Data = stored_d; }
        if (na >= 100 && na < 103) continue;                            /* 3 perdidos (~2,1 s) */
        gw_opus_put(o, &pk);
        if (na == 150 && stored.Size) { gw_opus_put(o, &stored); repeated_flag = 1; }
        GwOpusPacket op;
        while (gw_opus_take(o, &op) == 1)
        {
            if (first < 0) first = op.Pts;
            if (previous >= 0 && op.Pts - previous != 20000) passos_wrong++;
            previous = op.Pts; outputs++;
            decoded += o86_decode(d, &op, pcm, SAMPLES_4S, &end);
        }
    }
    GwOpusCounters ct; gw_opus_counters(o, &ct);
    gw_opus_close(o);
    src->Close(src);
    float* pf = (float*)calloc((size_t)2 * SAMPLES_4S, sizeof(float));
    double corr = 0; int lag = 99999;
    if (pf && pcm) { for (long i = 0; i < 2L * SAMPLES_4S; i++) pf[i] = pcm[i]; lag = offset(pf, &corr); }
    free(pf); free(pcm);

    /* 2) 44,1 kHz estereo, tom de 1 kHz */
    MediaEncoderParams ep; memset(&ep, 0, sizeof ep);
    ep.Codec = MEDIA_CODEC_AAC; ep.SampleRate = 44100; ep.Channels = 2; ep.BitrateBps = 128000; ep.AudioProfile = 2;
    MediaEncoder* e = media_encoder_open(&ep);
    int crossings = 0, n44 = 0; long long samples44 = 0; GwOpusCounters c44; memset(&c44, 0, sizeof c44);
    if (e)
    {
        MediaStreamInfo a44; memset(&a44, 0, sizeof a44);
        a44.Type = MSTREAM_AUDIO; a44.Codec = MEDIA_CODEC_AAC; a44.SampleRate = 44100; a44.Channels = 2; a44.Extra = e->Extra; a44.ExtraLen = e->ExtraLen;
        GwOpus* o2 = gw_opus_open(&a44, 0);
        int16_t tone[1024 * 2]; long long t = 0; int16_t last = 0;
        for (int b = 0; o2 && b <= 2 * 44100 / 1024 + 1; b++)
        {
            MediaFrame f; memset(&f, 0, sizeof f);
            for (int i = 0; i < 1024; i++, t++) tone[2 * i] = tone[2 * i + 1] = (int16_t)(12000 * sin(2 * 3.14159265358979 * 1000 * (double)t / 44100));
            f.Kind = MEDIA_KIND_AUDIO; f.SampleRate = 44100; f.Channels = 2; f.Pcm = tone; f.PcmSamples = 1024;
            e->SendFrame(e, b < 2 * 44100 / 1024 ? &f : NULL);
            MediaPacket mp;
            while (e->ReceivePacket(e, &mp) == 1)
            {
                GwPacket g; memset(&g, 0, sizeof g);
                g.Data = mp.Data; g.Size = mp.Size; g.Pts = (mtime_us)(mp.Pts * 1000000 / 44100); g.Dur = 1024 * 1000000 / 44100;
                if (mp.Pts < 0) continue;
                gw_opus_put(o2, &g); n44++;
                GwOpusPacket op;
                while (gw_opus_take(o2, &op) == 1)
                {
                    MediaPacket q; MediaFrame df; memset(&q, 0, sizeof q); q.Data = (uint8_t*)op.Data; q.Size = op.Size;
                    if (d->SendPacket(d, &q) == 0 && d->ReceiveFrame(d, &df) == 1)
                        for (int s = 0; s < df.PcmSamples; s++, samples44++)
                        {
                            int16_t v = df.Pcm[2 * s];
                            if (samples44 > 48000 / 4 && samples44 < 48000 * 7 / 4 && ((last < 0) != (v < 0))) crossings++;
                            last = v;
                        }
                }
            }
        }
        gw_opus_counters(o2, &c44);
        gw_opus_close(o2);
        e->Close(e);
    }
    if (d) d->Close(d);
    double hz = crossings / 1.5 / 2.0;                                  /* 1,5 s medidos; 2 cruzamentos por ciclo */
    printf("Audio.FileOpusToWebRtc: 48 kHz: %d AAC -> %d Opus (%d decoded) from %lld us, %d steps outside 20 ms; gaps %lld ms, repeated %lld, errors %lld; offset %d (correlation %.3f)."
           "44.1 kHz: %d AAC -> %lld samples at 48 kHz (%.3f s), tone of %.1f Hz\n",
           na, outputs, decoded, (long long)first, passos_wrong, ct.gaps_ms, ct.repeated, ct.error_count, lag, corr, n44, samples44, samples44 / 48000.0, hz);
    T_ASSERT(r, outputs > 190 && decoded == outputs && passos_wrong == 0, "%d Opus packets (%d decoded), %d steps outside 20 ms", outputs, decoded, passos_wrong);
    T_ASSERT(r, repeated_flag && ct.repeated == 1 && ct.error_count == 0 && ct.gaps_ms >= 55 && ct.gaps_ms <= 75, "gaps %lld ms (expected ~64), repeated %lld, errors %lld", ct.gaps_ms, ct.repeated, ct.error_count);
    T_ASSERT(r, lag >= 300 && lag <= 330 && corr > 0.8, "the Opus is %d samples off the source time (expected ~312, the Opus delay; correlation %.3f)", lag, corr);
    T_ASSERT(r, samples44 > 48000 * 19 / 10 && samples44 < 48000 * 22 / 10, "2 s at 44.1 kHz became %.3f s at 48 kHz", samples44 / 48000.0);
    T_ASSERT(r, hz > 990 && hz < 1010, "the 1 kHz tone came out at %.1f Hz after resampling", hz);
}
