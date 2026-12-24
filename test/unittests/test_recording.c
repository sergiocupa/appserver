//  Erro de gravacao em disco (RELEASE.html, item 2.1.4).
//
//  Com o disco cheio (ou qualquer erro de E/S) o preparo tem de terminar em ERRO e nao pode
//  publicar manifesto: um master.m3u8 ou .mpd apontando para segmentos cortados se apresenta
//  como pronto e o player quebra no meio. Antes deste item o retorno do fwrite nao era olhado
//  em lugar nenhum da saida.
//
//  Dois jeitos de fazer a gravacao falhar:
//    - DiscoCheioNaoPublica: o gancho gw_write_failure_after simula o disco enchendo em
//      varios pontos do preparo (logo no comeco, no meio, no ultimo byte), em HLS, em DASH VP9
//      (caminho paralelo por segmento) e no MP4 de arquivo unico. Roda sempre.
//    - LimiteRealDeArquivo: o proprio sistema recusa a gravacao (limite de tamanho de arquivo do
//      processo, no Linux). Nao depende de gancho nenhum, entao tambem roda contra o codigo de
//      antes. So roda pedido, porque o limite vale para o processo inteiro:
//        (trap '' XFSZ; ulimit -f 64; RECORDING_REAL_LIMIT=1 ./unittests Recording.RealFileSizeLimit)

#include "tests.h"
#include "media_codec.h"
#include "sync_gateway.h"
#include "gw_path.h"
#include "synthetic_source.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FOLDER_REC t_tmp("recording")   /* por processo no CTest (ctest_core.h) */

typedef struct { int error, ready, cancelado; char msg[220]; } EvGrav;

static void on_event_rec(void* user, const GwEvent* e)
{
    EvGrav* ev = (EvGrav*)user;
    if (e->Kind == GW_EV_ERROR) { ev->error = 1; if (!ev->msg[0] && e->Message) snprintf(ev->msg, sizeof(ev->msg), "%s", e->Message); }
    if (e->Kind == GW_EV_DONE) ev->ready = 1;
    if (e->Kind == GW_EV_CANCELLED) ev->cancelado = 1;
}

typedef struct { const char* name; Container cont; MediaCodec codec; const char* manifesto; int w, h, frames, bps; const PipeTrack* tracks; int npistas; } Caso;

static const PipeTrack LADDER_G[2] = { { 320, 180, 300000, 0, "180p" }, { 160, 90, 120000, 0, "90p" } };

static int run_case(const Caso* k, EvGrav* ev)
{
    MediaSource* src = source_synthetic(k->w, k->h, 24, k->frames);
    MediaProfile p; GwFeedback fb; int rc;
    static PipeTrack one[1];
    if (!src) return -100;
    memset(&p, 0, sizeof(p)); p.Container = k->cont; p.VideoCodec = k->codec; p.SegmentMs = 1000; p.Mode = GW_VOD;
    if (k->cont == CONT_MP4_FILE) { p.Width = k->w; p.Height = k->h; p.BitrateBps = k->bps; }
    else if (k->tracks) { p.Renditions = k->tracks; p.RenditionCount = k->npistas; }
    else if (k->bps > 0) { one[0].Width = k->w; one[0].Height = k->h; one[0].BitrateBps = k->bps; one[0].Fps = 0; one[0].Name = "large"; p.Renditions = one; p.RenditionCount = 1; }
    else { p.Renditions = LADDER_G; p.RenditionCount = 2; }
    memset(ev, 0, sizeof(*ev)); memset(&fb, 0, sizeof(fb)); fb.Fn = on_event_rec; fb.User = ev;
    gw_rmtree(FOLDER_REC); gw_mkdir_p(FOLDER_REC);
    rc = gateway_run(src, &p, FOLDER_REC, &fb, 0);
    src->Close(src);
    return rc;
}

static long long g_bytes;
static void sum_file(void* user, const char* name, int is_dir)
{
    char p[512]; FILE* f; (void)user;
    if (is_dir) return;
    snprintf(p, sizeof(p), "%s/%s", FOLDER_REC, name);
    f = fopen(p, "rb");
    if (f) { fseek(f, 0, SEEK_END); g_bytes += ftell(f); fclose(f); }
}

static int exists(const char* name) { char p[512]; snprintf(p, sizeof(p), "%s/%s", FOLDER_REC, name); return gw_file_exists(p); }

// Saida inteira: o preparo diz que terminou e o manifesto esta la.
static const char* check_ok(const Caso* k, int rc, const EvGrav* ev, char* why, int tam)
{
    if (rc != 0 || ev->error || !ev->ready) { snprintf(why, (size_t)tam, "%s: the preparation without write failure did not end well (code %d%s%s)", k->name, rc, ev->msg[0] ? ": " : "", ev->msg); return why; }
    if (!exists(k->manifesto)) { snprintf(why, (size_t)tam, "%s: the preparation ended well and %s is not in the folder", k->name, k->manifesto); return why; }
    return 0;
}

// Gravacao que falhou: erro, nada de "pronto" e nada publicado.
static const char* check_failure(const Caso* k, const char* where, int rc, const EvGrav* ev, char* why, int tam)
{
    if (rc == 0 || ev->ready) { snprintf(why, (size_t)tam, "%s, write failing %s: the preparation ended as done (code %d)", k->name, where, rc); return why; }
    if (!ev->error) { snprintf(why, (size_t)tam, "%s, write failing %s: the preparation stopped without reporting an error (code %d%s)", k->name, where, rc, ev->cancelado ? ", came out as cancelled" : ""); return why; }
    if (exists(k->manifesto)) { snprintf(why, (size_t)tam, "%s, write failing %s: %s was published", k->name, where, k->manifesto); return why; }
    return 0;
}

// ---- Recording.FullDiskDoesNotPublish ---------------------------------------------------------
void test_full_disk_does_not_publish(TestResult* r)
{
    static const Caso CASES[3] = {
        { "HLS",          CONT_HLS_FMP4,  MEDIA_CODEC_H264, "master.m3u8",       320, 180, 48, 0 },
        { "DASH VP9",     CONT_DASH_WEBM, MEDIA_CODEC_VP9,  "manifest-vp9.mpd",  320, 180, 48, 0 },
        { "single MP4",    CONT_MP4_FILE,  MEDIA_CODEC_H264, "output.mp4",        320, 180, 48, 400000 },
    };
    char why[400]; const char* error; EvGrav ev; int i, j, rc, run = 0;

    t_start(r);
    for (i = 0; i < 3; i++)
    {
        const Caso* k = &CASES[i];
        long long total, cuts[5];
        if (!media_codec_available(k->codec)) continue;

        // 1) sem falha: a saida inteira, e quanto o preparo grava (pela propria gravacao conferida:
        //    inclui o que e regravado, que e o que a cota de teste conta)
        { long long b0 = gw_bytes_written(); rc = run_case(k, &ev); total = gw_bytes_written() - b0; }
        error = check_ok(k, rc, &ev, why, sizeof(why));
        T_ASSERT(r, !error, "%s", error);
        g_bytes = 0; gw_dir_list(FOLDER_REC, sum_file, 0);
        T_ASSERT(r, total > 100 && g_bytes > 100, "%s: the output has only %lld bytes", k->name, g_bytes);

        // 2) o disco "enche" em varios pontos: logo no comeco, no meio, perto do fim, no ultimo byte.
        //    O tamanho codificado varia um pouco de uma rodada para outra: se o preparo gravou menos
        //    que o corte (a cota sobrou), o corte vira o ultimo byte DESTA rodada e roda de novo.
        cuts[0] = 0; cuts[1] = total / 3; cuts[2] = total * 2 / 3; cuts[3] = total - total / 20; cuts[4] = total - 1;
        for (j = 0; j < 5; j++)
        {
            char where[80]; long long cut = cuts[j], didRecord = 0; int attempt;
            for (attempt = 0; attempt < 5; attempt++)
            {
                long long b0 = gw_bytes_written();
                gw_write_failure_after(cut);
                rc = run_case(k, &ev);
                didRecord = gw_bytes_written() - b0;
                if (gw_write_failure_happened()) break;
                cut = didRecord > 0 ? didRecord - 1 : 0;
            }
            gw_write_failure_after(-1);
            T_ASSERT(r, attempt < 5, "%s: in 5 rounds the simulated write never failed (last cut %lld, wrote %lld)", k->name, cut, didRecord);
            snprintf(where, sizeof(where), "after %lld of %lld bytes", cut, total);
            error = check_failure(k, where, rc, &ev, why, sizeof(why));
            T_ASSERT(r, !error, "%s", error);
        }

        // 3) e o proximo preparo, com o disco de volta, sai inteiro (nada ficou marcado)
        rc = run_case(k, &ev);
        error = check_ok(k, rc, &ev, why, sizeof(why));
        T_ASSERT(r, !error, "after the simulated failures, %s", error);
        run++;
    }
    if (run == 0) T_SKIP(r, "neither H.264 nor VP9 built in this build");
    printf("Recording.FullDiskDoesNotPublish: %d formats, 5 failure points each, none published\n", run);
}

// ---- Recording.RealFileSizeLimit ----------------------------------------------------------
// Uma pista de 1280x720 a 8 Mbps: cada segmento de 1 s passa de 64 KB, e o sistema recusa a
// gravacao alem do limite. Sem conferencia o segmento sai cortado e o manifesto e publicado.
void test_real_file_size_limit(TestResult* r)
{
    static const Caso HLS_BIG = { "HLS 720p", CONT_HLS_FMP4, MEDIA_CODEC_H264, "master.m3u8", 1280, 720, 48, 8000000 };
    char why[400]; const char* error; EvGrav ev; int rc;

    t_start(r);
    if (!getenv("RECORDING_REAL_LIMIT"))
        T_SKIP(r, "only runs on request, with the process file size limit on: (trap '' XFSZ; ulimit -f 64; RECORDING_REAL_LIMIT=1 ./unittests Recording.RealFileSizeLimit)");
    if (!media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 encoder not built in this build");
    rc = run_case(&HLS_BIG, &ev);
    error = check_failure(&HLS_BIG, "by the system limit", rc, &ev, why, sizeof(why));
    T_ASSERT(r, !error, "%s", error);
    printf("Recording.RealFileSizeLimit: the system refused the write, the preparation reported an error (%s) and nothing was published\n", ev.msg);
}

// ---- Output.BandwidthCoversThePeak (RELEASE.html, item 2.1.10) ----------------------------
// O player escolhe a pista pela largura declarada no master.m3u8. Declarada abaixo do que os
// segmentos de fato pedem, ele escolhe uma pista que a rede nao sustenta e trava. O BANDWIDTH tem
// de cobrir o segmento mais pesado (bits / duracao), e o AVERAGE-BANDWIDTH e o FRAME-RATE tem de
// estar la. A pista pede 100 kbps de um video com muito detalhe: o encoder passa disso.
static long long size_of(const char* name) { char p[512]; FILE* f; long long n = -1; if (snprintf(p, sizeof(p), "%s/%s", FOLDER_REC, name) >= (int)sizeof(p)) return -1; f = fopen(p, "rb"); if (f) { fseek(f, 0, SEEK_END); n = ftell(f); fclose(f); } return n; }

void test_bandwidth_covers_the_peak(TestResult* r)
{
    static const PipeTrack ONE[1] = { { 320, 180, 100000, 0, "180p" } };
    static const Caso HLS_BAIXA = { "HLS 100 kbps", CONT_HLS_FMP4, MEDIA_CODEC_H264, "master.m3u8", 320, 180, 96, 0, ONE, 1 };
    char why[400]; const char* error; EvGrav ev; int rc; char txt[8192], line[512]; FILE* f; size_t n;
    double dur = 0, peak = 0, total_bits = 0, total_s = 0; long long bw = 0, avg = 0; double fr = 0; char* p;

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 encoder not built in this build");
    rc = run_case(&HLS_BAIXA, &ev);
    error = check_ok(&HLS_BAIXA, rc, &ev, why, sizeof(why));
    T_ASSERT(r, !error, "%s", error);

    // pico e media reais, pelos segmentos da playlist da pista
    { char pl[512]; snprintf(pl, sizeof(pl), "%s/180p.m3u8", FOLDER_REC); f = fopen(pl, "rb"); }
    T_ASSERT(r, f != 0, "no track playlist");
    while (fgets(line, sizeof(line), f))
    {
        if (!strncmp(line, "#EXTINF:", 8)) dur = atof(line + 8);
        else if (strstr(line, ".m4s") && dur > 0)
        {
            long long b; line[strcspn(line, "\r\n")] = 0;
            b = size_of(line);
            if (b > 0) { double bps = (double)b * 8.0 / dur; if (bps > peak) peak = bps; total_bits += (double)b * 8.0; total_s += dur; }
            dur = 0;
        }
    }
    fclose(f);
    T_ASSERT(r, peak > 0 && total_s > 0, "found no segments in the track playlist");

    { char mp[512]; snprintf(mp, sizeof(mp), "%s/master.m3u8", FOLDER_REC); f = fopen(mp, "rb"); }
    T_ASSERT(r, f != 0, "no master.m3u8");
    n = fread(txt, 1, sizeof(txt) - 1, f); fclose(f); txt[n] = 0;
    p = strstr(txt, "BANDWIDTH="); if (p && p > txt && p[-1] != '-') bw = atoll(p + 10);
    p = strstr(txt, "AVERAGE-BANDWIDTH="); if (p) avg = atoll(p + 18);
    p = strstr(txt, "FRAME-RATE="); if (p) fr = atof(p + 11);
    printf("Output.BandwidthCoversThePeak: requested 100000, measured peak %.0f, mean %.0f; declared BANDWIDTH=%lld AVERAGE-BANDWIDTH=%lld FRAME-RATE=%.3f\n",
           peak, total_bits / total_s, bw, avg, fr);
    T_ASSERT(r, bw >= (long long)peak, "BANDWIDTH=%lld in master.m3u8, but the heaviest segment asks %.0f bps: the player may pick a track the network cannot sustain", bw, peak);
    T_ASSERT(r, avg > 0 && avg <= bw, "AVERAGE-BANDWIDTH missing or larger than BANDWIDTH (%lld, %lld)", avg, bw);
    T_ASSERT(r, fr > 23.0 && fr < 25.0, "FRAME-RATE missing or wrong (%.3f; the source has 24)", fr);
}

// ---- Output.DashBandwidthCoversThePeak (RELEASE.html, item 2.1.10) ------------------------
// O mesmo para o DASH em VP9: a bandwidth da Representation tem de cobrir o chunk mais pesado.
void test_dash_bandwidth_covers_the_peak(TestResult* r)
{
    static const PipeTrack ONE[1] = { { 320, 180, 100000, 0, "180p" } };
    static const Caso DASH_BAIXA = { "DASH VP9 100 kbps", CONT_DASH_WEBM, MEDIA_CODEC_VP9, "manifest-vp9.mpd", 320, 180, 96, 0, ONE, 1 };
    char why[400]; const char* error; EvGrav ev; int rc, nd = 0, k; char txt[16384]; FILE* f; size_t n; char* p;
    long long ds[256], bw = 0; double peak = 0;

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9)) T_SKIP(r, "VP9 encoder not built in this build");
    rc = run_case(&DASH_BAIXA, &ev);
    error = check_ok(&DASH_BAIXA, rc, &ev, why, sizeof(why));
    T_ASSERT(r, !error, "%s", error);
    { char mp[512]; snprintf(mp, sizeof(mp), "%s/manifest-vp9.mpd", FOLDER_REC); f = fopen(mp, "rb"); }
    T_ASSERT(r, f != 0, "no manifest");
    n = fread(txt, 1, sizeof(txt) - 1, f); fclose(f); txt[n] = 0;
    // duracoes da linha do tempo, na ordem (S com d e repeticao r)
    for (p = strstr(txt, "<S "); p && nd < 256; p = strstr(p + 3, "<S "))
    {
        char* q = strstr(p, " d=\""); char* rr = strstr(p, " r=\""); char* end = strstr(p, "/>"); long long d; int rep = 0;
        if (!q || !end || q > end) break;
        d = atoll(q + 4);
        if (rr && rr < end) rep = atoi(rr + 4);
        for (k = 0; k <= rep && nd < 256; k++) ds[nd++] = d;
    }
    p = strstr(txt, "<Representation id=\"vp9-180p\"");
    if (p) { p = strstr(p, "bandwidth=\""); if (p) bw = atoll(p + 11); }
    for (k = 0; k < nd; k++)
    {
        char name[64]; long long b; snprintf(name, sizeof(name), "chunk-vp9-180p-%d.webm", k + 1);
        b = size_of(name);
        if (b > 0 && ds[k] > 0) { double bps = (double)b * 8000.0 / (double)ds[k]; if (bps > peak) peak = bps; }
    }
    printf("Output.DashBandwidthCoversThePeak: requested 100000, measured peak %.0f in %d chunks; declared bandwidth=%lld\n", peak, nd, bw);
    T_ASSERT(r, nd > 0 && peak > 0, "did not find the timeline chunks");
    T_ASSERT(r, bw >= (long long)peak, "bandwidth=%lld in the manifest, but the heaviest chunk asks %.0f bps", bw, peak);
}

// ---- Output.TrackWithoutEncoderDoesNotPublish (RELEASE.html, item 2.1.5) ----------------------------
// Uma pista da escada que nenhum encoder aceita (nem o de software): o preparo tem de falhar
// inteiro e sem publicar. Antes o gateway avisava e seguia, e o manifesto listava a pista com
// a playlist vazia -- o player que a escolhesse parava.
void test_track_without_encoder_does_not_publish(TestResult* r)
{
    static const PipeTrack TWO[2] = { { 320, 180, 300000, 0, "180p" }, { 8192, 8192, 8000000, 0, "impossivel" } };
    static const Caso HLS_TWO = { "HLS with a track without encoder", CONT_HLS_FMP4, MEDIA_CODEC_H264, "master.m3u8", 320, 180, 48, 0, TWO, 2 };
    char why[400]; const char* error; EvGrav ev; MediaEncoderParams ep; MediaEncoder* e; int rc;

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 encoder not built in this build");
    // a pista tem de ser recusada por TODOS os degraus: o nivel mais alto do H.264 vai ate 4096 de lado
    memset(&ep, 0, sizeof(ep)); ep.Codec = MEDIA_CODEC_H264; ep.Width = 8192; ep.Height = 8192; ep.Fps = 24; ep.BitrateBps = 8000000;
    e = media_encoder_open(&ep);
    if (e) { e->Close(e); T_SKIP(r, "some H.264 encoder on this machine accepted 8192x8192: the test needs a track none accepts"); }

    rc = run_case(&HLS_TWO, &ev);
    error = check_failure(&HLS_TWO, "for lack of an encoder", rc, &ev, why, sizeof(why));
    T_ASSERT(r, !error, "%s", error);
    T_ASSERT(r, strstr(ev.msg, "impossivel") != 0, "the error does not say which track had no encoder: \"%s\"", ev.msg);
    T_ASSERT(r, !exists("180p.m3u8") && !exists("180p-0.m4s"), "the good track got to write files: the failure should come before writing anything");
    printf("Output.TrackWithoutEncoderDoesNotPublish: %s\n", ev.msg);
}

// ---- Recording.ReceivedFrames* (fase 8.5 do WebRTC) ------------------------------------------
// frag_recording grava, sem recodificar, quadros codificados que chegam de fora (a camera do
// navegador). Os quadros aqui sao do encoder H.264 do projeto, cada um com o proprio numero
// desenhado em 12 barras; depois o MP4 e lido de volta pelo MediaGateway e decodificado, e o
// numero de cada quadro e conferido. O timestamp e o do RTP (90 kHz) e passa de 2^32 no meio.

#include "frag_recording.h"
#include "media_source.h"
#include "gw_decode.h"

#define G85_L     320
#define G85_A     180
#define G85_QPS   15
#define G85_STEP (90000 / G85_QPS)
#define G85_BASE  (0xFFFFFFFFu - 20u * G85_STEP)   /* o 21o quadro ja passou de 2^32 */

static unsigned char g85_y[G85_L * G85_A], g85_u[G85_L * G85_A / 4], g85_v[G85_L * G85_A / 4];

static void g85_desenha(int number)
{
    memset(g85_y, 128, sizeof g85_y);
    memset(g85_u, 128, sizeof g85_u);
    memset(g85_v, 128, sizeof g85_v);
    for (int bit = 0; bit < 12; bit++)
    {
        unsigned char cor = (number >> bit) & 1 ? 235 : 16;
        for (int y = 40; y < 140; y++) memset(g85_y + y * G85_L + 8 + bit * 24, cor, 16);
    }
    for (int i = 0; i < G85_L; i++) g85_y[170 * G85_L + i] = (unsigned char)(i * 7 + number * 13);   // um pouco de movimento
}

static int g85_read_number(const GwImage* im)
{
    int n = 0;
    for (int bit = 0; bit < 12; bit++)
    {
        int x = (8 + bit * 24 + 8) * im->Width / G85_L, y = 90 * im->Height / G85_A;
        if (im->Planes[0][y * im->Strides[0] + x] > 128) n |= 1 << bit;
    }
    return n;
}

typedef struct { uint8_t* d; int n; int key; } G85Frame;

/* 'quadros' quadros numerados de 0; chave_em(i) forca quadro-chave (0 = so o primeiro e os que o
 * encoder puser sozinho, com GOP de 1000). */
static int g85_encode(G85Frame* q, int frames, int gop, const int* force, int nforca)
{
    MediaEncoderParams p;
    memset(&p, 0, sizeof p);
    p.Codec = MEDIA_CODEC_H264; p.Width = G85_L; p.Height = G85_A; p.Fps = G85_QPS; p.BitrateBps = 800000;
    p.Accel = MEDIA_ACCEL_SOFTWARE; p.Threads = 1; p.GopFrames = gop;
    MediaEncoder* e = media_encoder_open(&p);
    if (!e) return 0;
    int left = 0;
    for (int i = 0; i < frames; i++)
    {
        MediaFrame fr;
        MediaPacket pk;
        g85_desenha(i);
        memset(&fr, 0, sizeof fr);
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = G85_L; fr.Height = G85_A;
        fr.Y = g85_y; fr.StrideY = G85_L; fr.U = g85_u; fr.StrideU = G85_L / 2; fr.V = g85_v; fr.StrideV = G85_L / 2;
        fr.Pts = i;
        for (int k = 0; k < nforca; k++) if (force[k] == i) fr.KeyFrame = 1;
        if (e->SendFrame(e, &fr) < 0) break;
        while (left < frames && e->ReceivePacket(e, &pk) == 1 && pk.Size > 0)
        {
            q[left].d = (uint8_t*)malloc((size_t)pk.Size);
            memcpy(q[left].d, pk.Data, (size_t)pk.Size);
            q[left].n = pk.Size;
            q[left].key = pk.KeyFrame;
            left++;
        }
    }
    e->Close(e);
    return left;
}

static void g85_release(G85Frame* q, int n) { for (int i = 0; i < n; i++) free(q[i].d); }

/* Le o MP4 pelo MediaGateway e decodifica: numeros em ordem, tempos (us) e a resolucao. */
static int g85_read_mp4(const char* arq, int* nums, long long* pts, int max, int* w, int* h)
{
    MediaSource* src = source_file_open(arq);
    if (!src) return -1;
    MediaStreamInfo info[4];
    int k = 0, v = -1, n = 0;
    if (src->Info(src, info, 4, &k) >= 0) for (int i = 0; i < k; i++) if (info[i].Type == MSTREAM_VIDEO) { v = i; break; }
    GwVideoDec* d = v >= 0 ? gw_vdec_open_accel(MEDIA_CODEC_H264, MEDIA_ACCEL_SOFTWARE) : NULL;
    if (!d) { src->Close(src); return -2; }
    *w = info[v].Width; *h = info[v].Height;
    GwPacket pk;
    GwImage im;
    for (;;)
    {
        memset(&pk, 0, sizeof pk);
        int r = src->Read(src, &pk);
        if (r <= 0) break;
        if (pk.Stream != v) continue;
        if (n < max) pts[n < max ? n : 0] = pk.Pts;
        if (gw_vdec_send(d, pk.Data, pk.Size) < 0) break;
        while (gw_vdec_next(d, &im) == 1) { if (n < max) nums[n] = g85_read_number(&im); n++; }
    }
    gw_vdec_send(d, NULL, 0);
    while (gw_vdec_next(d, &im) == 1) { if (n < max) nums[n] = g85_read_number(&im); n++; }
    gw_vdec_close(&d);
    src->Close(src);
    return n;
}

void test_received_frames_mp4(TestResult* r)
{
    enum { N = 90 };
    static G85Frame q[N];
    static int nums[N + 8];
    static long long pts[N + 8];
    char dir_path[512], arq[600], why[160] = "";
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264) || !gw_vdec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 not built in this build");
    int nq = g85_encode(q, N, 30, NULL, 0);
    T_ASSERT(r, nq == N && q[0].key, "the encoder returned %d of %d frames (first keyframe: %d)", nq, N, nq ? q[0].key : 0);
    snprintf(dir_path, sizeof dir_path, "%s/q85mp4", t_tmp("recording85"));
    gw_rmtree(dir_path);

    FragRecordingConfig c;
    memset(&c, 0, sizeof c);
    c.folder = dir_path; c.format = FRAG_RECORD_MP4; c.codec = MEDIA_CODEC_H264;
    const char* m = NULL;
    FragRecording* g = frag_recording_open(&c, &m);
    T_ASSERT(r, g != NULL, "frag_recording_open: %s", m ? m : "?");
    /* outra gravacao na mesma pasta: recusada */
    FragRecording* another = frag_recording_open(&c, &m);
    int recusou = another == NULL && m && !strcmp(m, "already exists");
    if (another) frag_recording_close(another, NULL);

    int a = frag_recording_frame(g, q[1].d, q[1].n, G85_BASE - G85_STEP, 0);   /* antes do 1o quadro-chave */
    int outside = 0;
    for (int i = 0; i < N; i++)
    {
        frag_recording_frame(g, q[i].d, q[i].n, G85_BASE + (uint32_t)i * G85_STEP, q[i].key);
        if (i == 40) outside = frag_recording_frame(g, q[i].d, q[i].n, G85_BASE + (uint32_t)i * G85_STEP, q[i].key);   /* repetido */
    }
    FragRecordingCounters ct;
    int rc = frag_recording_close(g, &ct);
    snprintf(arq, sizeof arq, "%s/source.mp4", dir_path);
    int w = 0, h = 0;
    int n = g85_read_mp4(arq, nums, pts, N + 8, &w, &h);
    int jumps = 0, first_wrong = -1;
    for (int i = 0; i < n && i < N; i++) if (nums[i] != i) { jumps++; if (first_wrong < 0) first_wrong = i; }
    int times = 0;
    for (int i = 1; i < n && i < N; i++)
    {
        long long d = pts[i] - pts[i - 1];
        if (d < 66000 || d > 67700) { times++; if (!why[0]) snprintf(why, sizeof why, "frame %d at %lld us from the previous one", i, d); }
    }
    char output[600];
    snprintf(output, sizeof output, "%s/output.mp4", dir_path);
    g85_release(q, nq);
    printf("Recording.ReceivedFramesMp4: %lld written of %lld received (%lld before the keyframe, %lld out of order), %lld keyframes, %dx%d at %.2f qps, %lld ms, max write %lld us\n",
           ct.recorded, ct.received, ct.before_key, ct.out_of_order, ct.key_count, ct.width, ct.height, ct.qps, (long long)(ct.duration_us / 1000), ct.write_max_us);
    T_ASSERT(r, recusou, "a second recording in the same folder was accepted (%s)", m ? m : "-");
    T_ASSERT(r, rc == 0 && !ct.failed, "the recording did not publish (rc %d, failed %d)", rc, ct.failed);
    T_ASSERT(r, a == 0 && ct.before_key == 1, "frame before the first keyframe: returned %d, counted %lld", a, ct.before_key);
    T_ASSERT(r, outside == 0 && ct.out_of_order == 1, "repeated frame: returned %d, counted %lld", outside, ct.out_of_order);
    T_ASSERT(r, ct.recorded == N && ct.key_count == 3 && ct.width == G85_L && ct.height == G85_A, "recorded %lld, keys %lld, %dx%d", ct.recorded, ct.key_count, ct.width, ct.height);
    T_ASSERT(r, ct.qps > 14.9 && ct.qps < 15.1, "estimated rate %.2f (expected 15)", ct.qps);
    T_ASSERT(r, !gw_file_exists(output), "the working name (output.mp4) stayed in the folder");
    T_ASSERT(r, n == N && w == G85_L && h == G85_A, "the MP4 read back gave %d frames (of %d), %dx%d", n, N, w, h);
    T_ASSERT(r, jumps == 0, "%d frames out of place; the first, %d, has number %d", jumps, first_wrong, first_wrong >= 0 ? nums[first_wrong] : -1);
    T_ASSERT(r, times == 0, "MP4 times off 1/15 s (RTP timestamp unwrap?): %s", why);
    T_ASSERT(r, ct.duration_us > 5900000 && ct.duration_us < 5940000, "duracao %lld us (esperada 89/15 s)", (long long)ct.duration_us);
    gw_rmtree(dir_path);
}

/* Le a playlist de video do HLS: quantos segmentos e a duracao de cada (s). */
static int g85_playlist(const char* arq, double* dur, int max)
{
    FILE* f = fopen(arq, "rb");
    if (!f) return -1;
    char l[512];
    int n = 0;
    while (fgets(l, sizeof l, f)) if (!strncmp(l, "#EXTINF:", 8)) { if (n < max) dur[n] = atof(l + 8); n++; }
    fclose(f);
    return n;
}

void test_received_frames_hls(TestResult* r)
{
    enum { N = 110 };
    char dir_path[512], arq[600];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 not built in this build");
    snprintf(dir_path, sizeof dir_path, "%s/q85hls", t_tmp("recording85"));
    gw_rmtree(dir_path);
    FragRecordingConfig c;
    memset(&c, 0, sizeof c);
    c.folder = dir_path; c.format = FRAG_RECORD_HLS; c.codec = MEDIA_CODEC_H264; c.segment_ms = 2000;
    FragRecording* g = frag_recording_open(&c, NULL);
    T_ASSERT(r, g != NULL, "frag_recording_open");
    /* como o navegador: quadro-chave so no comeco e quando pedido; o pedido chega 2 quadros depois,
     * como pela rede. Codifica um a um, gravando e perguntando a cada quadro */
    int requests = 0, request_in = -1;
    MediaEncoderParams p;
    memset(&p, 0, sizeof p);
    p.Codec = MEDIA_CODEC_H264; p.Width = G85_L; p.Height = G85_A; p.Fps = G85_QPS; p.BitrateBps = 800000;
    p.Accel = MEDIA_ACCEL_SOFTWARE; p.Threads = 1; p.GopFrames = 1000;
    MediaEncoder* e = media_encoder_open(&p);
    T_ASSERT(r, e != NULL, "encoder H.264");
    int nq = 0;
    for (int i = 0; i < N; i++)
    {
        MediaFrame fr;
        MediaPacket pk;
        g85_desenha(i);
        memset(&fr, 0, sizeof fr);
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = G85_L; fr.Height = G85_A;
        fr.Y = g85_y; fr.StrideY = G85_L; fr.U = g85_u; fr.StrideU = G85_L / 2; fr.V = g85_v; fr.StrideV = G85_L / 2;
        fr.Pts = i;
        if (request_in >= 0 && i == request_in + 2) { fr.KeyFrame = 1; request_in = -1; }
        e->SendFrame(e, &fr);
        while (nq < N && e->ReceivePacket(e, &pk) == 1 && pk.Size > 0)
        {
            frag_recording_frame(g, pk.Data, pk.Size, G85_BASE + (uint32_t)nq * G85_STEP, pk.KeyFrame);
            nq++;
        }
        if (request_in < 0 && frag_recording_wants_key(g, 0)) { frag_recording_wants_key(g, 1); requests++; request_in = i; }
    }
    e->Close(e);
    FragRecordingCounters ct;
    int rc = frag_recording_close(g, &ct);
    double dur[32];
    snprintf(arq, sizeof arq, "%s/hls/video.m3u8", dir_path);
    int ns = g85_playlist(arq, dur, 32);
    char master[600];
    snprintf(master, sizeof master, "%s/hls/master.m3u8", dir_path);
    double total = 0, larger = 0;
    for (int i = 0; i < ns && i < 32; i++) { total += dur[i]; if (dur[i] > larger) larger = dur[i]; }
    printf("Recording.ReceivedFramesHls: %lld written, %lld keyframes, %lld cuts, %d requests; %d segments, %.3f s in total, longest %.3f s; first %.3f %.3f\n",
           ct.recorded, ct.key_count, ct.segment_count, requests, ns, total, larger, ns > 0 ? dur[0] : 0, ns > 1 ? dur[1] : 0);
    T_ASSERT(r, rc == 0 && !ct.failed && gw_file_exists(master), "did not publish (rc %d, failed %d, master %d)", rc, ct.failed, gw_file_exists(master));
    T_ASSERT(r, nq == N && ct.recorded == N, "%lld written of %d encoded", ct.recorded, nq);
    /* 110 quadros a 15 qps = 7,33 s; pedido quando o segmento chega a 2 s, chave 2 quadros depois:
     * cortes em 2,13, 4,27 e 6,40 s; o ultimo segmento (0,93 s) passa do minimo do sink (0,5 s) */
    T_ASSERT(r, requests == 3 && ct.key_count == 1 + requests && ct.segment_count == requests, "%d requests, %lld keys, %lld cuts (expected 3, 4, 3)", requests, ct.key_count, ct.segment_count);
    T_ASSERT(r, ns == 4, "%d segments in the playlist (expected 4)", ns);
    T_ASSERT(r, total > 7.2 && total < 7.45 && larger < 2.2, "durations: total %.3f s, max %.3f s", total, larger);
    T_ASSERT(r, frag_recording_wants_key(NULL, 0) == 0, "without a recording, wants_key returned 1");
    gw_rmtree(dir_path);
}

void test_received_frames_cases(TestResult* r)
{
    enum { N = 31 };
    static G85Frame q[N];
    char dir_path[512], arq[600];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264) || !gw_vdec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 not built in this build");
    FragRecordingConfig c;
    memset(&c, 0, sizeof c);
    c.format = FRAG_RECORD_MP4; c.codec = MEDIA_CODEC_H264;
    const char* m = NULL;
    /* (a) config: sem pasta, codec que nao e H.264 */
    FragRecording* g = frag_recording_open(&c, &m);
    int without_folder = !g && m;
    snprintf(dir_path, sizeof dir_path, "%s/q85cases", t_tmp("recording85"));
    gw_rmtree(dir_path);
    c.folder = dir_path; c.codec = MEDIA_CODEC_VP9;
    g = frag_recording_open(&c, &m);
    int without_vp9 = !g && !gw_dir_exists(dir_path);
    c.codec = MEDIA_CODEC_H264;
    /* (b) nenhum quadro-chave: nada publicado e a pasta some */
    int nq = g85_encode(q, N, 30, NULL, 0);
    T_ASSERT(r, nq == N, "the encoder returned %d of %d frames", nq, N);
    g = frag_recording_open(&c, &m);
    for (int i = 1; i < 10; i++) frag_recording_frame(g, q[i].d, q[i].n, (uint32_t)i * G85_STEP, 0);
    FragRecordingCounters ct;
    int rc_empty = frag_recording_close(g, &ct);
    int empty_ok = rc_empty == -1 && ct.before_key == 9 && ct.recorded == 0 && !gw_dir_exists(dir_path);
    /* (c) SPS/PPS muda no meio (outra resolucao): para ali e o que ja tinha fica valido */
    G85Frame other[1];
    MediaEncoderParams p;
    memset(&p, 0, sizeof p);
    p.Codec = MEDIA_CODEC_H264; p.Width = 160; p.Height = 96; p.Fps = G85_QPS; p.BitrateBps = 300000;
    p.Accel = MEDIA_ACCEL_SOFTWARE; p.Threads = 1;
    MediaEncoder* e = media_encoder_open(&p);
    T_ASSERT(r, e != NULL, "encoder 160x96");
    {
        static unsigned char y[160 * 96], u[80 * 48], v[80 * 48];
        memset(y, 100, sizeof y); memset(u, 128, sizeof u); memset(v, 128, sizeof v);
        MediaFrame fr; MediaPacket pk;
        memset(&fr, 0, sizeof fr);
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = 160; fr.Height = 96;
        fr.Y = y; fr.StrideY = 160; fr.U = u; fr.StrideU = 80; fr.V = v; fr.StrideV = 80; fr.KeyFrame = 1;
        e->SendFrame(e, &fr);
        other[0].d = NULL; other[0].n = 0;
        if (e->ReceivePacket(e, &pk) == 1 && pk.Size > 0) { other[0].d = (uint8_t*)malloc((size_t)pk.Size); memcpy(other[0].d, pk.Data, (size_t)pk.Size); other[0].n = pk.Size; other[0].key = pk.KeyFrame; }
        e->Close(e);
    }
    T_ASSERT(r, other[0].n > 0 && other[0].key, "160x96 keyframe");
    g = frag_recording_open(&c, &m);
    for (int i = 0; i < 20; i++) frag_recording_frame(g, q[i].d, q[i].n, (uint32_t)i * G85_STEP, q[i].key);
    int swap_item = frag_recording_frame(g, other[0].d, other[0].n, 20u * G85_STEP, 1);
    for (int i = 21; i < N; i++) frag_recording_frame(g, q[i].d, q[i].n, (uint32_t)i * G85_STEP, q[i].key);   /* inclui o quadro-chave 30 */
    int rc_switch = frag_recording_close(g, &ct);
    static int nums[64];
    static long long pts[64];
    int w = 0, h = 0;
    snprintf(arq, sizeof arq, "%s/source.mp4", dir_path);
    int n = g85_read_mp4(arq, nums, pts, 64, &w, &h);
    int certos = 0;
    for (int i = 0; i < n && i < 20; i++) certos += nums[i] == i;
    free(other[0].d);
    g85_release(q, nq);
    printf("Recording.ReceivedFramesCases: parameter change: returned %d, stopped %d, %lld written, %lld after stopping; the MP4 has %d frames (%d right) %dx%d\n",
           swap_item, ct.stopped_by_params, ct.recorded, ct.after_stop, n, certos, w, h);
    T_ASSERT(r, without_folder, "config without a folder was accepted");
    T_ASSERT(r, without_vp9, "VP9 was accepted (or created the folder)");
    T_ASSERT(r, empty_ok, "without a keyframe: rc %d, %lld before the keyframe, %lld written, folder %s", rc_empty, ct.before_key, ct.recorded, gw_dir_exists(dir_path) ? "stayed" : "apagada");
    T_ASSERT(r, swap_item == 0 && ct.stopped_by_params && rc_switch == 0 && ct.recorded == 20 && ct.after_stop == 11,
             "SPS/PPS change: returned %d, stopped %d, rc %d, %lld written, %lld after stopping", swap_item, ct.stopped_by_params, rc_switch, ct.recorded, ct.after_stop);
    T_ASSERT(r, n == 20 && certos == 20 && w == G85_L && h == G85_A, "the MP4 after the change: %d frames, %d right, %dx%d", n, certos, w, h);
    gw_rmtree(dir_path);
}


// ---- Fase 8.9: gravacao continua (frag_continuous) -------------------------------------------------
// MP4 em partes: cada parte comeca num quadro-chave depois de parte_ms, a escrita e na thread da
// gravacao (quem entrega so poe na fila), e a resolucao que muda no meio abre uma parte nova em vez
// de parar. Os numeros desenhados lidos de volta de todas as partes, em ordem, sao 0..N-1 sem buraco.

#include "frag_continuous.h"
#ifdef _WIN32
#include <windows.h>
static void g89_sleep(int ms) { Sleep((DWORD)ms); }
#else
#include <unistd.h>
static void g89_sleep(int ms) { usleep((useconds_t)ms * 1000); }
#endif

/* quadros numerados de 'primeiro', em w x h (as barras na mesma proporcao de G85) */
static int g89_encode(G85Frame* q, int frames, int first, int w, int h, int gop)
{
    MediaEncoderParams p;
    memset(&p, 0, sizeof p);
    p.Codec = MEDIA_CODEC_H264; p.Width = w; p.Height = h; p.Fps = G85_QPS; p.BitrateBps = 600000;
    p.Accel = MEDIA_ACCEL_SOFTWARE; p.Threads = 1; p.GopFrames = gop;
    MediaEncoder* e = media_encoder_open(&p);
    if (!e) return 0;
    uint8_t* y = (uint8_t*)malloc((size_t)w * h), *u = (uint8_t*)malloc((size_t)w * h / 4), *v = (uint8_t*)malloc((size_t)w * h / 4);
    int left = 0;
    for (int i = 0; y && u && v && i < frames; i++)
    {
        int num = first + i;
        memset(y, 128, (size_t)w * h); memset(u, 128, (size_t)w * h / 4); memset(v, 128, (size_t)w * h / 4);
        for (int bit = 0; bit < 12; bit++)
        {
            unsigned char cor = (num >> bit) & 1 ? 235 : 16;
            int x0 = (8 + bit * 24) * w / G85_L, lw = 16 * w / G85_L;
            for (int yy = 40 * h / G85_A; yy < 140 * h / G85_A; yy++) memset(y + yy * w + x0, cor, (size_t)lw);
        }
        for (int k = 0; k < w; k++) y[(h - 10) * w + k] = (unsigned char)(k * 7 + num * 13);
        MediaFrame fr; MediaPacket pk;
        memset(&fr, 0, sizeof fr);
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = w; fr.Height = h;
        fr.Y = y; fr.StrideY = w; fr.U = u; fr.StrideU = w / 2; fr.V = v; fr.StrideV = w / 2;
        fr.Pts = i;
        if (e->SendFrame(e, &fr) < 0) break;
        while (left < frames && e->ReceivePacket(e, &pk) == 1 && pk.Size > 0)
        {
            q[left].d = (uint8_t*)malloc((size_t)pk.Size);
            memcpy(q[left].d, pk.Data, (size_t)pk.Size);
            q[left].n = pk.Size; q[left].key = pk.KeyFrame;
            left++;
        }
    }
    free(y); free(u); free(v);
    e->Close(e);
    return left;
}

/* le as partes em ordem (partes.txt): numeros concatenados; devolve quantas partes */
static int g89_read_parts(const char* dir_path, int* nums, int max, int* total, int* ws, int* hs, long long* ini, int maxp, int* begins_key)
{
    char arq[700], line[256];
    snprintf(arq, sizeof arq, "%s/partes.txt", dir_path);
    FILE* f = fopen(arq, "r");
    if (!f) return -1;
    int np = 0; *total = 0;
    static long long pts[512];
    while (fgets(line, sizeof line, f) && np < maxp)
    {
        char name[64]; long long i0, dur, q; int w, h;
        if (line[0] == '#' || sscanf(line, "%63s %lld %lld %lld %d %d", name, &i0, &dur, &q, &w, &h) != 6) continue;
        char mp4[800];
        snprintf(mp4, sizeof mp4, "%s/%s/source.mp4", dir_path, name);
        int lw = 0, lh = 0;
        int n = g85_read_mp4(mp4, nums + *total, pts, max - *total, &lw, &lh);
        if (n < 0) { fclose(f); return -2; }
        ws[np] = lw; hs[np] = lh; ini[np] = i0;
        /* o primeiro quadro da parte e chave: o MP4 abriu e decodificou desde o primeiro (n > 0 e o
           numero do primeiro e o seguinte ao ultimo da parte anterior -- conferido por quem chama) */
        begins_key[np] = n > 0;
        *total += n;
        np++;
    }
    fclose(f);
    return np;
}

void test_continuous_parts_without_gap(TestResult* r)
{
    enum { N = 150 };
    static G85Frame q[N];
    static int nums[N + 16];
    char dir_path[512];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264) || !gw_vdec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 not built in this build");
    int nq = g85_encode(q, N, 30, NULL, 0);
    T_ASSERT(r, nq == N && q[0].key, "the encoder returned %d of %d frames", nq, N);
    snprintf(dir_path, sizeof dir_path, "%s/c89", t_tmp("recording89"));
    gw_rmtree(dir_path);
    FragContinuousConfig c;
    memset(&c, 0, sizeof c);
    c.folder = dir_path; c.format = FRAG_RECORD_MP4; c.codec = MEDIA_CODEC_H264; c.part_ms = 3000;
    const char* m = NULL;
    FragContinuous* f = frag_continuous_open(&c, &m);
    T_ASSERT(r, f != NULL, "frag_continuous_open: %s", m ? m : "?");
    FragContinuousConfig hls = c; hls.format = FRAG_RECORD_HLS;
    char another[600]; snprintf(another, sizeof another, "%s-hls", dir_path); hls.folder = another;
    int refused_hls = frag_continuous_open(&hls, &m) == NULL;
    int wanted = 0, wanted_early = 0;
    for (int i = 0; i < N; i++)
    {
        frag_continuous_frame(f, q[i].d, q[i].n, G85_BASE + (uint32_t)i * G85_STEP, q[i].key);
        if (i == 20 || i == 50)
        {
            /* espera a thread alcancar; aos 1,3 s nao quer chave, aos 3,3 s quer */
            int k = 0;
            for (int t = 0; t < 200; t++) { FragContinuousCounters x; frag_continuous_counters(f, &x); if (x.ct.received >= i + 1) break; g89_sleep(5); }
            k = frag_continuous_wants_key(f, 0);
            if (i == 20) wanted_early = k; else { wanted = k; frag_continuous_wants_key(f, 1); }
        }
    }
    int wanted_after_of_request = frag_continuous_wants_key(f, 0);
    FragContinuousCounters ct;
    int rc = frag_continuous_close(f, &ct);
    static int ws[8], hs[8], begins[8]; static long long ini[8];
    int total = 0;
    int np = g89_read_parts(dir_path, nums, N + 16, &total, ws, hs, ini, 8, begins);
    int jumps = 0, first = -1;
    for (int i = 0; i < total && i < N; i++) if (nums[i] != i) { jumps++; if (first < 0) first = i; }
    g85_release(q, nq);
    printf("Recording.ContinuousPartsWithoutGap: %d parts (%d published), starts %lld %lld %lld ms, %d frames read of %lld written, max call %lld us, max write %lld us, max queue %d\n",
           ct.parts, ct.parts_published, ini[0], ini[1], ini[2], total, ct.ct.recorded, ct.call_max_us, ct.ct.write_max_us, ct.queue_max);
    T_ASSERT(r, refused_hls, "HLS parts should be refused");
    T_ASSERT(r, rc == 0 && np == 3 && ct.parts == 3 && ct.parts_published == 3, "rc %d, %d parts read (expected 3: cuts at the 4 and 8 s keyframes)", rc, np);
    T_ASSERT(r, ini[0] == 0 && ini[1] == 4000 && ini[2] == 8000, "part starts %lld %lld %lld ms (expected 0, 4000, 8000)", ini[0], ini[1], ini[2]);
    T_ASSERT(r, total == N && jumps == 0, "%d frames in the parts (of %d), %d out of place; the first, %d, has %d", total, N, jumps, first, first >= 0 ? nums[first] : -1);
    T_ASSERT(r, ct.ct.recorded == N && ct.ct.key_count == 5 && ct.dropped_queue == 0, "written %lld, keyframes %lld, dropped in the queue %lld", ct.ct.recorded, ct.ct.key_count, ct.dropped_queue);
    T_ASSERT(r, !wanted_early && wanted && !wanted_after_of_request, "wants keyframe: at 1.3 s %d (0), at 3.3 s %d (1), after the request %d (0)", wanted_early, wanted, wanted_after_of_request);
    T_ASSERT(r, ct.call_max_us < 5000, "the delivering call took %lld us (it only copies into the queue)", ct.call_max_us);
    gw_rmtree(dir_path);
}

void test_continuous_resolution_change(TestResult* r)
{
    enum { N1 = 45, N2 = 30 };
    static G85Frame a[N1], b[N2];
    static int nums[N1 + N2 + 16];
    char dir_path[512];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264) || !gw_vdec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 not built in this build");
    int na = g89_encode(a, N1, 0, 320, 180, 30), nb = g89_encode(b, N2, N1, 160, 90, 30);
    T_ASSERT(r, na == N1 && nb == N2 && a[0].key && b[0].key, "encoders: %d and %d frames", na, nb);
    snprintf(dir_path, sizeof dir_path, "%s/r89", t_tmp("recording89"));
    gw_rmtree(dir_path);
    FragContinuousConfig c;
    memset(&c, 0, sizeof c);
    c.folder = dir_path; c.format = FRAG_RECORD_MP4; c.codec = MEDIA_CODEC_H264; c.part_ms = 60000;
    FragContinuous* f = frag_continuous_open(&c, NULL);
    T_ASSERT(r, f != NULL, "frag_continuous_open");
    for (int i = 0; i < N1 + N2; i++)
    {
        G85Frame* x = i < N1 ? &a[i] : &b[i - N1];
        frag_continuous_frame(f, x->d, x->n, 1000u + (uint32_t)i * G85_STEP, x->key);
    }
    FragContinuousCounters ct;
    int rc = frag_continuous_close(f, &ct);
    static int ws[8], hs[8], begins[8]; static long long ini[8];
    int total = 0;
    int np = g89_read_parts(dir_path, nums, N1 + N2 + 16, &total, ws, hs, ini, 8, begins);
    int jumps = 0;
    for (int i = 0; i < total; i++) if (nums[i] != i) jumps++;
    g85_release(a, na); g85_release(b, nb);
    printf("Recording.ContinuousResolutionChange: %d parts, %dx%d and %dx%d, second one starts at %lld ms, %d frames, changes %d\n", np, ws[0], hs[0], ws[1], hs[1], ini[1], total, ct.param_changes);
    T_ASSERT(r, rc == 0 && np == 2 && ct.param_changes == 1, "rc %d, %d parts (expected 2), swaps %d", rc, np, ct.param_changes);
    T_ASSERT(r, ws[0] == 320 && hs[0] == 180 && ws[1] == 160 && hs[1] == 90, "resolutions %dx%d and %dx%d", ws[0], hs[0], ws[1], hs[1]);
    T_ASSERT(r, ini[1] == N1 * 1000 / G85_QPS, "the second part starts at %lld ms (expected %d)", ini[1], N1 * 1000 / G85_QPS);
    T_ASSERT(r, total == N1 + N2 && jumps == 0, "%d frames in the parts (of %d), %d out of place", total, N1 + N2, jumps);
    T_ASSERT(r, !ct.ct.stopped_by_params && ct.ct.after_stop == 0, "the change cannot stop the recording (stopped %d, dropped %lld)", ct.ct.stopped_by_params, ct.ct.after_stop);
    gw_rmtree(dir_path);
}

// ---- Recording.ResolutionChangesOneFile: without parts, each resolution becomes another video, and no frame is lost ----
void test_resolution_changes_one_file(TestResult* r)
{
    enum { N = 30, SIZES = 3 };
    static G85Frame q[SIZES][N];
    static int nums[N + 16];
    static long long pts[N + 16];
    static const int W[SIZES] = { 160, 320, 160 }, H[SIZES] = { 90, 180, 90 };
    /* the second piece's folder belongs to somebody else in the first round: it is skipped, not touched */
    static const int PIECE[2][SIZES] = { { 0, 2, 3 }, { 0, 1, 2 } };
    char base[512], p[600];
    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264) || !gw_vdec_available(MEDIA_CODEC_H264)) T_SKIP(r, "H.264 not built in this build");
    for (int k = 0; k < SIZES; k++) T_ASSERT(r, g89_encode(q[k], N, k * N, W[k], H[k], 60) == N && q[k][0].key, "encoder %d", k);
    for (int hls = 0; hls < 2; hls++)
    {
        snprintf(base, sizeof base, "%s/one", t_tmp("recording_sizes"));
        gw_rmtree(t_tmp("recording_sizes"));
        if (!hls) gw_mkdir_p(frag_continuous_piece(p, sizeof p, base, 1));
        FragContinuousConfig c;
        memset(&c, 0, sizeof c);
        c.folder = base; c.format = hls ? FRAG_RECORD_HLS : FRAG_RECORD_MP4; c.codec = MEDIA_CODEC_H264; c.segment_ms = 500;
        FragContinuous* f = frag_continuous_open(&c, NULL);
        T_ASSERT(r, f != NULL, "frag_continuous_open");
        for (int i = 0; i < SIZES * N; i++) frag_continuous_frame(f, q[i / N][i % N].d, q[i / N][i % N].n, 1000u + (uint32_t)i * G85_STEP, q[i / N][i % N].key);
        FragContinuousCounters ct;
        int rc = frag_continuous_close(f, &ct);
        T_ASSERT(r, rc == 0 && ct.param_changes == 2 && ct.parts == 3 && ct.parts_published == 3 && ct.pieces == PIECE[hls][2] + 1, "hls %d: rc %d, %d changes, %d parts, %d published, %d pieces",
                 hls, rc, ct.param_changes, ct.parts, ct.parts_published, ct.pieces);
        T_ASSERT(r, ct.ct.received == SIZES * N && ct.ct.recorded == SIZES * N && !ct.ct.after_stop && !ct.ct.stopped_by_params, "hls %d: %lld received, %lld recorded, %lld after stopping",
                 hls, ct.ct.received, ct.ct.recorded, ct.ct.after_stop);
        T_ASSERT(r, frag_continuous_next_piece(base, 0) == ct.pieces, "the next piece is %d, of %d", frag_continuous_next_piece(base, 0), ct.pieces);
        for (int k = 0; k < SIZES; k++)
        {
            size_t n = strlen(frag_continuous_piece(p, sizeof p, base, PIECE[hls][k]));
            snprintf(p + n, sizeof p - n, hls ? "/hls/master.m3u8" : "/source.mp4");
            T_ASSERT(r, gw_file_exists(p), "%s is missing", p);
            if (hls) continue;
            int w = 0, h = 0, m = g85_read_mp4(p, nums, pts, N + 16, &w, &h), wrong = 0;
            for (int i = 0; i < m; i++) if (nums[i] != k * N + i) wrong++;
            T_ASSERT(r, m == N && !wrong && w == W[k] && h == H[k], "piece %d: %d frames (%d out of place), %dx%d", k, m, wrong, w, h);
        }
    }
    for (int k = 0; k < SIZES; k++) g85_release(q[k], N);
    gw_rmtree(t_tmp("recording_sizes"));
}
