//  Escada de qualidade (RELEASE.html, item 2.2.2).
//
//  Decidido pelo dono do projeto em 2026-10-14: bitrate de cada pista com teto no bitrate de
//  video da fonte (recodificar acima dele so gasta encoder e disco); resolucoes padrao (720p, nao
//  760p), com a resolucao original da fonte no topo quando ela nao e padrao; pistas de 1440p e
//  2160p quando a fonte tem; e bitrate por codec (VP9 e AV1 com 65% da tabela do H.264).
//
//  Os casos passam pelo plano (frag_plan), que e o que a pagina mostra e o que o preparo usa. As
//  fontes sao MP4 montados sem encoder: amostras de tamanho escolhido dao o bitrate que se quer.

#include "tests.h"
#include "mux_mp4.h"
#include "frag_process.h"
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FOLDER_LADDER t_tmp("ladder")   /* por processo no CTest (ctest_core.h) */

static void p32e(unsigned char* p, unsigned long v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }

// MP4 H.264 de w x h, 'seg' segundos a 24 qps, com amostras de tamanho para dar 'bps' de video.
static int source_fake(const char* path, int w, int h, int seg, long long bps)
{
    static const unsigned char SPS[] = { 0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0xC8 };
    static const unsigned char PPS[] = { 0x68, 0xCE, 0x3C, 0x80 };
    unsigned char cfg[64]; int n = 0, i, q = 24 * seg, tam = (int)(bps / 8 / 24); Mp4Mux* mux; unsigned char* s;
    if (tam < 16) tam = 16;
    cfg[n++] = 1; cfg[n++] = 0x42; cfg[n++] = 0xC0; cfg[n++] = 0x1E; cfg[n++] = 0xFF; cfg[n++] = 0xE1;
    cfg[n++] = 0; cfg[n++] = sizeof(SPS); memcpy(cfg + n, SPS, sizeof(SPS)); n += sizeof(SPS);
    cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(PPS); memcpy(cfg + n, PPS, sizeof(PPS)); n += sizeof(PPS);
    mux = mp4_open2(path, w, h, cfg, n, 0, 0, 0, 0);
    if (!mux) return 0;
    s = (unsigned char*)calloc(1, (size_t)tam);
    for (i = 0; i < q; i++)
    {
        p32e(s, (unsigned long)(tam - 4)); s[4] = i == 0 ? 0x65 : 0x41; s[5] = 0x88;
        mp4_write_video(mux, (int64_t)i * 1000 / 24, i == 0, s, tam);
    }
    free(s);
    return mp4_close(mux) == 0;
}

static int plan_of(int w, int h, int seg, long long bps, FragPlan* pl)
{
    char path[300];
    gw_mkdir_p(FOLDER_LADDER);
    snprintf(path, sizeof(path), "%s/source_%dx%d_%lld.mp4", FOLDER_LADDER, w, h, bps);
    memset(pl, 0, sizeof(*pl));
    if (!source_fake(path, w, h, seg, bps)) return 0;
    {
        int ok = frag_plan(path, pl);
        remove(path);
        return ok;
    }
}

static void list(const FragPlan* pl, char* out, size_t cap)
{
    size_t o = 0; int i;
    out[0] = 0;
    for (i = 0; i < pl->TrackCount && o + 40 < cap; i++)
        o += (size_t)snprintf(out + o, cap - o, "%s%s %dx%d %d", i ? ", " : "", pl->Tracks[i].Name, pl->Tracks[i].Width, pl->Tracks[i].Height, pl->Tracks[i].Bandwidth);
}

static int has(const FragPlan* pl, const char* name) { int i; for (i = 0; i < pl->TrackCount; i++) if (!strcmp(pl->Tracks[i].Name, name)) return 1; return 0; }

// ---- Ladder.FromTheSourceBitrate ---------------------------------------------------------------
// Fonte 1080p a 1,2 Mbps: nenhuma pista acima disso, e cada pista com no maximo 85% da banda da
// de cima. As seis resolucoes continuam: tirar as que batem no teto abriria um buraco entre a
// 1080p e a 360p, e quem tem 1 Mbps cairia para 360p.
void test_from_the_source_bitrate(TestResult* r)
{
    FragPlan pl; char l[600]; int i;
    t_start(r);
    T_ASSERT(r, plan_of(1920, 1080, 10, 1200000, &pl), "the 1080p source at 1.2 Mbps produced no plan");
    list(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount > 0 && pl.Tracks[0].Height == 1080, "the top track should be 1080p: %s", l);
    T_ASSERT(r, pl.TrackCount == 6 && has(&pl, "720p") && has(&pl, "480p"), "the ladder should keep the six resolutions, without gaps: %s", l);
    for (i = 0; i < pl.TrackCount; i++)
        T_ASSERT(r, pl.Tracks[i].Bandwidth <= 1200000 * 102 / 100, "track %s asks %d bps from a 1.2 Mbps source: %s", pl.Tracks[i].Name, pl.Tracks[i].Bandwidth, l);
    for (i = 1; i < pl.TrackCount; i++)
        T_ASSERT(r, pl.Tracks[i].Bandwidth <= pl.Tracks[i - 1].Bandwidth * 85 / 100, "track %s saves no bandwidth compared to the one above: %s", pl.Tracks[i].Name, l);
    printf("Ladder.FromTheSourceBitrate: %s\n", l);
}

// ---- Ladder.DefaultResolutionsAndOriginal --------------------------------------------------------
// Fonte 1080p: as pistas sao as padrao (720p, nao 760p). Fonte 1600x900, que nao e padrao: a
// resolucao original entra no topo, e abaixo dela as padrao que cabem.
void test_default_resolutions_and_original(TestResult* r)
{
    FragPlan pl; char l[600];
    t_start(r);
    T_ASSERT(r, plan_of(1920, 1080, 2, 8000000, &pl), "the 1080p source produced no plan");
    list(&pl, l, sizeof(l));
    T_ASSERT(r, has(&pl, "720p") && !has(&pl, "760p"), "a 1080p source should have 720p and not 760p: %s", l);
    T_ASSERT(r, pl.TrackCount == 6 && !has(&pl, "original"), "a 1080p source (default height) should give the 6 default tracks, without 'original': %s", l);
    T_ASSERT(r, plan_of(1600, 900, 2, 8000000, &pl), "the 1600x900 source produced no plan");
    list(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount > 1 && !strcmp(pl.Tracks[0].Name, "original") && pl.Tracks[0].Width == 1600 && pl.Tracks[0].Height == 900,
             "a 1600x900 source should have the original on top: %s", l);
    T_ASSERT(r, !strcmp(pl.Tracks[1].Name, "720p") && pl.Tracks[1].Width == 1280, "below the original should come 720p (1280x720): %s", l);
    printf("Ladder.DefaultResolutionsAndOriginal: %s\n", l);
    // Original quase do tamanho da padrao de baixo (800 linhas sobre 720): a 720p nao entra.
    T_ASSERT(r, plan_of(1422, 800, 2, 8000000, &pl), "the 1422x800 source produced no plan");
    list(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount > 1 && !strcmp(pl.Tracks[0].Name, "original") && pl.Tracks[0].Height == 800 && !has(&pl, "720p") && !strcmp(pl.Tracks[1].Name, "480p"),
             "a 1422x800 source should have the original and then 480p, without 720p: %s", l);
    printf("Ladder.DefaultResolutionsAndOriginal: %s\n", l);
}

// ---- Ladder.Source4K --------------------------------------------------------------------------
void test_source4_k(TestResult* r)
{
    FragPlan pl; char l[800];
    t_start(r);
    T_ASSERT(r, plan_of(3840, 2160, 2, 40000000, &pl), "the 4K source produced no plan");
    list(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount >= 2 && !strcmp(pl.Tracks[0].Name, "2160p") && pl.Tracks[0].Width == 3840 && !strcmp(pl.Tracks[1].Name, "1440p") && pl.Tracks[1].Width == 2560,
             "a 4K source should start with 2160p and 1440p: %s", l);
    T_ASSERT(r, has(&pl, "1080p") && has(&pl, "144p"), "a 4K source should keep the lower tracks: %s", l);
    printf("Ladder.Source4K: %s\n", l);
}

// ---- Ladder.FactorPerCodec --------------------------------------------------------------------
// VP9 e AV1 pedem 65% da banda do H.264 para a mesma qualidade. O teto tambem e convertido: fonte
// H.265 a 2 Mbps vale um H.264 a ~3,08 Mbps; para VP9, uma fonte H.264 a 2 Mbps vale 1,3 Mbps.
void test_factor_per_codec(TestResult* r)
{
    static const int h264[] = { 5000000, 3000000, 1400000, 800000, 500000, 300000 };
    FragTrack t[FRAG_MAX_TRACKS]; int n, i;
    t_start(r);
    n = frag_ladder_source(1920, 1080, 0, MEDIA_CODEC_H264, MEDIA_CODEC_H264, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 6 && t[0].Bandwidth == 5000000, "H.264 without a cap should give the table (6 tracks, 1080p at 5 Mbps): %d tracks, %d bps", n, n ? t[0].Bandwidth : 0);
    n = frag_ladder_source(1920, 1080, 0, MEDIA_CODEC_H264, MEDIA_CODEC_VP9, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 6, "VP9 without a cap should give 6 tracks, gave %d", n);
    for (i = 0; i < n; i++)
        T_ASSERT(r, t[i].Bandwidth == (int)(h264[i] * 0.65 + 0.5), "VP9 %s should ask 65%% of %d, asked %d", t[i].Name, h264[i], t[i].Bandwidth);
    n = frag_ladder_source(1920, 1080, 0, MEDIA_CODEC_H264, MEDIA_CODEC_AV1, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 6 && t[0].Bandwidth == 3250000 && t[5].Bandwidth == 195000, "AV1 should ask 65%% of the table: 1080p %d, 144p %d", t[0].Bandwidth, t[5].Bandwidth);
    n = frag_ladder_source(1920, 1080, 2000000, MEDIA_CODEC_H265, MEDIA_CODEC_H264, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n > 0 && t[0].Bandwidth == 3076923, "an H.265 source at 2 Mbps should give a cap of 3076923 bps in H.264, gave %d", n ? t[0].Bandwidth : 0);
    n = frag_ladder_source(1920, 1080, 2000000, MEDIA_CODEC_H264, MEDIA_CODEC_VP9, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n > 0 && t[0].Bandwidth == 1300000, "an H.264 source at 2 Mbps should give a cap of 1.3 Mbps in VP9, gave %d", n ? t[0].Bandwidth : 0);
}

// ---- Ladder.PortraitVideo ------------------------------------------------------------------------
// A resolucao conta pelo lado MENOR: video de celular em pe, 1080x1920, e "1080p" (1080 de
// largura), como o 1920x1080 deitado. Pela altura ele viraria uma pista "1080p" de 608x1080.
void test_portrait_video(TestResult* r)
{
    FragPlan pl; char l[600];
    t_start(r);
    T_ASSERT(r, plan_of(1080, 1920, 2, 8000000, &pl), "the 1080x1920 source produced no plan");
    list(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount == 6 && !strcmp(pl.Tracks[0].Name, "1080p") && pl.Tracks[0].Width == 1080 && pl.Tracks[0].Height == 1920,
             "a 1080x1920 portrait source should have 1080p with 1080x1920 on top, and 6 tracks: %s", l);
    T_ASSERT(r, !strcmp(pl.Tracks[1].Name, "720p") && pl.Tracks[1].Width == 720 && pl.Tracks[1].Height == 1280, "below should come 720p at 720x1280: %s", l);
    printf("Ladder.PortraitVideo: %s\n", l);
}
