//  Memoria do preparo (RELEASE.html, item 2.1.3).
//
//  O DASH em VP9 (caminho segment-parallel do gateway) guarda os quadros de alguns segmentos
//  enquanto as pistas sao codificadas em paralelo. A memoria disso tem de depender das PISTAS
//  pedidas, nao da resolucao da fonte: uma fonte 4K com escada ate 1080p nao pode guardar
//  quadros 4K. Medido antes deste item: DASH VP9 de um trecho 1080p chegou a 1,4 GB, e em 4K
//  so os quadros guardados passariam de 2,8 GB.
//
//  O teste roda o mesmo preparo duas vezes, com a mesma escada pequena, mudando so a resolucao
//  da fonte, e compara o pico de memoria do processo. A fonte e sintetica, em memoria (quadros
//  crus I420): nao ha arquivo nem decoder no meio, entao a diferenca entre as duas rodadas e o
//  que o gateway guarda a mais por causa da fonte maior.

#include "tests.h"
#include "memory_pool.h"
#include "media_source.h"
#include "media_codec.h"
#include "sync_gateway.h"
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

#define FOLDER_MEM t_tmp("memory")   /* por processo no CTest (ctest_core.h) */

// ---- pico de memoria do processo, amostrado durante a rodada ------------------------------

static long long memory_now(void)
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc))) return (long long)pmc.PrivateUsage;
    return 0;
#else
    long pag = 0, res = 0; FILE* f = fopen("/proc/self/statm", "r");
    if (f) { if (fscanf(f, "%ld %ld", &pag, &res) != 2) res = 0; fclose(f); }
    return (long long)res * sysconf(_SC_PAGESIZE);
#endif
}

typedef struct { volatile int stop; volatile long long peak; } Sampler;

#ifdef _WIN32
static DWORD WINAPI sample(LPVOID p)
#else
static void* sample(void* p)
#endif
{
    Sampler* a = (Sampler*)p;
    while (!a->stop)
    {
        long long m = memory_now();
        if (m > a->peak) a->peak = m;
#ifdef _WIN32
        Sleep(2);
#else
        usleep(2000);
#endif
    }
    return 0;
}

// ---- fonte sintetica: quadros crus I420 ---------------------------------------------------

typedef struct { int w, h, fps, total, i; unsigned char* buf; } Synthetic;

static int sint_info(MediaSource* s, MediaStreamInfo* out, int max, int* count)
{
    Synthetic* g = (Synthetic*)s->Ctx;
    if (max < 1) { if (count) *count = 0; return 0; }
    memset(out, 0, sizeof(*out));
    out->Type = MSTREAM_VIDEO; out->Raw = 1; out->PixFmt = GW_PIX_I420;
    out->Width = g->w; out->Height = g->h; out->Fps = g->fps;
    if (count) *count = 1;
    return 1;
}

static int sint_read(MediaSource* s, GwPacket* pk)
{
    Synthetic* g = (Synthetic*)s->Ctx;
    int y, cw = (g->w + 1) / 2, ch = (g->h + 1) / 2;
    if (g->i >= g->total) return 0;
    for (y = 0; y < g->h; y++) memset(g->buf + (size_t)y * g->w, (y + g->i * 5) & 0xFF, (size_t)g->w);   // faixas que descem
    memset(g->buf + (size_t)g->w * g->h, 128, (size_t)cw * ch * 2);
    memset(pk, 0, sizeof(*pk));
    pk->Stream = 0; pk->Data = g->buf; pk->Size = g->w * g->h + cw * ch * 2;
    pk->Pts = pk->Dts = (mtime_us)g->i * 1000000 / g->fps; pk->Dur = 1000000 / g->fps; pk->KeyFrame = 1;
    g->i++;
    return 1;
}

static int  sint_live(MediaSource* s)  { (void)s; return 0; }
static void sint_close(MediaSource* s) { (void)s; }

typedef struct { int error, ready; char msg[200], encoder[320]; } EvMem;

static void on_event_mem(void* user, const GwEvent* e)
{
    EvMem* ev = (EvMem*)user;
    if (e->Kind == GW_EV_ERROR) { ev->error = 1; if (!ev->msg[0] && e->Message) snprintf(ev->msg, sizeof(ev->msg), "%s", e->Message); }
    if (e->Kind == GW_EV_TRACK_START && !ev->encoder[0] && e->Message) snprintf(ev->encoder, sizeof(ev->encoder), "%s", e->Message);
    if (e->Kind == GW_EV_DONE) ev->ready = 1;
}

static const PipeTrack LADDER_SMALL[2] = { { 320, 180, 300000, 0, "180p" }, { 160, 90, 120000, 0, "90p" } };

// DASH VP9 de uma fonte w x h com a escada dada. Devolve o pico de memoria do processo ACIMA do
// que havia antes da rodada; -1 em falha (msg em 'erro'). 'encoder' (se dado) recebe a descricao
// do encoder da primeira pista, que diz o caminho ("segment-parallel" ou nao).
static long long peak_dash_ladder(int w, int h, int frames, int seg_ms, const PipeTrack* ladder, int n, char* error, int tam_error, char* encoder, int tam_encoder)
{
    Synthetic g; MediaSource src; MediaProfile p; GwFeedback fb; EvMem ev; Sampler a; long long base; int rc;
#ifdef _WIN32
    HANDLE th;
#else
    pthread_t th;
#endif

    memset(&g, 0, sizeof(g)); g.w = w; g.h = h; g.fps = 24; g.total = frames;
    g.buf = (unsigned char*)malloc((size_t)w * h * 2);
    memset(&src, 0, sizeof(src)); src.Ctx = &g; src.Info = sint_info; src.Read = sint_read; src.IsLive = sint_live; src.Close = sint_close;
    memset(&p, 0, sizeof(p)); p.Container = CONT_DASH_WEBM; p.VideoCodec = MEDIA_CODEC_VP9; p.SegmentMs = seg_ms; p.Mode = GW_VOD;
    p.Renditions = ladder; p.RenditionCount = n;
    memset(&ev, 0, sizeof(ev)); memset(&fb, 0, sizeof(fb)); fb.Fn = on_event_mem; fb.User = &ev;

    gw_rmtree(FOLDER_MEM); gw_mkdir_p(FOLDER_MEM);
    memop_purge();                          // o que o pool guardou de rodadas anteriores volta ao sistema
    base = memory_now();
    memset(&a, 0, sizeof(a)); a.peak = base;
#ifdef _WIN32
    th = CreateThread(0, 0, sample, &a, 0, 0);
#else
    pthread_create(&th, 0, sample, &a);
#endif
    rc = gateway_run(&src, &p, FOLDER_MEM, &fb, 0);
    a.stop = 1;
#ifdef _WIN32
    WaitForSingleObject(th, INFINITE); CloseHandle(th);
#else
    pthread_join(th, 0);
#endif
    free(g.buf);
    if (rc != 0 || ev.error || !ev.ready)
    {
        snprintf(error, (size_t)tam_error, "the preparation of the %dx%d source failed (code %d%s%s)", w, h, rc, ev.msg[0] ? ": " : "", ev.msg);
        return -1;
    }
    if (encoder) snprintf(encoder, (size_t)tam_encoder, "%s", ev.encoder);
    return a.peak - base;
}

static long long peak_dash(int w, int h, int frames, char* error, int tam_error)
{
    return peak_dash_ladder(w, h, frames, 1000, LADDER_SMALL, 2, error, tam_error, 0, 0);
}

// ---- Memory.DashVp9DoesNotKeepTheWholeSource -------------------------------------------------
// Mesma escada (ate 320x180), fonte pequena (320x180) e fonte grande (1920x1080), 72 quadros
// cada (3 segmentos de 1 s). A diferenca de pico entre as duas tem de ficar bem abaixo do que
// os quadros da fonte grande ocupariam se fossem guardados como chegam (72 x 3,1 MB).
void test_dash_vp9_does_not_keep_the_whole_source(TestResult* r)
{
    char error[300] = "";
    long long pequena, big, frames_large = 72LL * (1920 * 1080 + 2 * 960 * 540);

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9)) T_SKIP(r, "VP9 encoder not built in this build");

    // Aquecimento com as DUAS fontes: tabelas e pools do primeiro uso ficam fora da conta, e o heap
    // do CRT (dos encoders, que o memop_purge nao devolve) fica do mesmo tamanho para as duas
    // medidas. Aquecendo so com a pequena, a medida dela dependia do que a suite rodou antes: na
    // suite do item 2.2.3 deu 9 MB, contra 72 a 81 MB sozinha, e a diferenca passou do limite sem
    // nada mudar no gateway. Os quadros, que e o que o caso mede, vem do pool e voltam a cada purge.
    peak_dash(320, 180, 72, error, sizeof(error));
    peak_dash(1920, 1080, 72, error, sizeof(error));
    /* duas medidas de cada, o menor pico: o que sobra no heap entre um preparo e outro (o do CRT,
     * nos encoders) varia de uma medida para outra -- na suite em Debug (8.11) uma medida da
     * grande deu 80 MB contra 9 MB da pequena, e na rodada seguinte passou */
    pequena = peak_dash(320, 180, 72, error, sizeof(error));
    T_ASSERT(r, pequena >= 0, "%s", error);
    big = peak_dash(1920, 1080, 72, error, sizeof(error));
    T_ASSERT(r, big >= 0, "%s", error);
    long long p2 = peak_dash(320, 180, 72, error, sizeof(error)), g2 = peak_dash(1920, 1080, 72, error, sizeof(error));
    if (p2 >= 0 && p2 < pequena) pequena = p2;
    if (g2 >= 0 && g2 < big) big = g2;

    printf("Memory.DashVp9: peak above baseline with a 320x180 source = %lld MB, with a 1920x1080 source = %lld MB (large source frames total %lld MB)\n",
           pequena >> 20, big >> 20, frames_large >> 20);
    T_ASSERT(r, big - pequena < frames_large / 4,
             "with the same ladder (up to 320x180), the 1920x1080 source raised the peak %lld MB more than the 320x180 source (%lld MB against %lld MB): the gateway keeps frames at the source resolution",
             (big - pequena) >> 20, big >> 20, pequena >> 20);
}

// ---- WebM: o primeiro bloco de um chunk e quadro-chave? -----------------------------------------

// Numero EBML de tamanho variavel em p (ate 'fim'). 'id' = 1 mantem o marcador (IDs de elemento).
// Devolve quantos bytes leu; 0 se nao cabe.
static int ebml_vint(const unsigned char* p, const unsigned char* end, int id, unsigned long long* v)
{
    int n = 1, i; unsigned char m = 0x80;
    if (p >= end) return 0;
    while (n <= 8 && !(p[0] & m)) { n++; m >>= 1; }
    if (n > 8 || p + n > end) return 0;
    *v = id ? p[0] : (p[0] & (m - 1));
    for (i = 1; i < n; i++) *v = (*v << 8) | p[i];
    return n;
}

// 1 = o primeiro SimpleBlock do primeiro Cluster do arquivo e quadro-chave; 0 = nao e; -1 = nao leu.
static int chunk_begins_in_key(const char* arq)
{
    FILE* f = fopen(arq, "rb"); unsigned char* b; long n; const unsigned char *p, *end; int ok = -1;
    if (!f) return -1;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = (unsigned char*)malloc((size_t)(n > 0 ? n : 1));
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return -1; }
    fclose(f);
    p = b; end = b + n;
    while (p + 4 <= end && !(p[0] == 0x1F && p[1] == 0x43 && p[2] == 0xB6 && p[3] == 0x75)) p++;   // Cluster
    if (p + 4 <= end)
    {
        unsigned long long id, tam; int k;
        p += 4;
        k = ebml_vint(p, end, 0, &tam); p += k;                       // tamanho do Cluster (pode ser "desconhecido")
        while (k && p < end)
        {
            int a = ebml_vint(p, end, 1, &id), s = a ? ebml_vint(p + a, end, 0, &tam) : 0;
            if (!a || !s) break;
            p += a + s;
            if (id == 0xA3)                                           // SimpleBlock: faixa, tempo (2), flags
            {
                unsigned long long track; int q = ebml_vint(p, end, 0, &track);
                if (q && p + q + 3 <= end) ok = (p[q + 2] & 0x80) ? 1 : 0;
                break;
            }
            if (p + tam > end) break;
            p += tam;                                                 // Timecode e o que mais vier antes
        }
    }
    free(b);
    return ok;
}

typedef struct { const char* prefix; int n, without_key; char folder[300], first_bad[200]; } Chunks;

static void count_chunk(void* user, const char* name, int dir)
{
    Chunks* c = (Chunks*)user; char arq[600];
    if (dir || strncmp(name, c->prefix, strlen(c->prefix)) != 0) return;
    c->n++;
    snprintf(arq, sizeof(arq), "%s/%s", c->folder, name);
    if (chunk_begins_in_key(arq) != 1) { c->without_key++; if (!c->first_bad[0]) snprintf(c->first_bad, sizeof(c->first_bad), "%s", name); }
}

static void chunks_of(const char* prefix, Chunks* c)
{
    memset(c, 0, sizeof(*c)); c->prefix = prefix; snprintf(c->folder, sizeof(c->folder), "%s", FOLDER_MEM);
    gw_dir_list(FOLDER_MEM, count_chunk, c);
}

// ---- Memory.DashVp9Above1080pKeepsNoSegments ---------------------------------------------
// Com pista acima de 1080p (fonte 4K, item 2.2.2) o DASH VP9 vai pelo caminho por-frame, que nao
// guarda segmentos: no segment-parallel, o pico de uma fonte 4K de 20,5 s em 8 pistas passou de
// 2,8 GB. Fonte 2560x1440 de 4 s, escada 1440p + 360p, segmentos de 2 s: o caminho nao pode ser o
// segment-parallel, e os segmentos tem de seguir o alvo nas duas pistas, cada um comecando em
// quadro-chave. O gateway so corta segmento em quadro-chave da primeira pista: com o encoder
// decidindo sozinho onde poe quadro-chave, o video saia num segmento so, ou as pistas cortavam em
// pontos diferentes.
// O pico sai impresso, sem limite no teste: o encoder de 1440p do caminho por-frame tem memoria
// propria, e um limite escolhido depois de ver o numero so serviria para o teste passar. Medido
// neste caso: 862 MB acima da base pelo segment-parallel, 372 MB pelo por-frame (Windows).
void test_dash_vp9_above1080p_keeps_in_segments(TestResult* r)
{
    static const PipeTrack LADDER_1440[2] = { { 2560, 1440, 2500000, 0, "1440p" }, { 640, 360, 300000, 0, "360p" } };
    char error[300] = "", enc[320] = "";
    long long peak, two_segments = 2LL * 24 * (2560 * 1440 + 2 * 1280 * 720);

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9)) T_SKIP(r, "VP9 encoder not built in this build");
    peak_dash(320, 180, 24, error, sizeof(error));            // aquecimento
    peak = peak_dash_ladder(2560, 1440, 96, 2000, LADDER_1440, 2, error, sizeof(error), enc, sizeof(enc));
    T_ASSERT(r, peak >= 0, "%s", error);
    printf("Memory.DashVp9Above1080p: peak above baseline %lld MB (two segments of 1440p frames total %lld MB); encoder: %s\n",
           peak >> 20, two_segments >> 20, enc);
    T_ASSERT(r, !strstr(enc, "segment-parallel"), "the 1440p track went through segment-parallel, which keeps frame segments: %s", enc);
    T_ASSERT(r, enc[0] != 0, "the preparation did not report the first track encoder");
    {
        Chunks a, b;
        chunks_of("chunk-vp9-1440p-", &a); chunks_of("chunk-vp9-360p-", &b);
        printf("Memory.DashVp9Above1080p: %d segment(s) at 1440p and %d at 360p for 4 s with a 2 s target\n", a.n, b.n);
        T_ASSERT(r, a.n >= 2 && a.n == b.n, "4 s with a 2 s target should give 2 segments in each track; 1440p has %d, 360p has %d", a.n, b.n);
        T_ASSERT(r, a.without_key == 0 && b.without_key == 0, "segment that does not start at a keyframe: %s%s", a.first_bad, b.first_bad);
    }
}
