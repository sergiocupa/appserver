//  Escada de qualidade (RELEASE.html, item 2.2.2).
//
//  Decidido pelo dono do projeto em 2026-10-14: bitrate de cada pista com teto no bitrate de
//  video da fonte (recodificar acima dele so gasta encoder e disco); resolucoes padrao (720p, nao
//  760p), com a resolucao original da fonte no topo quando ela nao e padrao; pistas de 1440p e
//  2160p quando a fonte tem; e bitrate por codec (VP9 e AV1 com 65% da tabela do H.264).
//
//  Os casos passam pelo plano (frag_plan), que e o que a pagina mostra e o que o preparo usa. As
//  fontes sao MP4 montados sem encoder: amostras de tamanho escolhido dao o bitrate que se quer.

#include "testes.h"
#include "mux_mp4.h"
#include "frag_process.h"
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASTA_ESCADA "unittests_tmp/escada"

static void p32e(unsigned char* p, unsigned long v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }

// MP4 H.264 de w x h, 'seg' segundos a 24 qps, com amostras de tamanho para dar 'bps' de video.
static int fonte_falsa(const char* path, int w, int h, int seg, long long bps)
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

static int plano_de(int w, int h, int seg, long long bps, FragPlan* pl)
{
    char path[300];
    gw_mkdir_p(PASTA_ESCADA);
    snprintf(path, sizeof(path), "%s/fonte_%dx%d_%lld.mp4", PASTA_ESCADA, w, h, bps);
    memset(pl, 0, sizeof(*pl));
    if (!fonte_falsa(path, w, h, seg, bps)) return 0;
    {
        int ok = frag_plan(path, pl);
        remove(path);
        return ok;
    }
}

static void lista(const FragPlan* pl, char* out, size_t cap)
{
    size_t o = 0; int i;
    out[0] = 0;
    for (i = 0; i < pl->TrackCount && o + 40 < cap; i++)
        o += (size_t)snprintf(out + o, cap - o, "%s%s %dx%d %d", i ? ", " : "", pl->Tracks[i].Name, pl->Tracks[i].Width, pl->Tracks[i].Height, pl->Tracks[i].Bandwidth);
}

static int tem(const FragPlan* pl, const char* nome) { int i; for (i = 0; i < pl->TrackCount; i++) if (!strcmp(pl->Tracks[i].Name, nome)) return 1; return 0; }

// ---- Escada.PeloBitrateDaFonte ---------------------------------------------------------------
// Fonte 1080p a 1,2 Mbps: nenhuma pista acima disso, e cada pista com no maximo 85% da banda da
// de cima. As seis resolucoes continuam: tirar as que batem no teto abriria um buraco entre a
// 1080p e a 360p, e quem tem 1 Mbps cairia para 360p.
void teste_escada_pelo_bitrate_da_fonte(TestResult* r)
{
    FragPlan pl; char l[600]; int i;
    t_start(r);
    T_ASSERT(r, plano_de(1920, 1080, 10, 1200000, &pl), "a fonte 1080p a 1,2 Mbps nao gerou plano");
    lista(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount > 0 && pl.Tracks[0].Height == 1080, "a pista de cima devia ser 1080p: %s", l);
    T_ASSERT(r, pl.TrackCount == 6 && tem(&pl, "720p") && tem(&pl, "480p"), "a escada devia manter as seis resolucoes, sem buraco: %s", l);
    for (i = 0; i < pl.TrackCount; i++)
        T_ASSERT(r, pl.Tracks[i].Bandwidth <= 1200000 * 102 / 100, "a pista %s pede %d bps de uma fonte de 1,2 Mbps: %s", pl.Tracks[i].Name, pl.Tracks[i].Bandwidth, l);
    for (i = 1; i < pl.TrackCount; i++)
        T_ASSERT(r, pl.Tracks[i].Bandwidth <= pl.Tracks[i - 1].Bandwidth * 85 / 100, "a pista %s nao economiza banda em relacao a de cima: %s", pl.Tracks[i].Name, l);
    printf("Escada.PeloBitrateDaFonte: %s\n", l);
}

// ---- Escada.ResolucoesPadraoEOriginal --------------------------------------------------------
// Fonte 1080p: as pistas sao as padrao (720p, nao 760p). Fonte 1600x900, que nao e padrao: a
// resolucao original entra no topo, e abaixo dela as padrao que cabem.
void teste_escada_resolucoes_padrao_e_original(TestResult* r)
{
    FragPlan pl; char l[600];
    t_start(r);
    T_ASSERT(r, plano_de(1920, 1080, 2, 8000000, &pl), "a fonte 1080p nao gerou plano");
    lista(&pl, l, sizeof(l));
    T_ASSERT(r, tem(&pl, "720p") && !tem(&pl, "760p"), "fonte 1080p devia ter 720p e nao 760p: %s", l);
    T_ASSERT(r, pl.TrackCount == 6 && !tem(&pl, "original"), "fonte 1080p (altura padrao) devia dar as 6 pistas padrao, sem 'original': %s", l);
    T_ASSERT(r, plano_de(1600, 900, 2, 8000000, &pl), "a fonte 1600x900 nao gerou plano");
    lista(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount > 1 && !strcmp(pl.Tracks[0].Name, "original") && pl.Tracks[0].Width == 1600 && pl.Tracks[0].Height == 900,
             "fonte 1600x900 devia ter a original no topo: %s", l);
    T_ASSERT(r, !strcmp(pl.Tracks[1].Name, "720p") && pl.Tracks[1].Width == 1280, "abaixo da original devia vir 720p (1280x720): %s", l);
    printf("Escada.ResolucoesPadraoEOriginal: %s\n", l);
    // Original quase do tamanho da padrao de baixo (800 linhas sobre 720): a 720p nao entra.
    T_ASSERT(r, plano_de(1422, 800, 2, 8000000, &pl), "a fonte 1422x800 nao gerou plano");
    lista(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount > 1 && !strcmp(pl.Tracks[0].Name, "original") && pl.Tracks[0].Height == 800 && !tem(&pl, "720p") && !strcmp(pl.Tracks[1].Name, "480p"),
             "fonte 1422x800 devia ter a original e depois a 480p, sem a 720p: %s", l);
    printf("Escada.ResolucoesPadraoEOriginal: %s\n", l);
}

// ---- Escada.Fonte4K --------------------------------------------------------------------------
void teste_escada_fonte_4k(TestResult* r)
{
    FragPlan pl; char l[800];
    t_start(r);
    T_ASSERT(r, plano_de(3840, 2160, 2, 40000000, &pl), "a fonte 4K nao gerou plano");
    lista(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount >= 2 && !strcmp(pl.Tracks[0].Name, "2160p") && pl.Tracks[0].Width == 3840 && !strcmp(pl.Tracks[1].Name, "1440p") && pl.Tracks[1].Width == 2560,
             "fonte 4K devia comecar por 2160p e 1440p: %s", l);
    T_ASSERT(r, tem(&pl, "1080p") && tem(&pl, "144p"), "fonte 4K devia manter as pistas de baixo: %s", l);
    printf("Escada.Fonte4K: %s\n", l);
}

// ---- Escada.FatorPorCodec --------------------------------------------------------------------
// VP9 e AV1 pedem 65% da banda do H.264 para a mesma qualidade. O teto tambem e convertido: fonte
// H.265 a 2 Mbps vale um H.264 a ~3,08 Mbps; para VP9, uma fonte H.264 a 2 Mbps vale 1,3 Mbps.
void teste_escada_fator_por_codec(TestResult* r)
{
    static const int h264[] = { 5000000, 3000000, 1400000, 800000, 500000, 300000 };
    FragTrack t[FRAG_MAX_TRACKS]; int n, i;
    t_start(r);
    n = frag_ladder_fonte(1920, 1080, 0, MEDIA_CODEC_H264, MEDIA_CODEC_H264, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 6 && t[0].Bandwidth == 5000000, "H.264 sem teto devia dar a tabela (6 pistas, 1080p a 5 Mbps): %d pistas, %d bps", n, n ? t[0].Bandwidth : 0);
    n = frag_ladder_fonte(1920, 1080, 0, MEDIA_CODEC_H264, MEDIA_CODEC_VP9, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 6, "VP9 sem teto devia dar 6 pistas, deu %d", n);
    for (i = 0; i < n; i++)
        T_ASSERT(r, t[i].Bandwidth == (int)(h264[i] * 0.65 + 0.5), "VP9 %s devia pedir 65%% de %d, pediu %d", t[i].Name, h264[i], t[i].Bandwidth);
    n = frag_ladder_fonte(1920, 1080, 0, MEDIA_CODEC_H264, MEDIA_CODEC_AV1, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n == 6 && t[0].Bandwidth == 3250000 && t[5].Bandwidth == 195000, "AV1 devia pedir 65%% da tabela: 1080p %d, 144p %d", t[0].Bandwidth, t[5].Bandwidth);
    n = frag_ladder_fonte(1920, 1080, 2000000, MEDIA_CODEC_H265, MEDIA_CODEC_H264, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n > 0 && t[0].Bandwidth == 3076923, "fonte H.265 a 2 Mbps devia dar teto de 3076923 bps em H.264, deu %d", n ? t[0].Bandwidth : 0);
    n = frag_ladder_fonte(1920, 1080, 2000000, MEDIA_CODEC_H264, MEDIA_CODEC_VP9, t, FRAG_MAX_TRACKS);
    T_ASSERT(r, n > 0 && t[0].Bandwidth == 1300000, "fonte H.264 a 2 Mbps devia dar teto de 1,3 Mbps em VP9, deu %d", n ? t[0].Bandwidth : 0);
}

// ---- Escada.VideoEmPe ------------------------------------------------------------------------
// A resolucao conta pelo lado MENOR: video de celular em pe, 1080x1920, e "1080p" (1080 de
// largura), como o 1920x1080 deitado. Pela altura ele viraria uma pista "1080p" de 608x1080.
void teste_escada_video_em_pe(TestResult* r)
{
    FragPlan pl; char l[600];
    t_start(r);
    T_ASSERT(r, plano_de(1080, 1920, 2, 8000000, &pl), "a fonte 1080x1920 nao gerou plano");
    lista(&pl, l, sizeof(l));
    T_ASSERT(r, pl.TrackCount == 6 && !strcmp(pl.Tracks[0].Name, "1080p") && pl.Tracks[0].Width == 1080 && pl.Tracks[0].Height == 1920,
             "fonte em pe 1080x1920 devia ter a 1080p com 1080x1920 no topo, e 6 pistas: %s", l);
    T_ASSERT(r, !strcmp(pl.Tracks[1].Name, "720p") && pl.Tracks[1].Width == 720 && pl.Tracks[1].Height == 1280, "abaixo devia vir 720p com 720x1280: %s", l);
    printf("Escada.VideoEmPe: %s\n", l);
}
