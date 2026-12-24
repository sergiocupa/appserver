//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Ver health_monitor.h para o contrato. Aqui ficam as decisoes de medicao.

#include "health_monitor.h"
#include "memory_pool.h"
#include "thread_handler.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>

#ifdef _WIN32
  #include <windows.h>
  #include <psapi.h>
  #include <pdh.h>
  #include <pdhmsg.h>
  #include <share.h>   // _SH_DENYNO para ler o log que o mem_leak_watch mantem aberto
  #include "mem_leak_watch.h"
  #pragma comment(lib, "psapi.lib")
  // pdh.dll NAO e linkada: e carregada por LoadLibrary quando o monitor inicializa (ver
  // pdh_load). Com o import estatico ela era mapeada no processo assim que ele subia,
  // mesmo com o monitor desligado; o /DELAYLOAD por pragma nao funciona aqui porque este
  // modulo vira biblioteca ESTATICA e a diretiva nao chega ao link do executavel.
#else
  #include <unistd.h>
#endif

static xmutex_t g_lock;
static int      g_ready = 0;

/* ---- estado para os deltas de CPU ---- */
#ifdef _WIN32
static ULONGLONG g_prev_proc;   /* kernel+user do processo, em unidades de 100ns */
static ULONGLONG g_prev_wall;   /* relogio de parede, mesma unidade */
#else
static unsigned long long g_prev_proc_ticks;
static unsigned long long g_prev_wall_ticks;
#endif
static int g_cores = 1;

/* ---- janela do alarme de vazamento ----
 *
 * Amostras de blocos vivos com o instante de cada uma. A conta compara o PISO (minimo) da
 * metade mais nova com o da metade mais velha: subir de piso e memoria que entrou e nao
 * voltou. Comparar medias ou a inclinacao acusaria qualquer job de conversao, que sobe e
 * desce de propósito.
 *
 * A amostragem acontece a cada chamada de health_monitor_sample, ou seja, no ritmo de quem
 * consulta /api/health -- 1 Hz com o painel aberto. Com o painel fechado ninguem amostra e
 * a janela envelhece; por isso ela guarda o INSTANTE de cada amostra e descarta o que
 * passou do tempo, em vez de contar posicoes. */
#define LEAK_WINDOW_SEC   120     /* janela inteira: duas metades de 60 s */
#define LEAK_MAX_SAMPLES 512
#define LEAK_FLOOR_WATCH  200   /* piso subindo mais que isto por minuto -> observar */
#define LEAK_FLOOR_ALARM   1000   /* ... e mais que isto -> alarme */

typedef struct { int64 live_blocks; int64 t_ms; } LeakSample;

static LeakSample g_leak[LEAK_MAX_SAMPLES];
static int         g_leak_n;      /* quantas validas, em ordem de chegada */
static int         g_leak_start;    /* indice da mais antiga (buffer circular) */

/* ---- estado do PDH (GPU) ---- */
#ifdef _WIN32
static PDH_HQUERY   g_pdh;
static PDH_HCOUNTER g_pdh_util;
static PDH_HCOUNTER g_pdh_mem;
static int          g_pdh_ok;
#endif


/* ============================================================================
 *  CPU
 * ========================================================================== */
#ifdef _WIN32
static ULONGLONG ft_to_u64(const FILETIME* ft)
{
    ULARGE_INTEGER u; u.LowPart = ft->dwLowDateTime; u.HighPart = ft->dwHighDateTime;
    return u.QuadPart;
}

static double cpu_percent_win(void)
{
    FILETIME cr, ex, kt, ut, now;
    if (!GetProcessTimes(GetCurrentProcess(), &cr, &ex, &kt, &ut)) return 0.0;
    GetSystemTimeAsFileTime(&now);

    ULONGLONG proc = ft_to_u64(&kt) + ft_to_u64(&ut);
    ULONGLONG wall = ft_to_u64(&now);

    double pct = 0.0;
    if (g_prev_wall != 0 && wall > g_prev_wall)
    {
        /* As duas grandezas estao na MESMA unidade (100ns), entao a razao ja e a fracao
         * de um nucleo. Dividir por g_cores leva para "porcentagem da maquina", que e o
         * que um painel de saude precisa mostrar. */
        double dproc = (double)(proc - g_prev_proc);
        double dwall = (double)(wall - g_prev_wall);
        pct = (dproc / dwall) * 100.0 / (double)g_cores;
    }
    g_prev_proc = proc;
    g_prev_wall = wall;

    if (pct < 0.0)   pct = 0.0;
    if (pct > 100.0) pct = 100.0;
    return pct;
}
#else
static double cpu_percent_posix(void)
{
    /* utime+stime estao em clock ticks em /proc/self/stat (campos 14 e 15). */
    FILE* f = fopen("/proc/self/stat", "r");
    if (!f) return 0.0;

    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return 0.0;
    buf[n] = 0;

    /* O campo 2 (comm) vem entre parenteses e pode conter espacos: comeca depois do
     * ULTIMO ')'. Ignorar isso e o erro classico de quem faz sscanf direto aqui. */
    char* p = strrchr(buf, ')');
    if (!p) return 0.0;
    p++;

    unsigned long long utime = 0, stime = 0;
    int field_index = 2;                       /* ja passamos por pid e comm */
    while (*p)
    {
        while (*p == ' ') p++;
        if (!*p) break;
        field_index++;
        if (field_index == 14) utime = strtoull(p, &p, 10);
        else if (field_index == 15) { stime = strtoull(p, &p, 10); break; }
        else while (*p && *p != ' ') p++;
    }

    long hz = sysconf(_SC_CLK_TCK);
    if (hz <= 0) hz = 100;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    unsigned long long wall = (unsigned long long)ts.tv_sec * (unsigned long long)hz
                            + (unsigned long long)ts.tv_nsec * (unsigned long long)hz / 1000000000ULL;
    unsigned long long proc = utime + stime;

    double pct = 0.0;
    if (g_prev_wall_ticks != 0 && wall > g_prev_wall_ticks)
    {
        double dproc = (double)(proc - g_prev_proc_ticks);
        double dwall = (double)(wall - g_prev_wall_ticks);
        pct = (dproc / dwall) * 100.0 / (double)g_cores;
    }
    g_prev_proc_ticks = proc;
    g_prev_wall_ticks = wall;

    if (pct < 0.0)   pct = 0.0;
    if (pct > 100.0) pct = 100.0;
    return pct;
}
#endif


/* ============================================================================
 *  Memoria do processo
 * ========================================================================== */
static void process_memory(uint64* rss, uint64* virt)
{
    *rss = 0; *virt = 0;
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc)))
    {
        *rss  = (uint64)pmc.WorkingSetSize;
        *virt = (uint64)pmc.PrivateUsage;
    }
#else
    FILE* f = fopen("/proc/self/statm", "r");
    if (f)
    {
        unsigned long long total = 0, resident = 0;
        if (fscanf(f, "%llu %llu", &total, &resident) == 2)
        {
            long pg = sysconf(_SC_PAGESIZE);
            if (pg <= 0) pg = 4096;
            *virt = (uint64)total    * (uint64)pg;
            *rss  = (uint64)resident * (uint64)pg;
        }
        fclose(f);
    }
#endif
}


/* ============================================================================
 *  GPU (so Windows, via PDH)
 * ==========================================================================
 *  MAXIMO entre tipos de engine, nao soma.
 *
 *  O contador vem por INSTANCIA, e cada instancia e um par (processo, engine):
 *      pid_1234_luid_0x...._phys_0_eng_0_engtype_3D
 *  Um mesmo processo aparece em 3D, Copy, VideoDecode, VideoEncode... Somar tudo passa
 *  facil de 100%, porque as engines trabalham em paralelo. O Gerenciador de Tarefas
 *  resolve somando DENTRO de cada tipo e mostrando o maior entre os tipos; e a mesma
 *  conta feita aqui.
 *
 *  Filtramos pelo NOSSO pid, para ficar coerente com CPU e memoria, que sao do processo.
 *  Se a GPU estiver ocupada por outro programa, este painel mostra 0 -- e correto: ele
 *  responde pela saude deste servidor.
 *
 *  As engines de video ganham um campo proprio porque e o que o codec_hw usa (encode por
 *  hardware via Media Foundation).
 */
#ifdef _WIN32

/* ---- pdh.dll sob demanda ----------------------------------------------------------- */
typedef PDH_STATUS (WINAPI *PfnOpenQueryA)(LPCSTR, DWORD_PTR, PDH_HQUERY*);
typedef PDH_STATUS (WINAPI *PfnAddCounterA)(PDH_HQUERY, LPCSTR, DWORD_PTR, PDH_HCOUNTER*);
typedef PDH_STATUS (WINAPI *PfnCollectQueryData)(PDH_HQUERY);
typedef PDH_STATUS (WINAPI *PfnGetFormattedCounterArrayA)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD, PPDH_FMT_COUNTERVALUE_ITEM_A);
typedef PDH_STATUS (WINAPI *PfnCloseQuery)(PDH_HQUERY);

static HMODULE                      g_pdh_dll;
static PfnOpenQueryA                pPdhOpenQueryA;
static PfnAddCounterA               pPdhAddCounterA;
static PfnCollectQueryData          pPdhCollectQueryData;
static PfnGetFormattedCounterArrayA pPdhGetFormattedCounterArrayA;
static PfnCloseQuery                pPdhCloseQuery;

static int pdh_load(void)
{
    if (g_pdh_dll) return 1;
    // So do diretorio de sistema: nada de achar uma pdh.dll plantada ao lado do executavel.
    HMODULE h = LoadLibraryExA("pdh.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) return 0;
    pPdhOpenQueryA                = (PfnOpenQueryA)               GetProcAddress(h, "PdhOpenQueryA");
    pPdhAddCounterA               = (PfnAddCounterA)              GetProcAddress(h, "PdhAddCounterA");
    pPdhCollectQueryData          = (PfnCollectQueryData)         GetProcAddress(h, "PdhCollectQueryData");
    pPdhGetFormattedCounterArrayA = (PfnGetFormattedCounterArrayA)GetProcAddress(h, "PdhGetFormattedCounterArrayA");
    pPdhCloseQuery                = (PfnCloseQuery)               GetProcAddress(h, "PdhCloseQuery");
    if (!pPdhOpenQueryA || !pPdhAddCounterA || !pPdhCollectQueryData ||
        !pPdhGetFormattedCounterArrayA || !pPdhCloseQuery)
    {
        FreeLibrary(h);
        return 0;
    }
    g_pdh_dll = h;
    return 1;
}

static void pdh_unload(void)
{
    if (g_pdh_dll) { FreeLibrary(g_pdh_dll); g_pdh_dll = NULL; }
}

#define GPU_MAX_TYPES 16

typedef struct { char name[32]; double sum; } EngineType;

static int engtype_of_instance(const char* inst, char* out, int out_size)
{
    const char* m = strstr(inst, "engtype_");
    if (!m) return 0;
    m += 8;
    int i = 0;
    while (m[i] && i < out_size - 1) { out[i] = m[i]; i++; }
    out[i] = 0;
    return i > 0;
}

static int instance_is_ours(const char* inst, DWORD pid)
{
    char target[32];
    snprintf(target, sizeof(target), "pid_%lu_", (unsigned long)pid);
    return strncmp(inst, target, strlen(target)) == 0;
}

static void gpu_sample_win(HealthSample* out)
{
    out->GpuAvailable = 0;
    if (!g_pdh_ok) return;

    if (pPdhCollectQueryData(g_pdh) != ERROR_SUCCESS) return;

    DWORD pid = GetCurrentProcessId();
    out->GpuAvailable = 1;

    /* ---- utilizacao ---- */
    {
        DWORD data_size = 0, count = 0;
        PDH_STATUS st = pPdhGetFormattedCounterArrayA(g_pdh_util, PDH_FMT_DOUBLE, &data_size, &count, NULL);
        if (st == PDH_MORE_DATA && data_size > 0)
        {
            PDH_FMT_COUNTERVALUE_ITEM_A* items = (PDH_FMT_COUNTERVALUE_ITEM_A*)memop_alloc_raw(data_size);
            if (items)
            {
                if (pPdhGetFormattedCounterArrayA(g_pdh_util, PDH_FMT_DOUBLE, &data_size, &count, items) == ERROR_SUCCESS)
                {
                    EngineType types[GPU_MAX_TYPES];
                    int nt = 0;
                    double video = 0.0;

                    for (DWORD i = 0; i < count; i++)
                    {
                        const char* inst = items[i].szName;
                        if (!inst || !instance_is_ours(inst, pid)) continue;

                        char et[32];
                        if (!engtype_of_instance(inst, et, sizeof(et))) continue;

                        double v = items[i].FmtValue.doubleValue;
                        if (v < 0.0) v = 0.0;

                        if (strstr(et, "Video")) video += v;

                        int found = -1;
                        for (int k = 0; k < nt; k++) if (strcmp(types[k].name, et) == 0) { found = k; break; }
                        if (found < 0 && nt < GPU_MAX_TYPES)
                        {
                            found = nt++;
                            snprintf(types[found].name, sizeof(types[found].name), "%s", et);
                            types[found].sum = 0.0;
                        }
                        if (found >= 0) types[found].sum += v;
                    }

                    double largest = 0.0;
                    for (int k = 0; k < nt; k++) if (types[k].sum > largest) largest = types[k].sum;

                    out->GpuPercent       = largest > 100.0 ? 100.0 : largest;
                    out->GpuEncodePercent = video > 100.0 ? 100.0 : video;
                }
                memop_free_raw(items);
            }
        }
    }

    /* ---- memoria dedicada ---- */
    {
        DWORD data_size = 0, count = 0;
        PDH_STATUS st = pPdhGetFormattedCounterArrayA(g_pdh_mem, PDH_FMT_LARGE, &data_size, &count, NULL);
        if (st == PDH_MORE_DATA && data_size > 0)
        {
            PDH_FMT_COUNTERVALUE_ITEM_A* items = (PDH_FMT_COUNTERVALUE_ITEM_A*)memop_alloc_raw(data_size);
            if (items)
            {
                if (pPdhGetFormattedCounterArrayA(g_pdh_mem, PDH_FMT_LARGE, &data_size, &count, items) == ERROR_SUCCESS)
                {
                    uint64 sum = 0;
                    for (DWORD i = 0; i < count; i++)
                    {
                        const char* inst = items[i].szName;
                        if (!inst || !instance_is_ours(inst, pid)) continue;
                        LONGLONG v = items[i].FmtValue.largeValue;
                        if (v > 0) sum += (uint64)v;
                    }
                    out->GpuMemoryBytes = sum;
                }
                memop_free_raw(items);
            }
        }
    }
}

static void gpu_init_win(void)
{
    g_pdh_ok = 0;
    if (!pdh_load()) return;   /* sem pdh.dll: GPU fica "n/d" */
    if (pPdhOpenQueryA(NULL, 0, &g_pdh) != ERROR_SUCCESS) return;

    /* Os contadores de GPU so existem a partir do Windows 10 1709. Em versao mais antiga
     * o AddCounter falha e o painel simplesmente mostra "n/d" -- nao e erro. */
    if (pPdhAddCounterA(g_pdh, "\\GPU Engine(*)\\Utilization Percentage", 0, &g_pdh_util) != ERROR_SUCCESS)
    {
        pPdhCloseQuery(g_pdh); g_pdh = NULL; return;
    }
    if (pPdhAddCounterA(g_pdh, "\\GPU Process Memory(*)\\Dedicated Usage", 0, &g_pdh_mem) != ERROR_SUCCESS)
    {
        g_pdh_mem = NULL;   /* utilizacao sozinha ja serve */
    }

    /* Contador de taxa precisa de DUAS coletas para ter valor. Esta e a primeira. */
    pPdhCollectQueryData(g_pdh);
    g_pdh_ok = 1;
}
#endif /* _WIN32 */


/* ============================================================================
 *  Alarme de vazamento (barato: so contadores, nada de suspender thread)
 * ========================================================================== */
static int64 now_ms(void)
{
#ifdef _WIN32
    return (int64)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64)ts.tv_sec * 1000 + (int64)ts.tv_nsec / 1000000;
#endif
}

static void leak_record(int64 live_blocks, HealthSample* out)
{
    int64 t = now_ms();

    /* entra a nova amostra */
    if (g_leak_n < LEAK_MAX_SAMPLES)
    {
        int pos = (g_leak_start + g_leak_n) % LEAK_MAX_SAMPLES;
        g_leak[pos].live_blocks = live_blocks; g_leak[pos].t_ms = t;
        g_leak_n++;
    }
    else
    {
        g_leak[g_leak_start].live_blocks = live_blocks; g_leak[g_leak_start].t_ms = t;
        g_leak_start = (g_leak_start + 1) % LEAK_MAX_SAMPLES;
    }

    /* sai o que passou da janela */
    while (g_leak_n > 0)
    {
        LeakSample* oldest = &g_leak[g_leak_start];
        if (t - oldest->t_ms <= (int64)LEAK_WINDOW_SEC * 1000) break;
        g_leak_start = (g_leak_start + 1) % LEAK_MAX_SAMPLES;
        g_leak_n--;
    }

    if (g_leak_n < 2) return;

    int64 t_start = g_leak[g_leak_start].t_ms;
    int64 span  = t - t_start;
    out->LeakWindowSec = (int)(span / 1000);

    /* Só vale a pena decidir com a janela razoavelmente cheia. Antes disso o piso da
     * metade velha ainda e o proprio inicio do processo, e qualquer aquecimento normal
     * passaria por vazamento. */
    if (span < (int64)LEAK_WINDOW_SEC * 1000 / 2) return;

    int64 middle = t_start + span / 2;
    int64 old_floor = 0, new_floor = 0;
    int   has_old = 0, has_new = 0;

    for (int i = 0; i < g_leak_n; i++)
    {
        LeakSample* a = &g_leak[(g_leak_start + i) % LEAK_MAX_SAMPLES];
        if (a->t_ms <= middle)
        {
            if (!has_old || a->live_blocks < old_floor) { old_floor = a->live_blocks; has_old = 1; }
        }
        else
        {
            if (!has_new || a->live_blocks < new_floor) { new_floor = a->live_blocks; has_new = 1; }
        }
    }
    if (!has_old || !has_new) return;

    int64 delta = new_floor - old_floor;
    double minutes = (double)span / 2.0 / 60000.0;   /* cada metade */
    if (minutes <= 0.0) return;

    out->LeakFloorDelta  = delta;
    out->LeakFloorPerMin = (int64)((double)delta / minutes);

    if (out->LeakFloorPerMin >= LEAK_FLOOR_ALARM)        out->LeakLevel = 2;
    else if (out->LeakFloorPerMin >= LEAK_FLOOR_WATCH) out->LeakLevel = 1;
    else                                                 out->LeakLevel = 0;
}


/* ============================================================================
 *  API
 * ========================================================================== */
void health_monitor_init(void)
{
    if (g_ready) return;

    thread_mutex_init_inline(&g_lock);

#ifdef _WIN32
    {
        SYSTEM_INFO si; GetSystemInfo(&si);
        g_cores = si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
    }
    g_prev_proc = 0; g_prev_wall = 0;
    gpu_init_win();
    cpu_percent_win();     /* amostra de referencia: a proxima ja tem delta */
#else
    {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        g_cores = n > 0 ? (int)n : 1;
    }
    g_prev_proc_ticks = 0; g_prev_wall_ticks = 0;
    cpu_percent_posix();
#endif

    g_ready = 1;
}

void health_monitor_shutdown(void)
{
    if (!g_ready) return;
#ifdef _WIN32
    if (g_pdh) { pPdhCloseQuery(g_pdh); g_pdh = NULL; }
    pdh_unload();
    g_pdh_ok = 0;
#endif
    thread_mutex_destroy_inline(&g_lock);
    g_ready = 0;
}

boolean health_monitor_sample(HealthSample* out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));

    if (!g_ready) health_monitor_init();

    thread_mutex_lock_inline(&g_lock);

    out->CpuCores = g_cores;
#ifdef _WIN32
    out->CpuPercent = cpu_percent_win();
    gpu_sample_win(out);
    out->LeakWatchAvailable = 1;
#else
    out->CpuPercent = cpu_percent_posix();
    out->GpuAvailable = 0;          /* sem fonte generica no Linux; ver o header */
    out->LeakWatchAvailable = 0;    /* mem_leak_watch ainda e so Windows */
#endif

    process_memory(&out->RssBytes, &out->VirtualBytes);

    {
        MemPoolStats s;
        memop_get_stats(&s);
        out->PoolAllocCount    = s.alloc_count;
        out->PoolFreeCount     = s.free_count;
        out->PoolLiveBlocks    = (int64)s.alloc_count - (int64)s.free_count;
        out->PoolReservedBytes = s.os_reserved_bytes;
        out->PoolCachedChunks  = s.cached_chunks;
        out->PoolPurgeCount    = s.purge_count;
        out->PoolLanesCreated   = s.lanes_created;
        out->PoolLanesDestroyed = s.lanes_destroyed;
        out->PoolRemoteFrees    = s.remote_frees;

        leak_record(out->PoolLiveBlocks, out);
    }

    thread_mutex_unlock_inline(&g_lock);
    return true;
}

/* Caminho do mem_leak_watch.log.
 *
 * O xplatbase grava AO LADO DO EXECUTAVEL (mlw_default_log_path monta a partir do
 * GetModuleFileName), nao no diretorio de trabalho. Abrir "mem_leak_watch.log" pelo
 * caminho relativo achava nada quando o processo roda com o cwd em outro lugar -- que e
 * justamente o caso do appservertester, cujo cwd e test/appservertester enquanto o exe
 * esta em x64/Debug. O painel entao dizia "a varredura nao produziu log" com a varredura
 * tendo funcionado e escrito 166 linhas. */
static int leak_log_path(char* out, int out_size)
{
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)out_size);
    if (n == 0 || n >= (DWORD)out_size) return 0;
    char* slash = strrchr(out, '\\');
    if (!slash) return 0;
    slash[1] = 0;
    if ((int)strlen(out) + 20 >= out_size) return 0;
    snprintf(out + strlen(out), (size_t)out_size - strlen(out), "%s", "mem_leak_watch.log");
    return 1;
#else
    (void)out; (void)out_size;
    return 0;
#endif
}

int health_monitor_leak_scan(char* out, int out_size)
{
    if (!out || out_size <= 1) return 0;
    out[0] = 0;

#ifdef _WIN32
    mem_leak_watch_scan_now();

    /* O mem_leak_watch so escreve em arquivo; nao ha API para ler o ultimo resultado.
     * Entao lemos o FIM do log, que e onde a varredura recem-disparada acabou de cair. */
    {
        char  path[MAX_PATH * 2];
        FILE* f;
        long  data_size, wanted, from_pos;
        size_t n_read;

        if (!leak_log_path(path, (int)sizeof(path))) return 0;

        /* _fsopen com _SH_DENYNO, e nao fopen_s: no MSVC o fopen_s abre em modo EXCLUSIVO,
         * e o mem_leak_watch mantem o proprio log aberto para append o tempo todo. O fonte
         * do xplatbase ja alerta para essa mesma pegadinha. */
        f = _fsopen(path, "rb", _SH_DENYNO);
        if (!f) return 0;

        fseek(f, 0, SEEK_END);
        data_size   = ftell(f);
        wanted  = out_size - 1;
        from_pos = data_size > wanted ? data_size - wanted : 0;
        fseek(f, from_pos, SEEK_SET);

        n_read = fread(out, 1, (size_t)(data_size - from_pos), f);
        fclose(f);
        out[n_read] = 0;

        /* Cortar pelo tamanho deixa a primeira linha pela metade. Descarta ela, senao o
         * painel abre com meia pilha de chamada, sem comeco. */
        if (from_pos > 0)
        {
            char* q = strchr(out, '\n');
            if (q && *(q + 1))
            {
                size_t remaining = n_read - (size_t)(q + 1 - out);
                memmove(out, q + 1, remaining);
                out[remaining] = 0;
                n_read = remaining;
            }
        }
        return (int)n_read;
    }
#else
    (void)out_size;
    return 0;
#endif
}

boolean health_monitor_verify_leak(MemLeakReport* out_report, MemLeakItem* out_items, int max_items)
{
    return mem_leak_verify_scan_now(out_report, out_items, max_items);
}

