//  Testes do pipeline de midia, em C.
//
//  Vieram dos executaveis soltos que existiam antes (webmtest, mkvtest, gwtest). O que eles
//  provam continua o mesmo; o que muda e que agora cada caso aparece no Gerenciador de Testes
//  e pode ser executado ou depurado isoladamente.
//
//  Todos sao AUTOCONTIDOS: cada um gera o que precisa numa pasta de trabalho propria, em vez
//  de depender de arquivo deixado por outro teste. Era assim que o gwtest dependia do
//  webmtest ter rodado antes.

#include "tests.h"
#include "media_codec.h"
#include "mux_webm.h"
#include "media_source.h"
#include "gw_decode.h"
#include "sync_gateway.h"
#include "gw_path.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#define LARG  320
#define HEIGHT   240
#define FPS    30
#define FRAMES 30

#define FOLDER t_tmp("")   /* por processo no CTest (ctest_core.h) */

static void file_path(char* out, int tam, const char* name)
{
    gw_mkdir_p(FOLDER);
    snprintf(out, (size_t)tam, "%s/%s", FOLDER, name);
}

// Imagem sintetica: gradiente que muda a cada quadro, para o encoder ter o que comprimir.
static void fills(unsigned char* y, unsigned char* u, unsigned char* v, int frame)
{
    int i, j;
    for (j = 0; j < HEIGHT; j++)
        for (i = 0; i < LARG; i++)
            y[j * LARG + i] = (unsigned char)((i + j + frame * 3) & 0xFF);
    memset(u, 128, (size_t)(LARG / 2) * (HEIGHT / 2));
    memset(v, 128, (size_t)(LARG / 2) * (HEIGHT / 2));
}

// Gera um arquivo WebM com QUADROS quadros no codec pedido. Devolve 0 em sucesso.
static int generate_webm(MediaCodec codec, const char* mux_id, const char* path, int* muxed)
{
    MediaEncoderParams p;
    MediaEncoder* enc;
    WebmMux* mux;
    unsigned char *y, *u, *v;
    int f, ok = 0;

    *muxed = 0;
    memset(&p, 0, sizeof(p));
    p.Codec = codec; p.Width = LARG; p.Height = HEIGHT; p.Fps = FPS; p.BitrateBps = 500000; p.Threads = 2;

    enc = media_encoder_open(&p);
    if (!enc) return -1;

    mux = webm_open(path, mux_id, LARG, HEIGHT, FPS, 0, 0, 0, 0, 0);
    if (!mux) { enc->Close(enc); return -2; }

    y = (unsigned char*)malloc(LARG * HEIGHT);
    u = (unsigned char*)malloc(LARG * HEIGHT / 4);
    v = (unsigned char*)malloc(LARG * HEIGHT / 4);

    for (f = 0; f < FRAMES; f++)
    {
        MediaFrame fr; MediaPacket pk;
        fills(y, u, v, f);
        memset(&fr, 0, sizeof(fr));
        fr.Kind = MEDIA_KIND_VIDEO; fr.Width = LARG; fr.Height = HEIGHT;
        fr.Y = y; fr.StrideY = LARG; fr.U = u; fr.StrideU = LARG / 2; fr.V = v; fr.StrideV = LARG / 2;
        fr.Pts = f;
        if (enc->SendFrame(enc, &fr) < 0) { ok = -3; break; }
        while (enc->ReceivePacket(enc, &pk) == 1)
        {
            webm_write_video(mux, (long long)(f * 1000 / FPS), pk.KeyFrame, pk.Data, pk.Size);
            (*muxed)++;
        }
    }

    if (ok == 0)
    {
        MediaPacket pk;
        enc->SendFrame(enc, 0);   // drena: sem isto faltam os ultimos quadros
        while (enc->ReceivePacket(enc, &pk) == 1)
        {
            webm_write_video(mux, (long long)(FRAMES * 1000 / FPS), pk.KeyFrame, pk.Data, pk.Size);
            (*muxed)++;
        }
    }

    webm_close(mux);
    enc->Close(enc);
    free(y); free(u); free(v);
    return ok;
}

// Le o arquivo de volta pelo mesmo caminho que o gateway usa e decodifica.
static int demux_and_decode(const char* path, int* packets, int* decoded)
{
    MediaSource* src;
    MediaStreamInfo st[4];
    GwVideoDec* dec;
    GwPacket pkt;
    int nst = 0;

    *packets = 0; *decoded = 0;

    src = source_file_open(path);
    if (!src) return -1;

    src->Info(src, st, 4, &nst);
    if (nst <= 0) { src->Close(src); return -2; }

    dec = gw_vdec_open(st[0].Codec);
    if (!dec) { src->Close(src); return -3; }

    while (src->Read(src, &pkt) == 1)
    {
        GwImage img;
        (*packets)++;
        if (gw_vdec_send(dec, pkt.Data, pkt.Size) < 0) continue;
        while (gw_vdec_next(dec, &img) == 1) (*decoded)++;
    }

    gw_vdec_send(dec, 0, 0);   // drena
    {
        GwImage img;
        while (gw_vdec_next(dec, &img) == 1) (*decoded)++;
    }

    gw_vdec_close(&dec);
    src->Close(src);
    return 0;
}

static void roundtrip(TestResult* r, MediaCodec codec, const char* mux_id, const char* file)
{
    char path[512];
    int muxed = 0, packets = 0, decoded = 0, rc;

    t_start(r);

    T_ASSERT(r, media_codec_available(codec),   "%s encoder not built in this build", media_codec_name(codec));
    T_ASSERT(r, media_decoder_available(codec), "%s decoder not built in this build", media_codec_name(codec));

    file_path(path, sizeof(path), file);

    rc = generate_webm(codec, mux_id, path, &muxed);
    T_ASSERT(r, rc == 0, "failed to generate the %s webm (code %d)", media_codec_name(codec), rc);
    T_ASSERT(r, muxed >= FRAMES, "expected at least %d muxed packets, got %d", FRAMES, muxed);

    rc = demux_and_decode(path, &packets, &decoded);
    T_ASSERT(r, rc == 0, "demux/decode failure (code %d)", rc);
    T_ASSERT(r, packets >= FRAMES, "expected at least %d packets in the demux, got %d", FRAMES, packets);
    T_ASSERT(r, decoded == FRAMES, "expected %d decoded frames, got %d", FRAMES, decoded);
}

void test_webm_roundtrip_vp9(TestResult* r) { roundtrip(r, MEDIA_CODEC_VP9, "V_VP9", "rt_vp9.webm"); }
void test_webm_roundtrip_av1(TestResult* r) { roundtrip(r, MEDIA_CODEC_AV1, "V_AV1", "rt_av1.webm"); }

// ---- gateway ponta a ponta --------------------------------------------------

typedef struct { int done, error, tracks; long long live; } EventsGw;

static void on_event(void* user, const GwEvent* e)
{
    EventsGw* g = (EventsGw*)user;
    switch (e->Kind)
    {
        case GW_EV_DONE:       g->done = 1; break;
        case GW_EV_ERROR:      g->error = 1; break;
        case GW_EV_TRACK_DONE: g->tracks++; break;
        case GW_EV_MEM:        g->live = (long long)e->MemAlloc - (long long)e->MemFree; break;
        default: break;
    }
}

static int g_chunks;
static void count_chunk(void* user, const char* name, int is_dir)
{ (void)user; if (!is_dir && strncmp(name, "chunk-", 6) == 0) g_chunks++; }

// Roda o gateway sobre um webm de entrada e devolve o balanco de memoria da rodada.
static int run_gateway(const char* input, MediaCodec output, Container container,
                        const char* folder_output, EventsGw* ev)
{
    MediaSource* src;
    MediaProfile p;
    GwFeedback fb;
    int rc;

    gw_rmtree(folder_output);
    gw_mkdir_p(folder_output);

    src = source_file_open(input);
    if (!src) return -1;

    memset(&p, 0, sizeof(p));
    p.Container = container;
    p.VideoCodec = output;
    p.SegmentMs = 1000;
    p.Mode = GW_VOD;
    p.Width = 160; p.Height = 120;   // forca escala: exercita decode -> escala -> encode
    p.Fps = 15;                      // forca reamostragem de taxa

    memset(ev, 0, sizeof(*ev));
    memset(&fb, 0, sizeof(fb));
    fb.Fn = on_event; fb.User = ev;

    g_chunks = 0;
    rc = gateway_run(src, &p, folder_output, &fb, 0);
    src->Close(src);
    gw_dir_list(folder_output, count_chunk, 0);
    return rc;
}

void test_gateway_dash_vp9(TestResult* r)
{
    char input[512], output[512], mpd[512];
    EventsGw ev;
    int muxed = 0, rc;

    t_start(r);
    T_ASSERT(r, media_codec_available(MEDIA_CODEC_VP9), "VP9 encoder not built in this build");

    file_path(input, sizeof(input), "gw_vp9.webm");
    file_path(output,   sizeof(output),   "gw_out_dash");

    rc = generate_webm(MEDIA_CODEC_VP9, "V_VP9", input, &muxed);
    T_ASSERT(r, rc == 0, "could not prepare the input (code %d)", rc);

    rc = run_gateway(input, MEDIA_CODEC_VP9, CONT_DASH_WEBM, output, &ev);
    T_ASSERT(r, rc == 0,   "gateway_run devolveu %d", rc);
    T_ASSERT(r, ev.done,   "the gateway did not emit the completion event");
    T_ASSERT(r, !ev.error,  "the gateway reported an error");
    T_ASSERT(r, g_chunks > 0, "no chunk was written");

    gw_path_join(mpd, sizeof(mpd), output, "manifest-vp9.mpd");
    T_ASSERT(r, gw_file_exists(mpd), "manifest-vp9.mpd was not generated");
}

void test_gateway_hls_h264(TestResult* r)
{
    char input[512], output[512];
    EventsGw ev;
    int muxed = 0, rc;

    t_start(r);
    T_ASSERT(r, media_codec_available(MEDIA_CODEC_VP9), "VP9 encoder not built in this build");

    file_path(input, sizeof(input), "gw_vp9_hls.webm");
    file_path(output,   sizeof(output),   "gw_out_hls");

    rc = generate_webm(MEDIA_CODEC_VP9, "V_VP9", input, &muxed);
    T_ASSERT(r, rc == 0, "could not prepare the input (code %d)", rc);

    // HLS nao passa pelo caminho segmento-paralelo: exercita o percurso por quadro,
    // com decode e drenagem proprios.
    rc = run_gateway(input, MEDIA_CODEC_H264, CONT_HLS_FMP4, output, &ev);
    T_ASSERT(r, rc == 0,  "gateway_run devolveu %d", rc);
    T_ASSERT(r, ev.done,  "the gateway did not emit the completion event");
    T_ASSERT(r, !ev.error, "the gateway reported an error");
}

void test_gateway_memory_does_not_grow(TestResult* r)
{
    char input[512], output[512];
    EventsGw ev;
    long long first = 0;
    int muxed = 0, rc, rodada;

    t_start(r);
    T_ASSERT(r, media_codec_available(MEDIA_CODEC_VP9), "VP9 encoder not built in this build");

    file_path(input, sizeof(input), "gw_vp9_mem.webm");
    file_path(output,   sizeof(output),   "gw_out_mem");

    rc = generate_webm(MEDIA_CODEC_VP9, "V_VP9", input, &muxed);
    T_ASSERT(r, rc == 0, "could not prepare the input (code %d)", rc);

    // O que importa nao e o valor de "vivos", e sim ele NAO CRESCER de uma rodada para a
    // outra: e assim que acumulo entre sessoes aparece.
    for (rodada = 1; rodada <= 3; rodada++)
    {
        rc = run_gateway(input, MEDIA_CODEC_VP9, CONT_DASH_WEBM, output, &ev);
        T_ASSERT(r, rc == 0 && ev.done && !ev.error, "round %d failed (code %d)", rodada, rc);

        if (rodada == 1) first = ev.live;
        else T_ASSERT(r, ev.live <= first,
                      "live memory grew: round 1 = %lld, round %d = %lld",
                      first, rodada, ev.live);
    }
}
