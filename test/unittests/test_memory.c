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

#include "testes.h"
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

#define PASTA_MEM "unittests_tmp/memoria"

// ---- pico de memoria do processo, amostrado durante a rodada ------------------------------

static long long memoria_agora(void)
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

typedef struct { volatile int parar; volatile long long pico; } Amostrador;

#ifdef _WIN32
static DWORD WINAPI amostra(LPVOID p)
#else
static void* amostra(void* p)
#endif
{
    Amostrador* a = (Amostrador*)p;
    while (!a->parar)
    {
        long long m = memoria_agora();
        if (m > a->pico) a->pico = m;
#ifdef _WIN32
        Sleep(2);
#else
        usleep(2000);
#endif
    }
    return 0;
}

// ---- fonte sintetica: quadros crus I420 ---------------------------------------------------

typedef struct { int w, h, fps, total, i; unsigned char* buf; } Sintetica;

static int sint_info(MediaSource* s, MediaStreamInfo* out, int max, int* count)
{
    Sintetica* g = (Sintetica*)s->Ctx;
    if (max < 1) { if (count) *count = 0; return 0; }
    memset(out, 0, sizeof(*out));
    out->Type = MSTREAM_VIDEO; out->Raw = 1; out->PixFmt = GW_PIX_I420;
    out->Width = g->w; out->Height = g->h; out->Fps = g->fps;
    if (count) *count = 1;
    return 1;
}

static int sint_read(MediaSource* s, GwPacket* pk)
{
    Sintetica* g = (Sintetica*)s->Ctx;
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

typedef struct { int erro, pronto; char msg[200], encoder[320]; } EvMem;

static void ao_evento_mem(void* user, const GwEvent* e)
{
    EvMem* ev = (EvMem*)user;
    if (e->Kind == GW_EV_ERROR) { ev->erro = 1; if (!ev->msg[0] && e->Message) snprintf(ev->msg, sizeof(ev->msg), "%s", e->Message); }
    if (e->Kind == GW_EV_TRACK_START && !ev->encoder[0] && e->Message) snprintf(ev->encoder, sizeof(ev->encoder), "%s", e->Message);
    if (e->Kind == GW_EV_DONE) ev->pronto = 1;
}

static const PipeTrack ESCADA_PEQUENA[2] = { { 320, 180, 300000, 0, "180p" }, { 160, 90, 120000, 0, "90p" } };

// DASH VP9 de uma fonte w x h com a escada dada. Devolve o pico de memoria do processo ACIMA do
// que havia antes da rodada; -1 em falha (msg em 'erro'). 'encoder' (se dado) recebe a descricao
// do encoder da primeira pista, que diz o caminho ("segment-parallel" ou nao).
static long long pico_dash_escada(int w, int h, int quadros, int seg_ms, const PipeTrack* escada, int n, char* erro, int tam_erro, char* encoder, int tam_encoder)
{
    Sintetica g; MediaSource src; MediaProfile p; GwFeedback fb; EvMem ev; Amostrador a; long long base; int rc;
#ifdef _WIN32
    HANDLE th;
#else
    pthread_t th;
#endif

    memset(&g, 0, sizeof(g)); g.w = w; g.h = h; g.fps = 24; g.total = quadros;
    g.buf = (unsigned char*)malloc((size_t)w * h * 2);
    memset(&src, 0, sizeof(src)); src.Ctx = &g; src.Info = sint_info; src.Read = sint_read; src.IsLive = sint_live; src.Close = sint_close;
    memset(&p, 0, sizeof(p)); p.Container = CONT_DASH_WEBM; p.VideoCodec = MEDIA_CODEC_VP9; p.SegmentMs = seg_ms; p.Mode = GW_VOD;
    p.Renditions = escada; p.RenditionCount = n;
    memset(&ev, 0, sizeof(ev)); memset(&fb, 0, sizeof(fb)); fb.Fn = ao_evento_mem; fb.User = &ev;

    gw_rmtree(PASTA_MEM); gw_mkdir_p(PASTA_MEM);
    memop_purge();                          // o que o pool guardou de rodadas anteriores volta ao sistema
    base = memoria_agora();
    memset(&a, 0, sizeof(a)); a.pico = base;
#ifdef _WIN32
    th = CreateThread(0, 0, amostra, &a, 0, 0);
#else
    pthread_create(&th, 0, amostra, &a);
#endif
    rc = gateway_run(&src, &p, PASTA_MEM, &fb, 0);
    a.parar = 1;
#ifdef _WIN32
    WaitForSingleObject(th, INFINITE); CloseHandle(th);
#else
    pthread_join(th, 0);
#endif
    free(g.buf);
    if (rc != 0 || ev.erro || !ev.pronto)
    {
        snprintf(erro, (size_t)tam_erro, "o preparo da fonte %dx%d falhou (codigo %d%s%s)", w, h, rc, ev.msg[0] ? ": " : "", ev.msg);
        return -1;
    }
    if (encoder) snprintf(encoder, (size_t)tam_encoder, "%s", ev.encoder);
    return a.pico - base;
}

static long long pico_dash(int w, int h, int quadros, char* erro, int tam_erro)
{
    return pico_dash_escada(w, h, quadros, 1000, ESCADA_PEQUENA, 2, erro, tam_erro, 0, 0);
}

// ---- Memoria.DashVp9NaoGuardaAFonteInteira -------------------------------------------------
// Mesma escada (ate 320x180), fonte pequena (320x180) e fonte grande (1920x1080), 72 quadros
// cada (3 segmentos de 1 s). A diferenca de pico entre as duas tem de ficar bem abaixo do que
// os quadros da fonte grande ocupariam se fossem guardados como chegam (72 x 3,1 MB).
void teste_memoria_dash_vp9_nao_guarda_a_fonte_inteira(TestResult* r)
{
    char erro[300] = "";
    long long pequena, grande, quadros_grandes = 72LL * (1920 * 1080 + 2 * 960 * 540);

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9)) T_SKIP(r, "encoder VP9 nao compilado neste build");

    // Aquecimento com as DUAS fontes: tabelas e pools do primeiro uso ficam fora da conta, e o heap
    // do CRT (dos encoders, que o memop_purge nao devolve) fica do mesmo tamanho para as duas
    // medidas. Aquecendo so com a pequena, a medida dela dependia do que a suite rodou antes: na
    // suite do item 2.2.3 deu 9 MB, contra 72 a 81 MB sozinha, e a diferenca passou do limite sem
    // nada mudar no gateway. Os quadros, que e o que o caso mede, vem do pool e voltam a cada purge.
    pico_dash(320, 180, 72, erro, sizeof(erro));
    pico_dash(1920, 1080, 72, erro, sizeof(erro));
    pequena = pico_dash(320, 180, 72, erro, sizeof(erro));
    T_ASSERT(r, pequena >= 0, "%s", erro);
    grande = pico_dash(1920, 1080, 72, erro, sizeof(erro));
    T_ASSERT(r, grande >= 0, "%s", erro);

    printf("Memoria.DashVp9: pico acima da base com fonte 320x180 = %lld MB, com fonte 1920x1080 = %lld MB (quadros da fonte grande somam %lld MB)\n",
           pequena >> 20, grande >> 20, quadros_grandes >> 20);
    T_ASSERT(r, grande - pequena < quadros_grandes / 4,
             "com a mesma escada (ate 320x180), a fonte 1920x1080 subiu o pico em %lld MB a mais que a fonte 320x180 (%lld MB contra %lld MB): o gateway guarda os quadros na resolucao da fonte",
             (grande - pequena) >> 20, grande >> 20, pequena >> 20);
}

// ---- WebM: o primeiro bloco de um chunk e quadro-chave? -----------------------------------------

// Numero EBML de tamanho variavel em p (ate 'fim'). 'id' = 1 mantem o marcador (IDs de elemento).
// Devolve quantos bytes leu; 0 se nao cabe.
static int ebml_vint(const unsigned char* p, const unsigned char* fim, int id, unsigned long long* v)
{
    int n = 1, i; unsigned char m = 0x80;
    if (p >= fim) return 0;
    while (n <= 8 && !(p[0] & m)) { n++; m >>= 1; }
    if (n > 8 || p + n > fim) return 0;
    *v = id ? p[0] : (p[0] & (m - 1));
    for (i = 1; i < n; i++) *v = (*v << 8) | p[i];
    return n;
}

// 1 = o primeiro SimpleBlock do primeiro Cluster do arquivo e quadro-chave; 0 = nao e; -1 = nao leu.
static int chunk_comeca_em_chave(const char* arq)
{
    FILE* f = fopen(arq, "rb"); unsigned char* b; long n; const unsigned char *p, *fim; int ok = -1;
    if (!f) return -1;
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    b = (unsigned char*)malloc((size_t)(n > 0 ? n : 1));
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return -1; }
    fclose(f);
    p = b; fim = b + n;
    while (p + 4 <= fim && !(p[0] == 0x1F && p[1] == 0x43 && p[2] == 0xB6 && p[3] == 0x75)) p++;   // Cluster
    if (p + 4 <= fim)
    {
        unsigned long long id, tam; int k;
        p += 4;
        k = ebml_vint(p, fim, 0, &tam); p += k;                       // tamanho do Cluster (pode ser "desconhecido")
        while (k && p < fim)
        {
            int a = ebml_vint(p, fim, 1, &id), s = a ? ebml_vint(p + a, fim, 0, &tam) : 0;
            if (!a || !s) break;
            p += a + s;
            if (id == 0xA3)                                           // SimpleBlock: faixa, tempo (2), flags
            {
                unsigned long long faixa; int q = ebml_vint(p, fim, 0, &faixa);
                if (q && p + q + 3 <= fim) ok = (p[q + 2] & 0x80) ? 1 : 0;
                break;
            }
            if (p + tam > fim) break;
            p += tam;                                                 // Timecode e o que mais vier antes
        }
    }
    free(b);
    return ok;
}

typedef struct { const char* prefixo; int n, sem_chave; char pasta[300], primeiro_ruim[200]; } Chunks;

static void conta_chunk(void* user, const char* nome, int dir)
{
    Chunks* c = (Chunks*)user; char arq[600];
    if (dir || strncmp(nome, c->prefixo, strlen(c->prefixo)) != 0) return;
    c->n++;
    snprintf(arq, sizeof(arq), "%s/%s", c->pasta, nome);
    if (chunk_comeca_em_chave(arq) != 1) { c->sem_chave++; if (!c->primeiro_ruim[0]) snprintf(c->primeiro_ruim, sizeof(c->primeiro_ruim), "%s", nome); }
}

static void chunks_de(const char* prefixo, Chunks* c)
{
    memset(c, 0, sizeof(*c)); c->prefixo = prefixo; snprintf(c->pasta, sizeof(c->pasta), "%s", PASTA_MEM);
    gw_dir_list(PASTA_MEM, conta_chunk, c);
}

// ---- Memoria.DashVp9Acima1080pNaoGuardaSegmentos ---------------------------------------------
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
void teste_memoria_dash_vp9_acima_1080p_nao_guarda_segmentos(TestResult* r)
{
    static const PipeTrack ESCADA_1440[2] = { { 2560, 1440, 2500000, 0, "1440p" }, { 640, 360, 300000, 0, "360p" } };
    char erro[300] = "", enc[320] = "";
    long long pico, dois_segmentos = 2LL * 24 * (2560 * 1440 + 2 * 1280 * 720);

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9)) T_SKIP(r, "encoder VP9 nao compilado neste build");
    pico_dash(320, 180, 24, erro, sizeof(erro));            // aquecimento
    pico = pico_dash_escada(2560, 1440, 96, 2000, ESCADA_1440, 2, erro, sizeof(erro), enc, sizeof(enc));
    T_ASSERT(r, pico >= 0, "%s", erro);
    printf("Memoria.DashVp9Acima1080p: pico acima da base %lld MB (dois segmentos de quadros 1440p somam %lld MB); encoder: %s\n",
           pico >> 20, dois_segmentos >> 20, enc);
    T_ASSERT(r, !strstr(enc, "segment-parallel"), "pista de 1440p foi pelo segment-parallel, que guarda segmentos de quadros: %s", enc);
    T_ASSERT(r, enc[0] != 0, "o preparo nao informou o encoder da primeira pista");
    {
        Chunks a, b;
        chunks_de("chunk-vp9-1440p-", &a); chunks_de("chunk-vp9-360p-", &b);
        printf("Memoria.DashVp9Acima1080p: %d segmento(s) em 1440p e %d em 360p para 4 s com alvo de 2 s\n", a.n, b.n);
        T_ASSERT(r, a.n >= 2 && a.n == b.n, "4 s com alvo de 2 s deviam dar 2 segmentos em cada pista; 1440p tem %d, 360p tem %d", a.n, b.n);
        T_ASSERT(r, a.sem_chave == 0 && b.sem_chave == 0, "segmento que nao comeca em quadro-chave: %s%s", a.primeiro_ruim, b.primeiro_ruim);
    }
}
