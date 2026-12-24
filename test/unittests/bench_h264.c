//  Medicao de encode H.264 com video REAL.
//
//  Existe para responder uma pergunta so: ligar o threading do openh264 acelera?
//  O threading estava desligado no codec_h264.c com um comentario culpando um crash no
//  h264_recv -- mas a causa raiz daquele crash era outra (ABI do openh264, campo rPsnr da
//  2.6.0 contra a DLL 2.5.1), e ja foi corrigida. Entao a premissa precisa ser remedida.
//
//  O que e cronometrado: SOMENTE as chamadas de encode. O decode do arquivo de entrada
//  acontece no mesmo laco, mas fica fora do relogio -- senao o custo do decode, que nao
//  muda entre as rodadas, diluiria a diferenca que se quer enxergar.
//
//  Nao e teste de regressao: se o arquivo nao estiver na maquina, ele se marca como PULADO.

#include "tests.h"
#include "media_codec.h"
#include "media_source.h"
#include "gw_decode.h"
#include "memory_pool.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
  #include <windows.h>
  static double now_ms(void)
  {
      LARGE_INTEGER f, t;
      QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t);
      return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
  }
#else
  #include <time.h>
  static double now_ms(void)
  {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
  }
#endif

// Video de referencia. BENCH_VIDEO troca o caminho (no Linux/WSL o padrao do Windows nao
// existe, e sem ele os benchmarks sao PULADOS -- e o executor diz isso).
#define INPUT_DEFAULT "E:\\videos\\8293503-hd_1920_1080_30fps.mp4"
static const char* input(void)
{
    const char* v = getenv("BENCH_VIDEO");
    return (v && v[0]) ? v : INPUT_DEFAULT;
}
#define INPUT   input()
#define MAX_FRAMES 150          // ~10 s a 30 fps: amostra grande o bastante para estabilizar

typedef struct
{
    MediaCodec Codec;
    int    Frames;
    int    Packets;
    double MsEncode;             // so o encode
    long long Bytes;             // bitstream produzido (para ver se a compressao mudou)
    char   Backend[96];
    unsigned char* Stream;        // copia do bitstream, para conferir que decodifica
    int    StreamUsed;
    int    StreamCap;
    int    Off[512];             // fronteira de cada pacote: VP9/AV1 decodificam um a um
    int    Tam[512];
    int    NPkt;
} Medida;

static void keep_stream(Medida* m, const MediaPacket* pk)
{
    if (!m->Stream) { m->StreamCap = 32 << 20; m->Stream = (unsigned char*)memop_alloc_raw((uint64)m->StreamCap); }
    if (!m->Stream || m->StreamUsed + pk->Size > m->StreamCap) return;
    if (m->NPkt >= 512) return;
    memcpy(m->Stream + m->StreamUsed, pk->Data, (size_t)pk->Size);
    m->Off[m->NPkt] = m->StreamUsed;
    m->Tam[m->NPkt] = pk->Size;
    m->NPkt++;
    m->StreamUsed += pk->Size;
}

// Decodifica o que o encoder produziu. E aqui que o crash historico aparecia: com varias
// slices ha mais NALs por camada, e era exatamente o que o h264_recv lia errado.
static int decode_of_return(const Medida* m, int* larg, int* height)
{
    GwVideoDec* d;
    GwImage img;
    int n = 0, i;

    *larg = 0; *height = 0;
    if (!m->Stream || m->NPkt <= 0) return -1;

    d = gw_vdec_open(m->Codec);
    if (!d) return -1;

    // UM pacote por vez. O H.264 toleraria o fluxo inteiro de uma vez (Annex-B se
    // autodelimita), mas VP9 e AV1 nao: cada chamada tem de receber um quadro.
    for (i = 0; i < m->NPkt; i++)
    {
        if (gw_vdec_send(d, m->Stream + m->Off[i], m->Tam[i]) < 0) continue;
        while (gw_vdec_next(d, &img) == 1) { n++; *larg = img.Width; *height = img.Height; }
    }
    gw_vdec_send(d, 0, 0);
    while (gw_vdec_next(d, &img) == 1) { n++; *larg = img.Width; *height = img.Height; }

    gw_vdec_close(&d);
    return n;
}

// Decodifica a entrada e encoda cada quadro, cronometrando so o encode.
static int measure(MediaCodec codec, int threads, int larg, int height, int fps, int limit, Medida* m)
{
    MediaSource* src;
    MediaStreamInfo st[4];
    GwVideoDec* dec;
    GwPacket pkt;
    GwImage img;
    MediaEncoderParams p;
    MediaEncoder* enc;
    int nst = 0;

    memset(m, 0, sizeof(*m));
    m->Codec = codec;

    src = source_file_open(INPUT);
    if (!src) return -1;
    src->Info(src, st, 4, &nst);
    if (nst <= 0) { src->Close(src); return -1; }

    dec = gw_vdec_open(st[0].Codec);
    if (!dec) { src->Close(src); return -1; }

    memset(&p, 0, sizeof(p));
    p.Codec = codec;
    p.Width = larg; p.Height = height; p.Fps = fps;
    p.BitrateBps = 6000000;
    p.Threads = threads;
    p.Accel = MEDIA_ACCEL_SOFTWARE;   // a pergunta e sobre o encoder de software

    enc = media_encoder_open(&p);
    if (!enc) { gw_vdec_close(&dec); src->Close(src); return -1; }
    snprintf(m->Backend, sizeof(m->Backend), "%s", enc->Backend ? enc->Backend : "?");

    while (m->Frames < limit && src->Read(src, &pkt) == 1)
    {
        if (gw_vdec_send(dec, pkt.Data, pkt.Size) < 0) continue;
        while (m->Frames < limit && gw_vdec_next(dec, &img) == 1)
        {
            MediaFrame fr; MediaPacket out;
            double t0;

            if (img.Width != larg || img.Height != height) continue;   // so o tamanho pedido

            memset(&fr, 0, sizeof(fr));
            fr.Kind = MEDIA_KIND_VIDEO; fr.Width = larg; fr.Height = height;
            fr.Y = img.Planes[0]; fr.StrideY = img.Strides[0];
            fr.U = img.Planes[1]; fr.StrideU = img.Strides[1];
            fr.V = img.Planes[2]; fr.StrideV = img.Strides[2];
            fr.Pts = m->Frames;

            t0 = now_ms();
            if (enc->SendFrame(enc, &fr) == 0)
                while (enc->ReceivePacket(enc, &out) == 1) { m->Packets++; m->Bytes += out.Size; keep_stream(m, &out); }
            m->MsEncode += now_ms() - t0;

            m->Frames++;
        }
    }

    {
        MediaPacket out;
        double t0 = now_ms();
        enc->SendFrame(enc, 0);
        while (enc->ReceivePacket(enc, &out) == 1) { m->Packets++; m->Bytes += out.Size; keep_stream(m, &out); }
        m->MsEncode += now_ms() - t0;
    }

    enc->Close(enc);
    gw_vdec_close(&dec);
    src->Close(src);
    return m->Frames > 0 ? 0 : -1;
}

static void reports(const char* label, const Medida* m)
{
    double fps = m->MsEncode > 0 ? (m->Frames * 1000.0 / m->MsEncode) : 0;
    printf("  %-14s %4d frames | encode %8.1f ms | %6.1f fps | %6.2f MB\n",
           label, m->Frames, m->MsEncode, fps, (double)m->Bytes / (1024.0 * 1024.0));
    fflush(stdout);
}

void test_h264_threads(TestResult* r)
{
    // 1 vem primeiro porque e a referencia dos ganhos. 0 pede o PADRAO do proprio codec,
    // que hoje e metade dos nucleos fisicos -- esta na grade para provar que o padrao
    // realmente entra em vigor, e nao so quando alguem passa um numero.
    static const int GRADE[] = { 1, 0, 2, 4, 6, 8 };
    const int N = (int)(sizeof(GRADE) / sizeof(GRADE[0]));
    Medida m[8];
    double base = 0;
    FILE* f;
    int i;

    t_start(r);

    f = fopen(INPUT, "rb");
    if (!f) T_SKIP(r, "the reference video is not on this machine: %s", INPUT);
    fclose(f);

    if (!media_codec_available(MEDIA_CODEC_H264))
        T_SKIP(r, "this build has no H.264 encoder");

    printf("\n=== H.264 encode 1920x1080, real video, %d frames ===\n", MAX_FRAMES);
    printf("  %-9s %10s %9s %8s %8s %9s  %s\n",
           "threads", "encode ms", "fps", "gain", "per thr", "MB", "decode back");
    fflush(stdout);

    for (i = 0; i < N; i++)
    {
        char label[16];
        int larg = 0, height = 0, dec, effective;
        double gain, porthr;

        if (measure(MEDIA_CODEC_H264, GRADE[i], 1920, 1080, 30, MAX_FRAMES, &m[i]) != 0)
            T_ASSERT(r, 0, "failed measuring with %d thread(s)", GRADE[i]);

        if (GRADE[i] == 1) base = m[i].MsEncode;

        effective = GRADE[i] > 0 ? GRADE[i] : 1;   // para o "por thread" do default: ver nota
        gain   = (base > 0 && m[i].MsEncode > 0) ? base / m[i].MsEncode : 0;
        porthr  = gain / (double)effective;

        if (GRADE[i] == 0) snprintf(label, sizeof(label), "default");
        else               snprintf(label, sizeof(label), "%d", GRADE[i]);

        dec = decode_of_return(&m[i], &larg, &height);

        printf("  %-9s %10.1f %9.1f %7.2fx %7.2fx %9.2f  %d frames %dx%d\n",
               label, m[i].MsEncode, m[i].Frames * 1000.0 / m[i].MsEncode,
               gain, GRADE[i] > 0 ? porthr : 0.0,
               (double)m[i].Bytes / (1024.0 * 1024.0), dec, larg, height);
        fflush(stdout);

        // cada contagem de slices produz um bitstream diferente: todos tem de decodificar
        T_ASSERT(r, dec > 0, "the output with '%s' did NOT decode", label);
        T_ASSERT(r, larg == 1920 && height == 1080,
                 "with '%s' the output decoded at %dx%d", label, larg, height);
        T_ASSERT(r, m[i].Frames == m[0].Frames,
                 "with '%s' it processed %d frames, expected %d",
                 label, m[i].Frames, m[0].Frames);
    }

    printf("\n");
    fflush(stdout);
    for (i = 0; i < N; i++) if (m[i].Stream) memop_free_raw(m[i].Stream);

    // O padrao tem de estar valendo: a rodada "default" nao pode ficar no ritmo de 1 thread.
    // Sem isso, um erro que desligasse o padrao passaria despercebido -- que e exatamente
    // o estado em que este codec ficou por meses.
    T_ASSERT(r, m[1].MsEncode < m[0].MsEncode * 0.8,
             "the default did not speed up: default %.0f ms against %.0f ms for 1 thread",
             m[1].MsEncode, m[0].MsEncode);
}


// ============================================================================
//  Comparacao ANTES x DEPOIS da calibracao de nucleos, para TODOS os codecs.
//
//  "antes" e o que cada codec fazia quando o chamador nao passava Threads, no codigo
//  anterior a calibracao:
//     H.264  threading DESLIGADO            -> equivale a pedir 1
//     VP9    g_threads e tile columns = 4   -> equivale a pedir 4
//     H.265  default do preset do x265      -> nao foi alterado
//     AV1    default do SVT-AV1             -> nao foi alterado
//  "depois" e sempre Threads = 0, ou seja: deixa a regra decidir.
//
//  Para H.265 e AV1 as duas colunas sao a MESMA configuracao de proposito -- eles nao
//  foram calibrados, e a coluna serve justamente para mostrar isso, em vez de sugerir
//  um ganho que nao existe.
// ============================================================================

#define BENCH_FRAMES_CODEC 90     // 3 s a 30 fps: o AV1 a 1080p e lento, e sao 8 rodadas

typedef struct { MediaCodec Codec; const char* Name; int Before; int Calibrated; } TargetBench;

void test_all_codecs(TestResult* r)
{
    static const TargetBench TARGETS[] = {
        // "Antes" e o valor que o codec usava antes da calibracao, passado como pedido
        // explicito. H.264 (single-slice) e VP9 (4 fixo) sao reproduziveis assim.
        //
        // H.265 e AV1 NAO sao: o antigo "Threads = 0" nao setava nada -- deixava o pool do
        // preset do x265 e o SVT se dimensionar sozinho --, e hoje 0 e justamente o que
        // aciona a regra. O 1 abaixo e uma BASE de comparacao (paralelismo minimo), nao o
        // comportamento antigo; por isso os dois entram marcados.
        { MEDIA_CODEC_H264, "H.264", 1, 1 },
        { MEDIA_CODEC_VP9,  "VP9",   4, 1 },
        { MEDIA_CODEC_H265, "H.265", 1, 0 },
        { MEDIA_CODEC_AV1,  "AV1",   1, 0 },
    };
    const int N = (int)(sizeof(TARGETS) / sizeof(TARGETS[0]));
    FILE* f;
    int i;

    t_start(r);

    f = fopen(INPUT, "rb");
    if (!f) T_SKIP(r, "the reference video is not on this machine: %s", INPUT);
    fclose(f);

    printf("\n=== BEFORE x AFTER the core calibration ===\n");
    printf("    real 1920x1080 video, %d frames, only the encode is timed\n\n",
           BENCH_FRAMES_CODEC);
    printf("  %-7s %12s %12s %8s   %s\n", "codec", "before (ms)", "after (ms)", "gain", "decode back");
    fflush(stdout);

    for (i = 0; i < N; i++)
    {
        Medida before, after;
        int la = 0, aa = 0, ld = 0, ad = 0, da, dd;
        double gain;

        if (!media_codec_available(TARGETS[i].Codec))
        {
            printf("  %-7s %12s %12s %8s   (encoder not built)\n", TARGETS[i].Name, "-", "-", "-");
            fflush(stdout);
            continue;
        }

        printf("  %-7s  measuring 'before'...", TARGETS[i].Name); fflush(stdout);
        if (measure(TARGETS[i].Codec, TARGETS[i].Before, 1920, 1080, 30, BENCH_FRAMES_CODEC, &before) != 0)
        { printf(" FAILED\n"); fflush(stdout); T_ASSERT(r, 0, "%s: the 'before' round failed", TARGETS[i].Name); }

        printf(" %.0f ms | measuring 'after'...", before.MsEncode); fflush(stdout);
        if (measure(TARGETS[i].Codec, 0, 1920, 1080, 30, BENCH_FRAMES_CODEC, &after) != 0)
        { printf(" FAILED\n"); fflush(stdout); T_ASSERT(r, 0, "%s: the 'after' round failed", TARGETS[i].Name); }
        printf(" %.0f ms\n", after.MsEncode); fflush(stdout);

        da = decode_of_return(&before,  &la, &aa);
        dd = decode_of_return(&after, &ld, &ad);
        gain = after.MsEncode > 0 ? before.MsEncode / after.MsEncode : 0;

        printf("  %-7s %12.1f %12.1f %7.2fx   %d / %d frames%s\n\n",
               TARGETS[i].Name, before.MsEncode, after.MsEncode, gain, da, dd,
               TARGETS[i].Calibrated ? ""
                                  : "   <- before column = minimum parallelism, not the old default");
        fflush(stdout);

        if (before.Stream)  memop_free_raw(before.Stream);
        if (after.Stream) memop_free_raw(after.Stream);

        // o ganho e o resultado, nao a afirmacao: o que se exige e que as duas rodadas
        // tenham processado o mesmo material e que a saida continue utilizavel
        T_ASSERT(r, before.Frames == after.Frames,
                 "%s: rounds with different counts (%d vs %d)",
                 TARGETS[i].Name, before.Frames, after.Frames);
        T_ASSERT(r, after.Packets > 0, "%s: the 'after' round produced no bitstream", TARGETS[i].Name);
    }

    printf("\n");
    fflush(stdout);
}


// ============================================================================
//  Varredura de paralelismo, codec por codec.
//
//  Cada codec paraleliza de um jeito DIFERENTE, e o parametro Threads significa coisas
//  diferentes em cada um. Por isso a grade nao e a mesma:
//
//    H.264 (openh264)  numero de SLICES horizontais. Faixas de linhas de macrobloco.
//    VP9   (libvpx)    g_threads, com ROW_MT ligado; as colunas de tile saem da largura
//                      (>= 256 px por coluna, potencia de 2 -- 1080p comporta 4).
//    H.265 (x265)      tamanho do pool de threads, com WPP (frentes de onda em linhas de
//                      CTU). frame-parallel continua DESLIGADO no codigo -- medir ele
//                      exigiria alterar o encoder, e esta varredura nao altera nada.
//    AV1   (SVT-AV1)   level_of_parallelism, que e um NIVEL de 1 a 6, nao uma contagem
//                      de threads. Valores acima de 6 sao limitados pelo proprio codec.
//
//  Cada ponto roda DUAS vezes e vale o MENOR tempo. A bancada tem variacao de ate 16%
//  entre execucoes identicas -- medido --, e o menor tempo e o menos contaminado por
//  outra coisa rodando na maquina. Com uma rodada so, a ordem entre pontos vizinhos
//  inverte de execucao para execucao, como ja aconteceu aqui.
// ============================================================================

#define SCAN_FRAMES  60     // 2 s a 30 fps; sao ~48 rodadas de encode no total
#define SCAN_REPS      2

typedef struct
{
    MediaCodec  Codec;
    const char* Name;
    const char* Knob;         // o que Threads significa NESTE codec
    int         Grade[16];
    int         N;
} Scan;

void test_sweep(TestResult* r)
{
    static const Scan TARGETS[] = {
        { MEDIA_CODEC_H264, "H.264", "slices horizontais",
          { 1, 2, 3, 4, 6, 8 }, 6 },
        // O VP9 leva a grade mais longa: foi o unico que nao saturou na faixa curta --
        // so parou de render em 16, que e 1 x nucleos LOGICOS nesta maquina.
        { MEDIA_CODEC_VP9,  "VP9",   "g_threads (ROW_MT + tiles)",
          { 4, 8, 12, 16, 20, 24, 32 }, 7 },
        { MEDIA_CODEC_H265, "H.265", "thread pool (WPP)",
          { 1, 2, 4, 6, 8, 12 }, 6 },
        { MEDIA_CODEC_AV1,  "AV1",   "level_of_parallelism (1..6)",
          { 1, 2, 3, 4, 5, 6 }, 6 },
    };
    const int NA = (int)(sizeof(TARGETS) / sizeof(TARGETS[0]));
    FILE* f;
    int a;

    t_start(r);

    f = fopen(INPUT, "rb");
    if (!f) T_SKIP(r, "the reference video is not on this machine: %s", INPUT);
    fclose(f);

    printf("\n########## PARALLELISM SWEEP ##########\n");
    printf("real 1920x1080 video, %d frames per point, %d repetitions (the shortest time counts)\n",
           SCAN_FRAMES, SCAN_REPS);
    printf("only the encode is timed; every output is decoded back\n");
    fflush(stdout);

    for (a = 0; a < NA; a++)
    {
        double base = 0;
        int i;

        if (!media_codec_available(TARGETS[a].Codec))
        {
            printf("\n=== %s: encoder not built in this build ===\n", TARGETS[a].Name);
            fflush(stdout);
            continue;
        }

        printf("\n=== %s  --  Threads = %s ===\n", TARGETS[a].Name, TARGETS[a].Knob);
        printf("  %-8s %11s %9s %8s %8s %9s  %s\n",
               "value", "encode ms", "fps", "gain", "per unit", "MB", "decode");
        fflush(stdout);

        for (i = 0; i < TARGETS[a].N; i++)
        {
            Medida best; int rep, larg = 0, height = 0, dec = 0;
            double gain, porunid;

            memset(&best, 0, sizeof(best));

            printf("  %-8d medindo", TARGETS[a].Grade[i]); fflush(stdout);
            for (rep = 0; rep < SCAN_REPS; rep++)
            {
                Medida m;
                if (measure(TARGETS[a].Codec, TARGETS[a].Grade[i], 1920, 1080, 30, SCAN_FRAMES, &m) != 0)
                { printf(" FAILED\n"); fflush(stdout); T_ASSERT(r, 0, "%s: failed at %d", TARGETS[a].Name, TARGETS[a].Grade[i]); }
                printf(" %.0f", m.MsEncode); fflush(stdout);

                if (best.Frames == 0 || m.MsEncode < best.MsEncode)
                {
                    if (best.Stream) memop_free_raw(best.Stream);
                    best = m;
                }
                else if (m.Stream) memop_free_raw(m.Stream);
            }

            dec = decode_of_return(&best, &larg, &height);
            if (i == 0) base = best.MsEncode;
            gain   = best.MsEncode > 0 ? base / best.MsEncode : 0;
            porunid = gain / (double)TARGETS[a].Grade[i];

            printf("\r  %-8d %11.1f %9.1f %7.2fx %7.2fx %9.2f  %d/%d %dx%d      \n",
                   TARGETS[a].Grade[i], best.MsEncode,
                   best.Frames * 1000.0 / best.MsEncode, gain, porunid,
                   (double)best.Bytes / (1024.0 * 1024.0), dec, best.Frames, larg, height);
            fflush(stdout);

            T_ASSERT(r, dec > 0, "%s at %d: the output did not decode", TARGETS[a].Name, TARGETS[a].Grade[i]);
            if (best.Stream) memop_free_raw(best.Stream);
        }
    }

    printf("\n########## end of the sweep ##########\n\n");
    fflush(stdout);
}
