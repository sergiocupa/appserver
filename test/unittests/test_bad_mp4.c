//  Entrada ruim: MP4 truncado ou corrompido (RELEASE.html, itens 2.1.1 e 2.1.2).
//
//  Um upload interrompido ou um arquivo danificado chega aos leitores de MP4 do gateway. Eles
//  nao podem derrubar o processo, travar, vazar memoria, pedir memoria sem proporcao com o
//  arquivo nem entregar como bom o que nao esta inteiro.
//
//  O teste monta um MP4 pequeno e valido SEM encoder (as amostras sao bytes com a forma certa:
//  o que se testa e a leitura do conteiner, nao a decodificacao) e deriva dele milhares de
//  arquivos ruins: cortado em cada byte, e com cada campo de 4 bytes do moov trocado por
//  valores de borda. Cada um passa por tudo o que le MP4: plano, metadados, tempos e a fonte
//  inteira (abrir, ler todos os pacotes, fechar).
//
//  Leitura fora do buffer normalmente nao derruba nada (cai dentro de um bloco do pool) e
//  passaria calada. Por isso o buffer do moov, durante o teste, vem de um alocador que encosta
//  o fim dele numa pagina sem acesso: um byte alem do moov vira falha na hora.

#include "tests.h"
#include "memory_pool.h"
#include "media_source.h"
#include "mux_mp4.h"
#include "mp4_timing.h"
#include "frag_process.h"
#include "gw_path.h"
#include "Mp4Demux.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <malloc.h>     // _resetstkoflw
#else
#include <setjmp.h>
#include <signal.h>
#include <unistd.h>
#include <sys/mman.h>
#endif

#define FOLDER      t_tmp("mp4ruim")   /* por processo no CTest (ctest_core.h) */
#define LARG       320
#define HEIGHT        240
#define N_VIDEO    12
#define N_AUDIO    10
#define TITULO     "Test movie"
#define MAX_ARQ    (512 * 1024)
#ifdef _DEBUG
/* Debug: o MediaGateway sem otimizacao chega a ~80x mais lento nesse caminho (8.11: 12 s num arquivo
 * que em Release leva menos de 150 ms); o limite e contra laco, nao contra a falta de /O2 */
#define SLOW_MS   20000
#else
#define SLOW_MS   2000      // um arquivo de poucos KB que leva mais que isso esta em laco
#endif

// ---- relogio e arquivos ------------------------------------------------------------------

/* BADMP4_SLOW_MS troca o limite (para medir: com um limite baixo, os arquivos que chegam perto aparecem) */
static long slow_ms(void)
{
    const char* e = getenv("BADMP4_SLOW_MS");
    return e && atol(e) > 0 ? atol(e) : SLOW_MS;
}

static long long now_ms(void)
{
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static void file_path(char* out, int tam, const char* name)
{
    gw_mkdir_p(FOLDER);
    snprintf(out, (size_t)tam, "%s/%s", FOLDER, name);
}

static long read_all(const char* path, unsigned char* buf, long cap)
{
    FILE* f = fopen(path, "rb"); long n;
    if (!f) return -1;
    n = (long)fread(buf, 1, (size_t)cap, f);
    fclose(f);
    return n;
}

static int record(const char* path, const unsigned char* d, long n)
{
    FILE* f = fopen(path, "wb"); size_t w;
    if (!f) return 0;
    w = n > 0 ? fwrite(d, 1, (size_t)n, f) : 0;
    fclose(f);
    return w == (size_t)n;
}

static unsigned long be32(const unsigned char* p)
{
    return ((unsigned long)p[0] << 24) | ((unsigned long)p[1] << 16) | ((unsigned long)p[2] << 8) | p[3];
}

static void put32(unsigned char* p, unsigned long v)
{
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v;
}

// Caixa de primeiro nivel 'tipo': devolve onde comeca (ou -1) e o tamanho dela.
static long box_top(const unsigned char* d, long n, const char* type, long* tam)
{
    long p = 0;
    while (p + 8 <= n)
    {
        long sz = (long)be32(d + p);
        if (sz < 8 || p + sz > n) return -1;
        if (memcmp(d + p + 4, type, 4) == 0) { *tam = sz; return p; }
        p += sz;
    }
    return -1;
}

// ---- o arquivo bom -----------------------------------------------------------------------

static const unsigned char SPS264[] = { 0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0xC8 };
static const unsigned char PPS264[] = { 0x68, 0xCE, 0x3C, 0x80 };
static const unsigned char VPS265[] = { 0x40, 0x01, 0x0C, 0x01, 0xFF, 0xFF };
static const unsigned char SPS265[] = { 0x42, 0x01, 0x01, 0x01, 0x60, 0x00 };
static const unsigned char PPS265[] = { 0x44, 0x01, 0xC1, 0x72 };
static const unsigned char ASC_LC[] = { 0x12, 0x10 };   // AAC-LC, 44,1 kHz, 2 canais

// Ordem de apresentacao de cada amostra (na ordem do arquivo): com quadros B as duas diferem,
// e o arquivo ganha a tabela de composicao (ctts) e a lista de edicao (elst).
static const int ORDER[N_VIDEO] = { 0, 3, 1, 2, 6, 4, 5, 9, 7, 8, 11, 10 };

static int put_nal(unsigned char* p, const unsigned char* cab, int ncab, int body, int seed)
{
    int i, n = ncab + body;
    put32(p, (unsigned long)n);
    memcpy(p + 4, cab, (size_t)ncab);
    for (i = 0; i < body; i++) p[4 + ncab + i] = (unsigned char)(0x80 | ((seed * 7 + i * 13) & 0x7F));
    return 4 + n;
}

// Uma amostra de video: NALs com prefixo de tamanho de 4 bytes. A primeira e a oitava sao
// quadro-chave, com um NAL de informacao antes (amostra com mais de um NAL).
static int build_sample(unsigned char* p, int hevc, int i, int body)
{
    static const unsigned char SEI264[] = { 0x06 }, IDR264[] = { 0x65, 0x88 }, P264[] = { 0x41, 0x9A };
    static const unsigned char SEI265[] = { 0x4E, 0x01 }, IDR265[] = { 0x26, 0x01 }, P265[] = { 0x02, 0x01 };
    int key = (i == 0 || i == 7), n = 0;
    if (key) n += hevc ? put_nal(p + n, SEI265, 2, 5, i) : put_nal(p + n, SEI264, 1, 5, i);
    if (hevc) n += put_nal(p + n, key ? IDR265 : P265, 2, body + i * 3, i);
    else      n += put_nal(p + n, key ? IDR264 : P264, 2, body + i * 3, i);
    return n;
}

static int build_box(unsigned char* out, const char* type, const unsigned char* body, int n)
{
    put32(out, (unsigned long)(8 + n)); memcpy(out + 4, type, 4);
    if (n > 0) memmove(out + 8, body, (size_t)n);
    return 8 + n;
}

// udta > meta > ilst com titulo e autor, para a leitura de metadados descritivos ter o que ler.
static int build_udta(unsigned char* out)
{
    static const unsigned char NAM[4] = { 0xA9, 'n', 'a', 'm' }, ART[4] = { 0xA9, 'A', 'R', 'T' };
    unsigned char datum[96], item[2][128], ilst[300], meta[320];
    const char* text[2] = { TITULO, "Test author" };
    int k, ni[2], nl = 0, nm;
    for (k = 0; k < 2; k++)
    {
        int nt = (int)strlen(text[k]), nd;
        put32(datum, 1); put32(datum + 4, 0); memcpy(datum + 8, text[k], (size_t)nt);
        nd = build_box(item[k] + 8, "data", datum, 8 + nt);
        put32(item[k], (unsigned long)(8 + nd)); memcpy(item[k] + 4, k == 0 ? NAM : ART, 4);
        ni[k] = 8 + nd;
        memcpy(ilst + 8 + nl, item[k], (size_t)ni[k]); nl += ni[k];
    }
    put32(ilst, (unsigned long)(8 + nl)); memcpy(ilst + 4, "ilst", 4);
    put32(meta + 8, 0);                                   // meta e "full box": versao e flags
    memcpy(meta + 12, ilst, (size_t)(8 + nl));
    nm = 12 + 8 + nl;
    put32(meta, (unsigned long)nm); memcpy(meta + 4, "meta", 4);
    return build_box(out, "udta", meta, nm);
}

// Grava o MP4 bom: video (H.264 ou H.265) com quadros B, audio AAC que entra atrasado e
// metadados descritivos. 'corpo' e o tamanho basico de cada amostra de video. 1 em sucesso.
static int build_good(const char* path, int hevc, int body)
{
    unsigned char cfg[128], sample[8192], audio[32], *arq;
    Mp4Mux* mux; int n = 0, i; long tam, pm, tm = 0, nu;

    if (hevc)
    {
        memset(cfg, 0, 23); cfg[0] = 1; cfg[1] = 0x01; cfg[2] = 0x60; cfg[12] = 0x5D; cfg[13] = 0xF0;
        cfg[15] = 0xFC; cfg[16] = 0xFD; cfg[17] = 0xF8; cfg[18] = 0xF8; cfg[21] = 0x0F; cfg[22] = 3;
        n = 23;
        cfg[n++] = 0xA0; cfg[n++] = 0; cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(VPS265); memcpy(cfg + n, VPS265, sizeof(VPS265)); n += sizeof(VPS265);
        cfg[n++] = 0xA1; cfg[n++] = 0; cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(SPS265); memcpy(cfg + n, SPS265, sizeof(SPS265)); n += sizeof(SPS265);
        cfg[n++] = 0xA2; cfg[n++] = 0; cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(PPS265); memcpy(cfg + n, PPS265, sizeof(PPS265)); n += sizeof(PPS265);
        mux = mp4_open_hevc(path, LARG, HEIGHT, cfg, n, ASC_LC, (int)sizeof(ASC_LC), 44100, 2);
    }
    else
    {
        cfg[n++] = 1; cfg[n++] = 0x42; cfg[n++] = 0xC0; cfg[n++] = 0x1E; cfg[n++] = 0xFF; cfg[n++] = 0xE1;
        cfg[n++] = 0; cfg[n++] = sizeof(SPS264); memcpy(cfg + n, SPS264, sizeof(SPS264)); n += sizeof(SPS264);
        cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(PPS264); memcpy(cfg + n, PPS264, sizeof(PPS264)); n += sizeof(PPS264);
        mux = mp4_open2(path, LARG, HEIGHT, cfg, n, ASC_LC, (int)sizeof(ASC_LC), 44100, 2);
    }
    if (!mux) return 0;

    for (i = 0; i < N_VIDEO; i++)
    {
        int na = build_sample(sample, hevc, i, body);
        mp4_write_video2(mux, (int64_t)ORDER[i] * 40, (int64_t)(i - 1) * 40, i == 0 || i == 7, sample, na);
    }
    mp4_set_audio_start(mux, 120);
    for (i = 0; i < N_AUDIO; i++)
    {
        memset(audio, 0x5A + i, sizeof(audio));
        mp4_write_audio(mux, 1024, audio, 16 + (i % 5));
    }
    mp4_close(mux);

    // o moov e a ultima caixa: o udta entra no fim dele e o tamanho do moov cresce junto
    arq = (unsigned char*)malloc(MAX_ARQ);
    tam = read_all(path, arq, MAX_ARQ - 1024);
    pm = tam > 0 ? box_top(arq, tam, "moov", &tm) : -1;
    if (pm < 0 || pm + tm != tam) { free(arq); return 0; }
    nu = build_udta(arq + tam);
    put32(arq + pm, (unsigned long)(tm + nu));
    i = record(path, arq, tam + nu);
    free(arq);
    return i;
}

// Mesmo conteudo com o moov ANTES das amostras (arquivo preparado para streaming): e o
// formato em que um upload interrompido deixa as tabelas inteiras e as amostras pela metade.
// Devolve o tamanho novo (0 em falha); *fim_moov recebe onde o moov termina.
static long moov_na_front(const unsigned char* d, long n, unsigned char* out, long* end_moov)
{
    // ftyp no comeco e moov no fim; o que fica no meio (o 'free' reservado e o mdat) vai junto,
    // depois do moov
    long tf = 0, tm = 0, pf = box_top(d, n, "ftyp", &tf), pm = box_top(d, n, "moov", &tm), k;
    unsigned char* m;
    if (pf != 0 || pm <= tf || pm + tm != n) return 0;
    memcpy(out, d, (size_t)tf);
    m = out + tf; memcpy(m, d + pm, (size_t)tm);
    memcpy(out + tf + tm, d + tf, (size_t)(pm - tf));
    for (k = 0; k + 16 <= tm; k++)                      // cada stco: as amostras andaram 'tm' bytes
        if (memcmp(m + k, "stco", 4) == 0)
        {
            unsigned long cnt = be32(m + k + 8), e;
            for (e = 0; e < cnt && k + 12 + (long)e * 4 + 4 <= tm; e++)
                put32(m + k + 12 + e * 4, be32(m + k + 12 + e * 4) + (unsigned long)tm);
        }
    *end_moov = tf + tm;
    return n;
}

// ---- alocador com pagina de guarda para o buffer do moov ---------------------------------

#define KEEP_MAX 8
static struct { unsigned char* base; size_t total; unsigned char* ptr; } g_keep[KEEP_MAX];
static long g_tam_file;        // tamanho do arquivo em teste: pedido maior que isso nao tem proporcao
static long g_request_big;      // maior pedido recusado por falta de proporcao (0 = nenhum)

static size_t pagina(void)
{
#ifdef _WIN32
    SYSTEM_INFO si; GetSystemInfo(&si); return (size_t)si.dwPageSize;
#else
    return (size_t)sysconf(_SC_PAGESIZE);
#endif
}

static void* alloc_keep(size_t n)
{
    size_t pg = pagina(), body = (n + pg - 1) / pg * pg, total = body + pg;
    unsigned char* base; int i;
    if ((long long)n > (long long)g_tam_file + 64) { if ((long)n > g_request_big || n > 0x7FFFFFFF) g_request_big = n > 0x7FFFFFFF ? 0x7FFFFFFF : (long)n; return 0; }
    for (i = 0; i < KEEP_MAX && g_keep[i].base; i++) {}
    if (i == KEEP_MAX) return 0;
#ifdef _WIN32
    { DWORD old;
      base = (unsigned char*)VirtualAlloc(0, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (!base) return 0;
      VirtualProtect(base + body, pg, PAGE_NOACCESS, &old); }
#else
    base = (unsigned char*)mmap(0, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == (unsigned char*)MAP_FAILED) return 0;
    mprotect(base + body, pg, PROT_NONE);
#endif
    g_keep[i].base = base; g_keep[i].total = total; g_keep[i].ptr = base + body - n;
    return g_keep[i].ptr;
}

static void release_keep(int i)
{
#ifdef _WIN32
    VirtualFree(g_keep[i].base, 0, MEM_RELEASE);
#else
    munmap(g_keep[i].base, g_keep[i].total);
#endif
    g_keep[i].base = 0; g_keep[i].ptr = 0;
}

static void free_keep(void* p)
{
    int i;
    for (i = 0; i < KEEP_MAX; i++) if (g_keep[i].base && g_keep[i].ptr == (unsigned char*)p) { release_keep(i); return; }
}

static void clear_guards(void) { int i; for (i = 0; i < KEEP_MAX; i++) if (g_keep[i].base) release_keep(i); }

// ---- o que cada arquivo ruim tem de aguentar ----------------------------------------------

typedef struct
{
    int  plan_ok, opened, error_read, video, audio;
    long long bytes;
    char msg[200];      // incoerencia encontrada (vazio = nenhuma)
}
Use;

static int text_closed(const char* s, size_t cap) { return memchr(s, 0, cap) != 0; }

static int isInconsistent(Use* u, const char* fmt, long a, long b)
{
    if (!u->msg[0]) snprintf(u->msg, sizeof(u->msg), fmt, a, b);
    return 1;
}

// Passa o arquivo por tudo o que le MP4. 0 = nada estranho; 1 = devolveu algo incoerente
// (em u->msg). Queda e laco aparecem para quem chama (protegido / relogio).
static int exercises(const char* path, long tam, Use* u)
{
    FragPlan pl; Mp4Meta meta; MediaSource* src;
    int64_t *tp = 0, *td = 0, *ms = 0; uint32_t n = 0;
    volatile unsigned sum = 0;

    memset(u, 0, sizeof(*u));

    if (frag_plan(path, &pl))
    {
        u->plan_ok = 1;
        if (pl.Width <= 0 || pl.Width > 16384 || pl.Height <= 0 || pl.Height > 16384) isInconsistent(u, "plan with dimension %ld x %ld", pl.Width, pl.Height);
        if (!(pl.Duration > 0.0) || !(pl.Duration < 1e15)) isInconsistent(u, "plan with duration out of any range (%ld s)", (long)pl.Duration, 0);
        if (pl.TrackCount < 1 || pl.TrackCount > FRAG_MAX_TRACKS) isInconsistent(u, "plan with %ld tracks", pl.TrackCount, 0);
    }

    if (mp4_metadata(path, &meta))
        if (!text_closed(meta.Title, sizeof(meta.Title)) || !text_closed(meta.Author, sizeof(meta.Author)) ||
            !text_closed(meta.Album, sizeof(meta.Album)) || !text_closed(meta.Data, sizeof(meta.Data)) ||
            !text_closed(meta.Description, sizeof(meta.Description)) || !text_closed(meta.Genre, sizeof(meta.Genre)))
            isInconsistent(u, "text metadata without an end inside the field", 0, 0);

    // cada amostra ocupa ao menos um byte: mais amostras que bytes e tabela inventada
    if (mp4_video_times_us(path, &tp, &td, &n) == 0)
    {
        if (!tp || !td || n == 0) isInconsistent(u, "times returned without a table (n=%ld)", (long)n, 0);
        else if ((long long)n > (long long)tam) isInconsistent(u, "time table with %ld samples in a %ld-byte file", (long)n, tam);
        else sum += (unsigned)(tp[0] + tp[n - 1] + td[0] + td[n - 1]);
    }
    if (tp) memop_free_raw(tp);
    if (td) memop_free_raw(td);

    n = 0;
    if (mp4_video_pts_ms(path, &ms, &n) == 0)
    {
        if (!ms || n == 0) isInconsistent(u, "times (ms) returned without a table (n=%ld)", (long)n, 0);
        else if ((long long)n > (long long)tam) isInconsistent(u, "time table (ms) with %ld samples in a %ld-byte file", (long)n, tam);
        else sum += (unsigned)(ms[0] + ms[n - 1]);
    }
    if (ms) memop_free_raw(ms);

    src = source_file_open(path);
    if (src)
    {
        MediaStreamInfo info[4]; GwPacket pk; int ns = 0, i, r, lidos = 0;
        u->opened = 1;
        memset(info, 0, sizeof(info));
        src->Info(src, info, 4, &ns);
        for (i = 0; i < ns && i < 4; i++)
            if (info[i].Type == MSTREAM_VIDEO && (info[i].Width <= 0 || info[i].Width > 16384 || info[i].Height <= 0 || info[i].Height > 16384))
                isInconsistent(u, "source with %ld x %ld video", info[i].Width, info[i].Height);
        while ((r = src->Read(src, &pk)) == 1)
        {
            if (++lidos > 2 * tam + 16) { isInconsistent(u, "the source delivered more than %ld packets from a %ld-byte file", (long)lidos - 1, tam); break; }
            if (pk.Size < 0 || pk.Size > tam + 4096 || (pk.Size > 0 && !pk.Data)) { isInconsistent(u, "%ld-byte packet in a %ld-byte file", (long)pk.Size, tam); break; }
            if (pk.Size > 0) sum += (unsigned)pk.Data[0] + pk.Data[pk.Size - 1];   // toca as pontas: ponteiro ruim aparece aqui
            if (pk.Stream == 0) u->video++; else u->audio++;
            u->bytes += pk.Size;
        }
        if (r < 0) u->error_read = 1;
        src->Close(src);
    }
    return u->msg[0] ? 1 : 0;
}

// ---- queda vira resultado, nao fim do processo de teste ----------------------------------

#ifdef _WIN32
static unsigned long g_exception;
static int filter(unsigned long code) { g_exception = code; return EXCEPTION_EXECUTE_HANDLER; }

static int is_protected(const char* path, long tam, Use* u)
{
    int rc;
    __try { rc = exercises(path, tam, u); }
    __except (filter(GetExceptionCode()))
    {
        if (g_exception == EXCEPTION_STACK_OVERFLOW) _resetstkoflw();
        rc = -1;
    }
    return rc;
}
static void prepare_protection(void) {}
static void undo_protection(void) {}
#else
static sigjmp_buf g_jump;
static volatile unsigned long g_exception;
static struct sigaction g_before[3];
static char g_stack_signal[1 << 16];

static void on_signal(int s) { g_exception = (unsigned long)s; siglongjmp(g_jump, 1); }

static void prepare_protection(void)
{
    stack_t ss; struct sigaction sa;
    memset(&ss, 0, sizeof(ss)); ss.ss_sp = g_stack_signal; ss.ss_size = sizeof(g_stack_signal); sigaltstack(&ss, 0);
    memset(&sa, 0, sizeof(sa)); sa.sa_handler = on_signal; sa.sa_flags = SA_ONSTACK | SA_NODEFER; sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_before[0]); sigaction(SIGBUS, &sa, &g_before[1]); sigaction(SIGFPE, &sa, &g_before[2]);
}
static void undo_protection(void)
{
    sigaction(SIGSEGV, &g_before[0], 0); sigaction(SIGBUS, &g_before[1], 0); sigaction(SIGFPE, &g_before[2], 0);
}
static int is_protected(const char* path, long tam, Use* u)
{
    if (sigsetjmp(g_jump, 1) == 0) return exercises(path, tam, u);
    return -1;
}
#endif

// ---- varredura ---------------------------------------------------------------------------

typedef struct
{
    long files, drops, slow, inconsistentCount, without_ratio, accepted_unexpected;
    int  limit;             // para de varrer ao chegar a tantos defeitos (a varredura ja provou o que tinha de provar)
    char first[5][300];   // o primeiro defeito de cada tipo, com o arquivo que o causou
    int  trace;             // 1: grava em disco qual arquivo esta em teste (para achar um laco sem fim)
}
Scan;

static long defects(const Scan* v) { return v->drops + v->slow + v->inconsistentCount + v->without_ratio + v->accepted_unexpected; }
static int  arrives(const Scan* v)    { return defects(v) >= v->limit; }

enum { T_CRASH = 0, T_INCONSISTENT, T_RATIO, T_SLOW, T_ACCEPTED };

static void note(Scan* v, int type, const char* o_that, const char* file)
{
    if (!v->first[type][0]) snprintf(v->first[type], sizeof(v->first[type]), "[%s: %s]", file, o_that);
}

static void init(Scan* v)
{
    const char* e = getenv("BADMP4_LIMIT");
    memset(v, 0, sizeof(*v));
    v->limit = e && atoi(e) > 0 ? atoi(e) : 30;
    v->trace = getenv("BADMP4_TRACE") != 0;
}

// Roda um arquivo ruim ja gravado. 'descr' diz o que ele e. Devolve 1 se rodou ate o fim sem
// queda (u preenchido), 0 se caiu.
static int run_case(Scan* v, const char* path, long tam, const char* descr, Use* u)
{
    long long t0; int rc; char o_that[240];

    if (v->trace) { char p[300]; FILE* f; file_path(p, sizeof(p), "rastro.txt"); f = fopen(p, "w"); if (f) { fputs(descr, f); fclose(f); } }
    v->files++;
    g_tam_file = tam; g_request_big = 0; g_exception = 0;
    t0 = now_ms();
    rc = is_protected(path, tam, u);
    t0 = now_ms() - t0;

    if (rc < 0)
    {
        clear_guards();
        v->drops++;
        snprintf(o_that, sizeof(o_that), "crashed the process (exception 0x%lX)", (unsigned long)g_exception);
        note(v, T_CRASH, o_that, descr);
        return 0;
    }
    if (rc > 0) { v->inconsistentCount++; note(v, T_INCONSISTENT, u->msg, descr); }
    if (g_request_big) { v->without_ratio++; snprintf(o_that, sizeof(o_that), "asked %ld bytes for the moov of a %ld-byte file", g_request_big, tam); note(v, T_RATIO, o_that, descr); }
    if (t0 > slow_ms()) { v->slow++; snprintf(o_that, sizeof(o_that), "took %ld ms", (long)t0); note(v, T_SLOW, o_that, descr); }
    return 1;
}

static long long live(void)
{
    MemPoolStats s;
    memop_get_stats(&s);
    return (long long)s.alloc_count - (long long)s.free_count;
}

// O arquivo bom tem de ser lido inteiro e certo: e dele que os ruins derivam.
static const char* check_good(const char* path, long tam, Use* u)
{
    Mp4Meta meta;
    if (exercises(path, tam, u) != 0) return u->msg;
    if (!u->plan_ok) return "the good file produced no plan";
    if (!u->opened) return "the good file did not open as a source";
    if (u->error_read) return "reading the good file ended with an error";
    if (u->video != N_VIDEO) { snprintf(u->msg, sizeof(u->msg), "the good file delivered %d video frames, %d expected", u->video, N_VIDEO); return u->msg; }
    if (u->audio != N_AUDIO) { snprintf(u->msg, sizeof(u->msg), "the good file delivered %d audio packets, %d expected", u->audio, N_AUDIO); return u->msg; }
    if (!mp4_metadata(path, &meta) || strcmp(meta.Title, TITULO) != 0) return "the title of the good file was not read";
    return 0;
}

static unsigned char g_good[MAX_ARQ], g_front[MAX_ARQ], g_bad[MAX_ARQ];   // os testes rodam um de cada vez

#define SUMMARY "%ld bad files: %ld crashed the process %s, %ld returned inconsistent data %s, %ld asked for disproportionate memory %s, %ld took too long %s, %ld were accepted without being whole %s%s"
#define SUMMARY_ARGS(v) (v).files, (v).drops, (v).first[T_CRASH], (v).inconsistentCount, (v).first[T_INCONSISTENT], (v).without_ratio, (v).first[T_RATIO],                        (v).slow, (v).first[T_SLOW], (v).accepted_unexpected, (v).first[T_ACCEPTED], arrives(&(v)) ? " (sweep stopped at the defect limit)" : ""

// ---- BadMp4.Truncated ----------------------------------------------------------------------
// O arquivo cortado em cada byte, nos dois formatos (moov no fim e moov na frente). Nenhum
// corte pode ser aceito: com o moov no fim falta o moov; com o moov na frente as tabelas estao
// inteiras e faltam amostras, que e como um upload interrompido chega.
void test_truncated(TestResult* r)
{
    char good[300], bad[300], descr[160]; const char* error;
    Scan v; Use u; long long before; int hevc, format; long n, nf, end_moov = 0, cut;

    t_start(r);
    file_path(good, sizeof(good), "bom.mp4"); file_path(bad, sizeof(bad), "ruim.mp4");
    init(&v);
    prepare_protection();
    mp4_moov_set_allocator(alloc_keep, free_keep);
    before = -1;

    for (hevc = 0; hevc < 2 && !arrives(&v); hevc++)
    {
        if (!build_good(good, hevc, 24)) { error = "could not build the good file"; goto failure; }
        n = read_all(good, g_good, MAX_ARQ);
        g_tam_file = n; if ((error = check_good(good, n, &u)) != 0) goto failure;
        nf = moov_na_front(g_good, n, g_front, &end_moov);
        if (nf != n || !record(bad, g_front, nf)) { error = "could not build the file with the moov in front"; goto failure; }
        if ((error = check_good(bad, nf, &u)) != 0) goto failure;
        if (before < 0) before = live();          // depois do aquecimento: o que a primeira leitura aloca de vez fica fora da conta

        for (format = 0; format < 2 && !arrives(&v); format++)
        {
            const unsigned char* d = format ? g_front : g_good;
            for (cut = 0; cut < n && !arrives(&v); cut++)
            {
                snprintf(descr, sizeof(descr), "%s, moov %s, cut at %ld of %ld bytes", hevc ? "H.265" : "H.264", format ? "in front" : "at the end", cut, n);
                if (!record(bad, d, cut)) { error = "could not write the bad file"; goto failure; }
                if (run_case(&v, bad, cut, descr, &u) && (u.plan_ok || u.opened))
                {
                    v.accepted_unexpected++;
                    note(&v, T_ACCEPTED, u.opened ? "opened as a source without being whole" : "produced a plan without being whole", descr);
                }
            }
        }
    }

    mp4_moov_set_allocator(0, 0); undo_protection();
    T_ASSERT(r, defects(&v) == 0, SUMMARY, SUMMARY_ARGS(v));
    T_ASSERT(r, live() == before, "reading %ld truncated files left %lld memory blocks behind", v.files, live() - before);
    printf("BadMp4.Truncated: %ld cut files, all refused, no crash, no leak\n", v.files);
    return;

failure:
    mp4_moov_set_allocator(0, 0); undo_protection();
    T_ASSERT(r, 0, "%s", error);
}

// ---- BadMp4.Corrupted --------------------------------------------------------------------
// Cada posicao do moov (e do comeco do arquivo) com 4 bytes trocados por valores de borda:
// zero, 1 (que em tamanho de caixa quer dizer "tamanho de 64 bits a seguir"), o maior
// positivo, tudo 1, e o vizinho de cima e de baixo do valor original. O arquivo pode ate
// continuar valido; o que nao pode e derrubar, travar, vazar, pedir memoria sem proporcao ou
// devolver numero sem sentido.
void test_corrupted(TestResult* r)
{
    char good[300], bad[300], descr[160]; const char* error;
    Scan v; Use u; long long before; int hevc, k; long n, pm, tm = 0, pos;

    t_start(r);
    file_path(good, sizeof(good), "bom.mp4"); file_path(bad, sizeof(bad), "ruim.mp4");
    init(&v);
    prepare_protection();
    mp4_moov_set_allocator(alloc_keep, free_keep);
    before = -1;

    for (hevc = 0; hevc < 2 && !arrives(&v); hevc++)
    {
        if (!build_good(good, hevc, 24)) { error = "could not build the good file"; goto failure; }
        n = read_all(good, g_good, MAX_ARQ);
        g_tam_file = n; if ((error = check_good(good, n, &u)) != 0) goto failure;
        pm = box_top(g_good, n, "moov", &tm);
        if (pm < 0) { error = "good file without moov"; goto failure; }
        if (before < 0) before = live();

        for (pos = 0; pos + 4 <= n && !arrives(&v); pos++)
        {
            unsigned long orig, values[6];
            if (pos >= 48 && pos < pm) { pos = pm - 1; continue; }     // o miolo do mdat nao e tabela: sao as amostras
            orig = be32(g_good + pos);
            values[0] = 0; values[1] = 1; values[2] = 0x7FFFFFFFUL; values[3] = 0xFFFFFFFFUL; values[4] = orig + 1; values[5] = orig - 1;
            for (k = 0; k < 6 && !arrives(&v); k++)
            {
                if (values[k] == orig) continue;
                memcpy(g_bad, g_good, (size_t)n);
                put32(g_bad + pos, values[k] & 0xFFFFFFFFUL);
                snprintf(descr, sizeof(descr), "%s, 4 bytes at %ld (was 0x%08lX) replaced by 0x%08lX", hevc ? "H.265" : "H.264", pos, orig, values[k] & 0xFFFFFFFFUL);
                if (!record(bad, g_bad, n)) { error = "could not write the bad file"; goto failure; }
                run_case(&v, bad, n, descr, &u);
            }
        }
    }

    mp4_moov_set_allocator(0, 0); undo_protection();
    T_ASSERT(r, defects(&v) == 0, SUMMARY, SUMMARY_ARGS(v));
    T_ASSERT(r, live() == before, "reading %ld corrupted files left %lld memory blocks behind", v.files, live() - before);
    printf("BadMp4.Corrupted: %ld corrupted files, no crash, no inconsistent data, no disproportionate request, no leak\n", v.files);
    return;

failure:
    mp4_moov_set_allocator(0, 0); undo_protection();
    T_ASSERT(r, 0, "%s", error);
}

// ---- BadMp4.FailedReadBecomesError -------------------------------------------------------
// As tabelas foram lidas com o arquivo inteiro e, na hora de buscar a amostra, ela nao esta
// la (disco de rede que caiu, arquivo trocado por baixo). Quem le o quadro tem de devolver
// erro e deixar o buffer do chamador como estava: valido e dele. E a fonte tem de terminar
// em erro, nao em "fim do arquivo" com quadros a menos.
void test_failed_read_becomes_error(TestResult* r)
{
    char good[300], short_one[300];
    FrameIndexList* fl; MediaBuffer output; FILE* f; long n; int rc, rc2, tam_right, didRelease; void* probe;
    Use u; const char* error;

    t_start(r);
    file_path(good, sizeof(good), "bom_grande.mp4"); file_path(short_one, sizeof(short_one), "curto.mp4");
    T_ASSERT(r, build_good(good, 0, 3000), "could not build the good file");   // amostras de 3 KB: maior que o buffer de leitura do arquivo
    n = read_all(good, g_good, MAX_ARQ);
    g_tam_file = n; error = check_good(good, n, &u);
    T_ASSERT(r, error == 0, "%s", error ? error : "");
    T_ASSERT(r, record(short_one, g_good, 2000), "could not write the short file");   // so o comeco: a 1a amostra nao cabe

    fl = mp4builder_get_frames(good);
    T_ASSERT(r, fl && fl->Count == N_VIDEO, "the good file gave no frame list");

    // 1) leitura boa, para o buffer existir
    memset(&output, 0, sizeof(output));
    f = fopen(good, "rb");
    rc = h26x_put_single_frame(f, fl->Frames[0], &fl->Metadata, &output);
    fclose(f);
    tam_right = output.Size;
    if (rc != 0 || !output.Data || tam_right <= 0) { mframe_list_release(&fl); T_ASSERT(r, 0, "reading a frame of the good file failed (code %d)", rc); }

    // 2) a mesma leitura contra um arquivo onde a amostra nao esta: tem de falhar...
    f = fopen(short_one, "rb");
    rc = h26x_put_single_frame(f, fl->Frames[0], &fl->Metadata, &output);
    fclose(f);
    // ...e o buffer continua sendo do chamador: nem liberado por baixo, nem trocado. A prova de
    // que foi liberado: o pool entrega o MESMO endereco ao proximo pedido do mesmo tamanho.
    probe = output.Data ? memop_alloc_raw((uint64)output.Max + 1) : 0;
    didRelease = probe && probe == (void*)output.Data;
    if (probe && !didRelease) memop_free_raw(probe);
    if (rc == 0 || !output.Data || didRelease)
    {
        if (output.Data) memop_free_raw(output.Data);     // se foi liberado, a sonda e o mesmo bloco: sai uma vez so
        mframe_list_release(&fl);
        T_ASSERT(r, rc != 0, "reading a frame that is not in the file returned success");
        T_ASSERT(r, !didRelease, "the failed read released the caller's buffer and left the pointer pointing at it: the pool gave the same address to the next request");
        T_ASSERT(r, 0, "the failed read left the caller's buffer without a pointer");
    }

    // 3) e a leitura boa seguinte funciona no mesmo buffer
    f = fopen(good, "rb");
    rc2 = h26x_put_single_frame(f, fl->Frames[0], &fl->Metadata, &output);
    fclose(f);
    rc = output.Size;
    memop_free_raw(output.Data);
    mframe_list_release(&fl);
    T_ASSERT(r, rc2 == 0 && rc == tam_right, "after a failed read, the good read gave code %d and %d bytes (expected %d)", rc2, rc, tam_right);

#ifndef _WIN32
    // 4) a fonte inteira: o arquivo e cortado por baixo depois de aberto. (No Windows quem
    // abriu para leitura impede o corte por outro, entao esta parte so roda no Linux.)
    {
        MediaSource* src = source_file_open(good); GwPacket pk; int lidos = 0, rr;
        T_ASSERT(r, src != 0, "the good file did not open as a source");
        while (lidos < 2 && (rr = src->Read(src, &pk)) == 1) lidos++;
        if (truncate(good, 2000) != 0) { src->Close(src); T_ASSERT(r, 0, "could not cut the open file"); }
        while ((rr = src->Read(src, &pk)) == 1) lidos++;
        src->Close(src);
        T_ASSERT(r, rr < 0, "the source lost the file midway and ended as a normal end, with %d packets", lidos);
    }
#endif
}
