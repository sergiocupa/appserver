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

#include "testes.h"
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

#define PASTA      "unittests_tmp/mp4ruim"
#define LARG       320
#define ALT        240
#define N_VIDEO    12
#define N_AUDIO    10
#define TITULO     "Filme de teste"
#define MAX_ARQ    (512 * 1024)
#define LENTO_MS   2000      // um arquivo de poucos KB que leva mais que isso esta em laco

// ---- relogio e arquivos ------------------------------------------------------------------

static long long agora_ms(void)
{
#ifdef _WIN32
    return (long long)GetTickCount64();
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static void caminho(char* out, int tam, const char* nome)
{
    gw_mkdir_p(PASTA);
    snprintf(out, (size_t)tam, "%s/%s", PASTA, nome);
}

static long le_tudo(const char* path, unsigned char* buf, long cap)
{
    FILE* f = fopen(path, "rb"); long n;
    if (!f) return -1;
    n = (long)fread(buf, 1, (size_t)cap, f);
    fclose(f);
    return n;
}

static int grava(const char* path, const unsigned char* d, long n)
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

static void poe32(unsigned char* p, unsigned long v)
{
    p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v;
}

// Caixa de primeiro nivel 'tipo': devolve onde comeca (ou -1) e o tamanho dela.
static long caixa_topo(const unsigned char* d, long n, const char* tipo, long* tam)
{
    long p = 0;
    while (p + 8 <= n)
    {
        long sz = (long)be32(d + p);
        if (sz < 8 || p + sz > n) return -1;
        if (memcmp(d + p + 4, tipo, 4) == 0) { *tam = sz; return p; }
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
static const int ORDEM[N_VIDEO] = { 0, 3, 1, 2, 6, 4, 5, 9, 7, 8, 11, 10 };

static int poe_nal(unsigned char* p, const unsigned char* cab, int ncab, int corpo, int semente)
{
    int i, n = ncab + corpo;
    poe32(p, (unsigned long)n);
    memcpy(p + 4, cab, (size_t)ncab);
    for (i = 0; i < corpo; i++) p[4 + ncab + i] = (unsigned char)(0x80 | ((semente * 7 + i * 13) & 0x7F));
    return 4 + n;
}

// Uma amostra de video: NALs com prefixo de tamanho de 4 bytes. A primeira e a oitava sao
// quadro-chave, com um NAL de informacao antes (amostra com mais de um NAL).
static int monta_amostra(unsigned char* p, int hevc, int i, int corpo)
{
    static const unsigned char SEI264[] = { 0x06 }, IDR264[] = { 0x65, 0x88 }, P264[] = { 0x41, 0x9A };
    static const unsigned char SEI265[] = { 0x4E, 0x01 }, IDR265[] = { 0x26, 0x01 }, P265[] = { 0x02, 0x01 };
    int chave = (i == 0 || i == 7), n = 0;
    if (chave) n += hevc ? poe_nal(p + n, SEI265, 2, 5, i) : poe_nal(p + n, SEI264, 1, 5, i);
    if (hevc) n += poe_nal(p + n, chave ? IDR265 : P265, 2, corpo + i * 3, i);
    else      n += poe_nal(p + n, chave ? IDR264 : P264, 2, corpo + i * 3, i);
    return n;
}

static int monta_caixa(unsigned char* out, const char* tipo, const unsigned char* corpo, int n)
{
    poe32(out, (unsigned long)(8 + n)); memcpy(out + 4, tipo, 4);
    if (n > 0) memmove(out + 8, corpo, (size_t)n);
    return 8 + n;
}

// udta > meta > ilst com titulo e autor, para a leitura de metadados descritivos ter o que ler.
static int monta_udta(unsigned char* out)
{
    static const unsigned char NAM[4] = { 0xA9, 'n', 'a', 'm' }, ART[4] = { 0xA9, 'A', 'R', 'T' };
    unsigned char dado[96], item[2][128], ilst[300], meta[320];
    const char* texto[2] = { TITULO, "Autor de teste" };
    int k, ni[2], nl = 0, nm;
    for (k = 0; k < 2; k++)
    {
        int nt = (int)strlen(texto[k]), nd;
        poe32(dado, 1); poe32(dado + 4, 0); memcpy(dado + 8, texto[k], (size_t)nt);
        nd = monta_caixa(item[k] + 8, "data", dado, 8 + nt);
        poe32(item[k], (unsigned long)(8 + nd)); memcpy(item[k] + 4, k == 0 ? NAM : ART, 4);
        ni[k] = 8 + nd;
        memcpy(ilst + 8 + nl, item[k], (size_t)ni[k]); nl += ni[k];
    }
    poe32(ilst, (unsigned long)(8 + nl)); memcpy(ilst + 4, "ilst", 4);
    poe32(meta + 8, 0);                                   // meta e "full box": versao e flags
    memcpy(meta + 12, ilst, (size_t)(8 + nl));
    nm = 12 + 8 + nl;
    poe32(meta, (unsigned long)nm); memcpy(meta + 4, "meta", 4);
    return monta_caixa(out, "udta", meta, nm);
}

// Grava o MP4 bom: video (H.264 ou H.265) com quadros B, audio AAC que entra atrasado e
// metadados descritivos. 'corpo' e o tamanho basico de cada amostra de video. 1 em sucesso.
static int monta_bom(const char* path, int hevc, int corpo)
{
    unsigned char cfg[128], amostra[8192], audio[32], *arq;
    Mp4Mux* mux; int n = 0, i; long tam, pm, tm = 0, nu;

    if (hevc)
    {
        memset(cfg, 0, 23); cfg[0] = 1; cfg[1] = 0x01; cfg[2] = 0x60; cfg[12] = 0x5D; cfg[13] = 0xF0;
        cfg[15] = 0xFC; cfg[16] = 0xFD; cfg[17] = 0xF8; cfg[18] = 0xF8; cfg[21] = 0x0F; cfg[22] = 3;
        n = 23;
        cfg[n++] = 0xA0; cfg[n++] = 0; cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(VPS265); memcpy(cfg + n, VPS265, sizeof(VPS265)); n += sizeof(VPS265);
        cfg[n++] = 0xA1; cfg[n++] = 0; cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(SPS265); memcpy(cfg + n, SPS265, sizeof(SPS265)); n += sizeof(SPS265);
        cfg[n++] = 0xA2; cfg[n++] = 0; cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(PPS265); memcpy(cfg + n, PPS265, sizeof(PPS265)); n += sizeof(PPS265);
        mux = mp4_open_hevc(path, LARG, ALT, cfg, n, ASC_LC, (int)sizeof(ASC_LC), 44100, 2);
    }
    else
    {
        cfg[n++] = 1; cfg[n++] = 0x42; cfg[n++] = 0xC0; cfg[n++] = 0x1E; cfg[n++] = 0xFF; cfg[n++] = 0xE1;
        cfg[n++] = 0; cfg[n++] = sizeof(SPS264); memcpy(cfg + n, SPS264, sizeof(SPS264)); n += sizeof(SPS264);
        cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(PPS264); memcpy(cfg + n, PPS264, sizeof(PPS264)); n += sizeof(PPS264);
        mux = mp4_open2(path, LARG, ALT, cfg, n, ASC_LC, (int)sizeof(ASC_LC), 44100, 2);
    }
    if (!mux) return 0;

    for (i = 0; i < N_VIDEO; i++)
    {
        int na = monta_amostra(amostra, hevc, i, corpo);
        mp4_write_video2(mux, (int64_t)ORDEM[i] * 40, (int64_t)(i - 1) * 40, i == 0 || i == 7, amostra, na);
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
    tam = le_tudo(path, arq, MAX_ARQ - 1024);
    pm = tam > 0 ? caixa_topo(arq, tam, "moov", &tm) : -1;
    if (pm < 0 || pm + tm != tam) { free(arq); return 0; }
    nu = monta_udta(arq + tam);
    poe32(arq + pm, (unsigned long)(tm + nu));
    i = grava(path, arq, tam + nu);
    free(arq);
    return i;
}

// Mesmo conteudo com o moov ANTES das amostras (arquivo preparado para streaming): e o
// formato em que um upload interrompido deixa as tabelas inteiras e as amostras pela metade.
// Devolve o tamanho novo (0 em falha); *fim_moov recebe onde o moov termina.
static long moov_na_frente(const unsigned char* d, long n, unsigned char* out, long* fim_moov)
{
    // ftyp no comeco e moov no fim; o que fica no meio (o 'free' reservado e o mdat) vai junto,
    // depois do moov
    long tf = 0, tm = 0, pf = caixa_topo(d, n, "ftyp", &tf), pm = caixa_topo(d, n, "moov", &tm), k;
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
                poe32(m + k + 12 + e * 4, be32(m + k + 12 + e * 4) + (unsigned long)tm);
        }
    *fim_moov = tf + tm;
    return n;
}

// ---- alocador com pagina de guarda para o buffer do moov ---------------------------------

#define GUARDA_MAX 8
static struct { unsigned char* base; size_t total; unsigned char* ptr; } g_guarda[GUARDA_MAX];
static long g_tam_arquivo;        // tamanho do arquivo em teste: pedido maior que isso nao tem proporcao
static long g_pedido_grande;      // maior pedido recusado por falta de proporcao (0 = nenhum)

static size_t pagina(void)
{
#ifdef _WIN32
    SYSTEM_INFO si; GetSystemInfo(&si); return (size_t)si.dwPageSize;
#else
    return (size_t)sysconf(_SC_PAGESIZE);
#endif
}

static void* aloca_guarda(size_t n)
{
    size_t pg = pagina(), corpo = (n + pg - 1) / pg * pg, total = corpo + pg;
    unsigned char* base; int i;
    if ((long long)n > (long long)g_tam_arquivo + 64) { if ((long)n > g_pedido_grande || n > 0x7FFFFFFF) g_pedido_grande = n > 0x7FFFFFFF ? 0x7FFFFFFF : (long)n; return 0; }
    for (i = 0; i < GUARDA_MAX && g_guarda[i].base; i++) {}
    if (i == GUARDA_MAX) return 0;
#ifdef _WIN32
    { DWORD antigo;
      base = (unsigned char*)VirtualAlloc(0, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (!base) return 0;
      VirtualProtect(base + corpo, pg, PAGE_NOACCESS, &antigo); }
#else
    base = (unsigned char*)mmap(0, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == (unsigned char*)MAP_FAILED) return 0;
    mprotect(base + corpo, pg, PROT_NONE);
#endif
    g_guarda[i].base = base; g_guarda[i].total = total; g_guarda[i].ptr = base + corpo - n;
    return g_guarda[i].ptr;
}

static void solta_guarda(int i)
{
#ifdef _WIN32
    VirtualFree(g_guarda[i].base, 0, MEM_RELEASE);
#else
    munmap(g_guarda[i].base, g_guarda[i].total);
#endif
    g_guarda[i].base = 0; g_guarda[i].ptr = 0;
}

static void libera_guarda(void* p)
{
    int i;
    for (i = 0; i < GUARDA_MAX; i++) if (g_guarda[i].base && g_guarda[i].ptr == (unsigned char*)p) { solta_guarda(i); return; }
}

static void limpa_guardas(void) { int i; for (i = 0; i < GUARDA_MAX; i++) if (g_guarda[i].base) solta_guarda(i); }

// ---- o que cada arquivo ruim tem de aguentar ----------------------------------------------

typedef struct
{
    int  plano_ok, abriu, erro_leitura, video, audio;
    long long bytes;
    char msg[200];      // incoerencia encontrada (vazio = nenhuma)
}
Uso;

static int texto_fechado(const char* s, size_t cap) { return memchr(s, 0, cap) != 0; }

static int incoerente(Uso* u, const char* fmt, long a, long b)
{
    if (!u->msg[0]) snprintf(u->msg, sizeof(u->msg), fmt, a, b);
    return 1;
}

// Passa o arquivo por tudo o que le MP4. 0 = nada estranho; 1 = devolveu algo incoerente
// (em u->msg). Queda e laco aparecem para quem chama (protegido / relogio).
static int exercita(const char* path, long tam, Uso* u)
{
    FragPlan pl; Mp4Meta meta; MediaSource* src;
    int64_t *tp = 0, *td = 0, *ms = 0; uint32_t n = 0;
    volatile unsigned soma = 0;

    memset(u, 0, sizeof(*u));

    if (frag_plan(path, &pl))
    {
        u->plano_ok = 1;
        if (pl.Width <= 0 || pl.Width > 16384 || pl.Height <= 0 || pl.Height > 16384) incoerente(u, "plano com dimensao %ld x %ld", pl.Width, pl.Height);
        if (!(pl.Duration > 0.0) || !(pl.Duration < 1e15)) incoerente(u, "plano com duracao fora de qualquer faixa (%ld s)", (long)pl.Duration, 0);
        if (pl.TrackCount < 1 || pl.TrackCount > FRAG_MAX_TRACKS) incoerente(u, "plano com %ld pistas", pl.TrackCount, 0);
    }

    if (mp4_metadata(path, &meta))
        if (!texto_fechado(meta.Titulo, sizeof(meta.Titulo)) || !texto_fechado(meta.Autor, sizeof(meta.Autor)) ||
            !texto_fechado(meta.Album, sizeof(meta.Album)) || !texto_fechado(meta.Data, sizeof(meta.Data)) ||
            !texto_fechado(meta.Descricao, sizeof(meta.Descricao)) || !texto_fechado(meta.Genero, sizeof(meta.Genero)))
            incoerente(u, "metadado de texto sem fim dentro do campo", 0, 0);

    // cada amostra ocupa ao menos um byte: mais amostras que bytes e tabela inventada
    if (mp4_video_times_us(path, &tp, &td, &n) == 0)
    {
        if (!tp || !td || n == 0) incoerente(u, "tempos devolvidos sem tabela (n=%ld)", (long)n, 0);
        else if ((long long)n > (long long)tam) incoerente(u, "tabela de tempos com %ld amostras num arquivo de %ld bytes", (long)n, tam);
        else soma += (unsigned)(tp[0] + tp[n - 1] + td[0] + td[n - 1]);
    }
    if (tp) memop_free_raw(tp);
    if (td) memop_free_raw(td);

    n = 0;
    if (mp4_video_pts_ms(path, &ms, &n) == 0)
    {
        if (!ms || n == 0) incoerente(u, "tempos (ms) devolvidos sem tabela (n=%ld)", (long)n, 0);
        else if ((long long)n > (long long)tam) incoerente(u, "tabela de tempos (ms) com %ld amostras num arquivo de %ld bytes", (long)n, tam);
        else soma += (unsigned)(ms[0] + ms[n - 1]);
    }
    if (ms) memop_free_raw(ms);

    src = source_file_open(path);
    if (src)
    {
        MediaStreamInfo info[4]; GwPacket pk; int ns = 0, i, r, lidos = 0;
        u->abriu = 1;
        memset(info, 0, sizeof(info));
        src->Info(src, info, 4, &ns);
        for (i = 0; i < ns && i < 4; i++)
            if (info[i].Type == MSTREAM_VIDEO && (info[i].Width <= 0 || info[i].Width > 16384 || info[i].Height <= 0 || info[i].Height > 16384))
                incoerente(u, "fonte com video de %ld x %ld", info[i].Width, info[i].Height);
        while ((r = src->Read(src, &pk)) == 1)
        {
            if (++lidos > 2 * tam + 16) { incoerente(u, "fonte entregou mais de %ld pacotes de um arquivo de %ld bytes", (long)lidos - 1, tam); break; }
            if (pk.Size < 0 || pk.Size > tam + 4096 || (pk.Size > 0 && !pk.Data)) { incoerente(u, "pacote de %ld bytes num arquivo de %ld", (long)pk.Size, tam); break; }
            if (pk.Size > 0) soma += (unsigned)pk.Data[0] + pk.Data[pk.Size - 1];   // toca as pontas: ponteiro ruim aparece aqui
            if (pk.Stream == 0) u->video++; else u->audio++;
            u->bytes += pk.Size;
        }
        if (r < 0) u->erro_leitura = 1;
        src->Close(src);
    }
    return u->msg[0] ? 1 : 0;
}

// ---- queda vira resultado, nao fim do processo de teste ----------------------------------

#ifdef _WIN32
static unsigned long g_excecao;
static int filtro(unsigned long codigo) { g_excecao = codigo; return EXCEPTION_EXECUTE_HANDLER; }

static int protegido(const char* path, long tam, Uso* u)
{
    int rc;
    __try { rc = exercita(path, tam, u); }
    __except (filtro(GetExceptionCode()))
    {
        if (g_excecao == EXCEPTION_STACK_OVERFLOW) _resetstkoflw();
        rc = -1;
    }
    return rc;
}
static void prepara_protecao(void) {}
static void desfaz_protecao(void) {}
#else
static sigjmp_buf g_salto;
static volatile unsigned long g_excecao;
static struct sigaction g_antes[3];
static char g_pilha_sinal[1 << 16];

static void ao_sinal(int s) { g_excecao = (unsigned long)s; siglongjmp(g_salto, 1); }

static void prepara_protecao(void)
{
    stack_t ss; struct sigaction sa;
    memset(&ss, 0, sizeof(ss)); ss.ss_sp = g_pilha_sinal; ss.ss_size = sizeof(g_pilha_sinal); sigaltstack(&ss, 0);
    memset(&sa, 0, sizeof(sa)); sa.sa_handler = ao_sinal; sa.sa_flags = SA_ONSTACK | SA_NODEFER; sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_antes[0]); sigaction(SIGBUS, &sa, &g_antes[1]); sigaction(SIGFPE, &sa, &g_antes[2]);
}
static void desfaz_protecao(void)
{
    sigaction(SIGSEGV, &g_antes[0], 0); sigaction(SIGBUS, &g_antes[1], 0); sigaction(SIGFPE, &g_antes[2], 0);
}
static int protegido(const char* path, long tam, Uso* u)
{
    if (sigsetjmp(g_salto, 1) == 0) return exercita(path, tam, u);
    return -1;
}
#endif

// ---- varredura ---------------------------------------------------------------------------

typedef struct
{
    long arquivos, quedas, lentos, incoerentes, sem_proporcao, aceitos_indevidos;
    int  limite;             // para de varrer ao chegar a tantos defeitos (a varredura ja provou o que tinha de provar)
    char primeiro[5][300];   // o primeiro defeito de cada tipo, com o arquivo que o causou
    int  rastro;             // 1: grava em disco qual arquivo esta em teste (para achar um laco sem fim)
}
Varredura;

static long defeitos(const Varredura* v) { return v->quedas + v->lentos + v->incoerentes + v->sem_proporcao + v->aceitos_indevidos; }
static int  chega(const Varredura* v)    { return defeitos(v) >= v->limite; }

enum { T_QUEDA = 0, T_INCOERENTE, T_PROPORCAO, T_LENTO, T_ACEITO };

static void anota(Varredura* v, int tipo, const char* o_que, const char* arquivo)
{
    if (!v->primeiro[tipo][0]) snprintf(v->primeiro[tipo], sizeof(v->primeiro[tipo]), "[%s: %s]", arquivo, o_que);
}

static void inicia(Varredura* v)
{
    const char* e = getenv("MP4RUIM_LIMITE");
    memset(v, 0, sizeof(*v));
    v->limite = e && atoi(e) > 0 ? atoi(e) : 30;
    v->rastro = getenv("MP4RUIM_RASTRO") != 0;
}

// Roda um arquivo ruim ja gravado. 'descr' diz o que ele e. Devolve 1 se rodou ate o fim sem
// queda (u preenchido), 0 se caiu.
static int roda(Varredura* v, const char* path, long tam, const char* descr, Uso* u)
{
    long long t0; int rc; char o_que[240];

    if (v->rastro) { char p[300]; FILE* f; caminho(p, sizeof(p), "rastro.txt"); f = fopen(p, "w"); if (f) { fputs(descr, f); fclose(f); } }
    v->arquivos++;
    g_tam_arquivo = tam; g_pedido_grande = 0; g_excecao = 0;
    t0 = agora_ms();
    rc = protegido(path, tam, u);
    t0 = agora_ms() - t0;

    if (rc < 0)
    {
        limpa_guardas();
        v->quedas++;
        snprintf(o_que, sizeof(o_que), "derrubou o processo (excecao 0x%lX)", (unsigned long)g_excecao);
        anota(v, T_QUEDA, o_que, descr);
        return 0;
    }
    if (rc > 0) { v->incoerentes++; anota(v, T_INCOERENTE, u->msg, descr); }
    if (g_pedido_grande) { v->sem_proporcao++; snprintf(o_que, sizeof(o_que), "pediu %ld bytes para o moov de um arquivo de %ld", g_pedido_grande, tam); anota(v, T_PROPORCAO, o_que, descr); }
    if (t0 > LENTO_MS) { v->lentos++; snprintf(o_que, sizeof(o_que), "levou %ld ms", (long)t0); anota(v, T_LENTO, o_que, descr); }
    return 1;
}

static long long vivos(void)
{
    MemPoolStats s;
    memop_get_stats(&s);
    return (long long)s.alloc_count - (long long)s.free_count;
}

// O arquivo bom tem de ser lido inteiro e certo: e dele que os ruins derivam.
static const char* confere_bom(const char* path, long tam, Uso* u)
{
    Mp4Meta meta;
    if (exercita(path, tam, u) != 0) return u->msg;
    if (!u->plano_ok) return "o arquivo bom nao gerou plano";
    if (!u->abriu) return "o arquivo bom nao abriu como fonte";
    if (u->erro_leitura) return "a leitura do arquivo bom terminou em erro";
    if (u->video != N_VIDEO) { snprintf(u->msg, sizeof(u->msg), "o arquivo bom entregou %d quadros de video, esperados %d", u->video, N_VIDEO); return u->msg; }
    if (u->audio != N_AUDIO) { snprintf(u->msg, sizeof(u->msg), "o arquivo bom entregou %d pacotes de audio, esperados %d", u->audio, N_AUDIO); return u->msg; }
    if (!mp4_metadata(path, &meta) || strcmp(meta.Titulo, TITULO) != 0) return "o titulo do arquivo bom nao foi lido";
    return 0;
}

static unsigned char g_bom[MAX_ARQ], g_frente[MAX_ARQ], g_ruim[MAX_ARQ];   // os testes rodam um de cada vez

#define RESUMO "%ld arquivos ruins: %ld derrubaram o processo %s, %ld devolveram dado incoerente %s, %ld pediram memoria sem proporcao %s, %ld demoraram %s, %ld foram aceitos sem estar inteiros %s%s"
#define RESUMO_ARGS(v) (v).arquivos, (v).quedas, (v).primeiro[T_QUEDA], (v).incoerentes, (v).primeiro[T_INCOERENTE], (v).sem_proporcao, (v).primeiro[T_PROPORCAO],                        (v).lentos, (v).primeiro[T_LENTO], (v).aceitos_indevidos, (v).primeiro[T_ACEITO], chega(&(v)) ? " (varredura interrompida no limite de defeitos)" : ""

// ---- Mp4Ruim.Truncado ----------------------------------------------------------------------
// O arquivo cortado em cada byte, nos dois formatos (moov no fim e moov na frente). Nenhum
// corte pode ser aceito: com o moov no fim falta o moov; com o moov na frente as tabelas estao
// inteiras e faltam amostras, que e como um upload interrompido chega.
void teste_mp4ruim_truncado(TestResult* r)
{
    char bom[300], ruim[300], descr[160]; const char* erro;
    Varredura v; Uso u; long long antes; int hevc, formato; long n, nf, fim_moov = 0, corte;

    t_start(r);
    caminho(bom, sizeof(bom), "bom.mp4"); caminho(ruim, sizeof(ruim), "ruim.mp4");
    inicia(&v);
    prepara_protecao();
    mp4_moov_alocador(aloca_guarda, libera_guarda);
    antes = -1;

    for (hevc = 0; hevc < 2 && !chega(&v); hevc++)
    {
        if (!monta_bom(bom, hevc, 24)) { erro = "nao foi possivel montar o arquivo bom"; goto falha; }
        n = le_tudo(bom, g_bom, MAX_ARQ);
        g_tam_arquivo = n; if ((erro = confere_bom(bom, n, &u)) != 0) goto falha;
        nf = moov_na_frente(g_bom, n, g_frente, &fim_moov);
        if (nf != n || !grava(ruim, g_frente, nf)) { erro = "nao foi possivel montar o arquivo com o moov na frente"; goto falha; }
        if ((erro = confere_bom(ruim, nf, &u)) != 0) goto falha;
        if (antes < 0) antes = vivos();          // depois do aquecimento: o que a primeira leitura aloca de vez fica fora da conta

        for (formato = 0; formato < 2 && !chega(&v); formato++)
        {
            const unsigned char* d = formato ? g_frente : g_bom;
            for (corte = 0; corte < n && !chega(&v); corte++)
            {
                snprintf(descr, sizeof(descr), "%s, moov %s, cortado em %ld de %ld bytes", hevc ? "H.265" : "H.264", formato ? "na frente" : "no fim", corte, n);
                if (!grava(ruim, d, corte)) { erro = "nao foi possivel gravar o arquivo ruim"; goto falha; }
                if (roda(&v, ruim, corte, descr, &u) && (u.plano_ok || u.abriu))
                {
                    v.aceitos_indevidos++;
                    anota(&v, T_ACEITO, u.abriu ? "abriu como fonte sem estar inteiro" : "gerou plano sem estar inteiro", descr);
                }
            }
        }
    }

    mp4_moov_alocador(0, 0); desfaz_protecao();
    T_ASSERT(r, defeitos(&v) == 0, RESUMO, RESUMO_ARGS(v));
    T_ASSERT(r, vivos() == antes, "a leitura de %ld arquivos truncados deixou %lld blocos de memoria para tras", v.arquivos, vivos() - antes);
    printf("Mp4Ruim.Truncado: %ld arquivos cortados, todos recusados, sem queda, sem vazamento\n", v.arquivos);
    return;

falha:
    mp4_moov_alocador(0, 0); desfaz_protecao();
    T_ASSERT(r, 0, "%s", erro);
}

// ---- Mp4Ruim.Corrompido --------------------------------------------------------------------
// Cada posicao do moov (e do comeco do arquivo) com 4 bytes trocados por valores de borda:
// zero, 1 (que em tamanho de caixa quer dizer "tamanho de 64 bits a seguir"), o maior
// positivo, tudo 1, e o vizinho de cima e de baixo do valor original. O arquivo pode ate
// continuar valido; o que nao pode e derrubar, travar, vazar, pedir memoria sem proporcao ou
// devolver numero sem sentido.
void teste_mp4ruim_corrompido(TestResult* r)
{
    char bom[300], ruim[300], descr[160]; const char* erro;
    Varredura v; Uso u; long long antes; int hevc, k; long n, pm, tm = 0, pos;

    t_start(r);
    caminho(bom, sizeof(bom), "bom.mp4"); caminho(ruim, sizeof(ruim), "ruim.mp4");
    inicia(&v);
    prepara_protecao();
    mp4_moov_alocador(aloca_guarda, libera_guarda);
    antes = -1;

    for (hevc = 0; hevc < 2 && !chega(&v); hevc++)
    {
        if (!monta_bom(bom, hevc, 24)) { erro = "nao foi possivel montar o arquivo bom"; goto falha; }
        n = le_tudo(bom, g_bom, MAX_ARQ);
        g_tam_arquivo = n; if ((erro = confere_bom(bom, n, &u)) != 0) goto falha;
        pm = caixa_topo(g_bom, n, "moov", &tm);
        if (pm < 0) { erro = "arquivo bom sem moov"; goto falha; }
        if (antes < 0) antes = vivos();

        for (pos = 0; pos + 4 <= n && !chega(&v); pos++)
        {
            unsigned long orig, valores[6];
            if (pos >= 48 && pos < pm) { pos = pm - 1; continue; }     // o miolo do mdat nao e tabela: sao as amostras
            orig = be32(g_bom + pos);
            valores[0] = 0; valores[1] = 1; valores[2] = 0x7FFFFFFFUL; valores[3] = 0xFFFFFFFFUL; valores[4] = orig + 1; valores[5] = orig - 1;
            for (k = 0; k < 6 && !chega(&v); k++)
            {
                if (valores[k] == orig) continue;
                memcpy(g_ruim, g_bom, (size_t)n);
                poe32(g_ruim + pos, valores[k] & 0xFFFFFFFFUL);
                snprintf(descr, sizeof(descr), "%s, 4 bytes em %ld (era 0x%08lX) trocados por 0x%08lX", hevc ? "H.265" : "H.264", pos, orig, valores[k] & 0xFFFFFFFFUL);
                if (!grava(ruim, g_ruim, n)) { erro = "nao foi possivel gravar o arquivo ruim"; goto falha; }
                roda(&v, ruim, n, descr, &u);
            }
        }
    }

    mp4_moov_alocador(0, 0); desfaz_protecao();
    T_ASSERT(r, defeitos(&v) == 0, RESUMO, RESUMO_ARGS(v));
    T_ASSERT(r, vivos() == antes, "a leitura de %ld arquivos corrompidos deixou %lld blocos de memoria para tras", v.arquivos, vivos() - antes);
    printf("Mp4Ruim.Corrompido: %ld arquivos corrompidos, sem queda, sem dado incoerente, sem pedido sem proporcao, sem vazamento\n", v.arquivos);
    return;

falha:
    mp4_moov_alocador(0, 0); desfaz_protecao();
    T_ASSERT(r, 0, "%s", erro);
}

// ---- Mp4Ruim.LeituraQueFalhaViraErro -------------------------------------------------------
// As tabelas foram lidas com o arquivo inteiro e, na hora de buscar a amostra, ela nao esta
// la (disco de rede que caiu, arquivo trocado por baixo). Quem le o quadro tem de devolver
// erro e deixar o buffer do chamador como estava: valido e dele. E a fonte tem de terminar
// em erro, nao em "fim do arquivo" com quadros a menos.
void teste_mp4ruim_leitura_que_falha_vira_erro(TestResult* r)
{
    char bom[300], curto[300];
    FrameIndexList* fl; MediaBuffer saida; FILE* f; long n; int rc, rc2, tam_certo, liberou; void* sonda;
    Uso u; const char* erro;

    t_start(r);
    caminho(bom, sizeof(bom), "bom_grande.mp4"); caminho(curto, sizeof(curto), "curto.mp4");
    T_ASSERT(r, monta_bom(bom, 0, 3000), "nao foi possivel montar o arquivo bom");   // amostras de 3 KB: maior que o buffer de leitura do arquivo
    n = le_tudo(bom, g_bom, MAX_ARQ);
    g_tam_arquivo = n; erro = confere_bom(bom, n, &u);
    T_ASSERT(r, erro == 0, "%s", erro ? erro : "");
    T_ASSERT(r, grava(curto, g_bom, 2000), "nao foi possivel gravar o arquivo curto");   // so o comeco: a 1a amostra nao cabe

    fl = mp4builder_get_frames(bom);
    T_ASSERT(r, fl && fl->Count == N_VIDEO, "o arquivo bom nao deu a lista de quadros");

    // 1) leitura boa, para o buffer existir
    memset(&saida, 0, sizeof(saida));
    f = fopen(bom, "rb");
    rc = h26x_put_single_frame(f, fl->Frames[0], &fl->Metadata, &saida);
    fclose(f);
    tam_certo = saida.Size;
    if (rc != 0 || !saida.Data || tam_certo <= 0) { mframe_list_release(&fl); T_ASSERT(r, 0, "a leitura do quadro do arquivo bom falhou (codigo %d)", rc); }

    // 2) a mesma leitura contra um arquivo onde a amostra nao esta: tem de falhar...
    f = fopen(curto, "rb");
    rc = h26x_put_single_frame(f, fl->Frames[0], &fl->Metadata, &saida);
    fclose(f);
    // ...e o buffer continua sendo do chamador: nem liberado por baixo, nem trocado. A prova de
    // que foi liberado: o pool entrega o MESMO endereco ao proximo pedido do mesmo tamanho.
    sonda = saida.Data ? memop_alloc_raw((uint64)saida.Max + 1) : 0;
    liberou = sonda && sonda == (void*)saida.Data;
    if (sonda && !liberou) memop_free_raw(sonda);
    if (rc == 0 || !saida.Data || liberou)
    {
        if (saida.Data) memop_free_raw(saida.Data);     // se foi liberado, a sonda e o mesmo bloco: sai uma vez so
        mframe_list_release(&fl);
        T_ASSERT(r, rc != 0, "ler um quadro que nao esta no arquivo devolveu sucesso");
        T_ASSERT(r, !liberou, "a leitura que falhou liberou o buffer do chamador e deixou o ponteiro apontando para ele: o pool entregou o mesmo endereco ao pedido seguinte");
        T_ASSERT(r, 0, "a leitura que falhou deixou o buffer do chamador sem ponteiro");
    }

    // 3) e a leitura boa seguinte funciona no mesmo buffer
    f = fopen(bom, "rb");
    rc2 = h26x_put_single_frame(f, fl->Frames[0], &fl->Metadata, &saida);
    fclose(f);
    rc = saida.Size;
    memop_free_raw(saida.Data);
    mframe_list_release(&fl);
    T_ASSERT(r, rc2 == 0 && rc == tam_certo, "depois de uma leitura que falhou, a leitura boa deu codigo %d e %d bytes (esperados %d)", rc2, rc, tam_certo);

#ifndef _WIN32
    // 4) a fonte inteira: o arquivo e cortado por baixo depois de aberto. (No Windows quem
    // abriu para leitura impede o corte por outro, entao esta parte so roda no Linux.)
    {
        MediaSource* src = source_file_open(bom); GwPacket pk; int lidos = 0, rr;
        T_ASSERT(r, src != 0, "o arquivo bom nao abriu como fonte");
        while (lidos < 2 && (rr = src->Read(src, &pk)) == 1) lidos++;
        if (truncate(bom, 2000) != 0) { src->Close(src); T_ASSERT(r, 0, "nao foi possivel cortar o arquivo aberto"); }
        while ((rr = src->Read(src, &pk)) == 1) lidos++;
        src->Close(src);
        T_ASSERT(r, rr < 0, "a fonte perdeu o arquivo no meio e terminou como fim normal, com %d pacotes", lidos);
    }
#endif
}
