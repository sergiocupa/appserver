//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Rota de saude EMBUTIDA na biblioteca: qualquer aplicacao que chame appserver_create
//  ganha /<prefixo>/health sem registrar nada. Fica aqui, e nao no appservertester,
//  porque saude e do SERVIDOR -- e a camada mais alta que conhece o processo inteiro.
//
//      GET  /api/health             amostra unica, JSON. A UI consulta em intervalo.
//      GET  /api/health/log[/warn] the last lines of the server log (appserver_log.h), at or above
//                                   the level (default info), with the counts per level.
//      POST /api/health/leak-scan   dispara a varredura de alcancabilidade e devolve
//                                   o fim do mem_leak_watch.log.
//
//  Por que consulta periodica e nao SSE: o painel quer UM numero a cada segundo, nao um
//  fluxo de eventos. SSE nesta casa e para job longo com progresso (ver video_controller);
//  usar aqui seria segurar uma conexao por aba aberta para transmitir um snapshot.
//
//  AVISO 1 -- leak-scan NAO roda com xplatbase duplicado no processo (app_memory_instances > 1).
//  Medido: num processo limpo a varredura volta em ~0,4 s e o servidor segue atendendo,
//  inclusive com consultas concorrentes. Com duas copias ela TRAVOU o servidor (sem resposta em
//  20 s): suspende as threads registradas numa copia enquanto le o pool da outra.
//
//  AVISO 2: a rota nao tem autenticacao. Por isso, por padrao, so atende a propria maquina
//  (ver origin_allowed); Config.HealthAllowRemote (ou APPSERVER_HEALTH_ALLOW_REMOTE=1) libera o acesso remoto. Ela expoe contadores internos do processo
//  (memoria, CPU, caminho do log de vazamento). Antes de expor este servidor fora de uma
//  rede de confianca, ela precisa entrar no mesmo controle das demais rotas de api.

#include "appserver_memory.h"
#include "../include/appserver.h"
#include "server_type.h"
#include "utils/health_monitor.h"
#include "appserver_log.h"

#include <stdio.h>
#include "memory_pool.h"
#include "xplatbase.h"
#include "thread_handler.h"
#include <stdlib.h>
#include <string.h>

/* O fim do log basta para ver a varredura que acabou de rodar; o arquivo inteiro pode
 * ter megabytes de historico e nao cabe numa resposta de painel. */
#define LEAK_TAIL_BYTES 8192


static void route_at(Message* message, int idx, char* out, int out_size)
{
    if (out_size > 0) out[0] = 0;
    if (idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    int n = (int)(s->Length < out_size - 1 ? s->Length : out_size - 1);
    memcpy(out, s->Content, n);
    out[n] = 0;
}

static int index_of(Message* message, const char* target)
{
    int target_len = (int)strlen(target);
    for (int i = 0; i < message->Route.Count; i++)
    {
        StringX* s = (StringX*)message->Route.Items[i];
        if (s->Length == target_len && memcmp(s->Content, target, target_len) == 0) return i;
    }
    return -1;
}

/* Escapa o que vai dentro de uma string JSON. O log de vazamento tem barras invertidas
 * (caminhos) e quebras de linha: jogar cru no JSON produziria resposta invalida. */
static int json_escape(const char* src, int src_len, char* dst, int dst_size)
{
    int o = 0;
    for (int i = 0; i < src_len && o < dst_size - 7; i++)
    {
        unsigned char c = (unsigned char)src[i];
        switch (c)
        {
            case '"':  dst[o++] = '\\'; dst[o++] = '"';  break;
            case '\\': dst[o++] = '\\'; dst[o++] = '\\'; break;
            case '\n': dst[o++] = '\\'; dst[o++] = 'n';  break;
            case '\r': dst[o++] = '\\'; dst[o++] = 'r';  break;
            case '\t': dst[o++] = '\\'; dst[o++] = 't';  break;
            default:
                if (c < 0x20) { o += snprintf(dst + o, (size_t)(dst_size - o), "\\u%04x", c); }
                else dst[o++] = (char)c;
        }
    }
    dst[o] = 0;
    return o;
}

static void respond_json(Message* message, int status, const char* json, int len)
{
    message->Response = message_response_create_content(status, APPLICATION_JSON, (char*)json, len);
}


// A rota expoe contadores internos do processo e dispara uma varredura que suspende
// threads: nao e para qualquer um na rede. Por padrao so atende quem esta na PROPRIA
// maquina (127.x). Para liberar acesso remoto (painel aberto de outra maquina numa rede de
// confianca): APPSERVER_HEALTH_ALLOW_REMOTE=1.
static int origin_allowed(Message* message)
{
    // HealthAllowRemote: appserver_config_default le APPSERVER_HEALTH_ALLOW_REMOTE.
    if (message && message->Client && message->Client->Server && message->Client->Server->Config.HealthAllowRemote) return 1;

    const StringX* r = (message && message->Client) ? &message->Client->RemoteHost : 0;
    if (!r || !r->Content) return 0;
    return strncmp(r->Content, "127.", 4) == 0;
}

static struct { int ready; xmutex_t lock; char name[24]; AppHealthPart fn; void* user; } g_part;

void appserver_health_part(const char* name, AppHealthPart fn, void* user)
{
    if (!g_part.ready) { thread_mutex_init_inline(&g_part.lock); g_part.ready = 1; }      /* before the server starts */
    thread_mutex_lock_inline(&g_part.lock);
    snprintf(g_part.name, sizeof g_part.name, "%s", name ? name : "");
    g_part.fn = fn;
    g_part.user = user;
    thread_mutex_unlock_inline(&g_part.lock);
}

/* ,"name":value -- or nothing */
static int part_json(char* out, int cap)
{
    if (!g_part.ready) return 0;
    int n = 0;
    thread_mutex_lock_inline(&g_part.lock);
    if (g_part.fn)
    {
        int head = snprintf(out, (size_t)cap, ",\"%s\":", g_part.name);
        int k = g_part.fn(g_part.user, out + head, (size_t)(cap - head));
        n = k > 0 && k < cap - head ? head + k : 0;
    }
    thread_mutex_unlock_inline(&g_part.lock);
    out[n] = 0;
    return n;
}

int appserver_health_allowed(Message* message)
{
    if (origin_allowed(message)) return 1;
    const char* e = "{\"error\":\"the health route only answers the local machine\"}";
    respond_json(message, HTTP_STATUS_FORBIDDEN, e, (int)strlen(e));
    return 0;
}

Element* appserver_health_route(Message* message)
{
    if (!appserver_health_allowed(message)) return 0;

    int base = index_of(message, "health");
    if (base < 0)
    {
        const char* e = "{\"error\":\"invalid route\"}";
        respond_json(message, HTTP_STATUS_BAD_REQUEST, e, (int)strlen(e));
        return 0;
    }

    char action_name[40];
    route_at(message, base + 1, action_name, sizeof(action_name));

    /* ---- test hooks (APPSERVER_TEST_HOOKS=1 only): faults and a provoked leak ---- */
    if (app_test_hooks() && (strcmp(action_name, "fault") == 0 || strcmp(action_name, "leak-test") == 0))
    {
        char a[40], b[16];
        route_at(message, base + 2, a, sizeof(a));
        route_at(message, base + 3, b, sizeof(b));
        if (strcmp(action_name, "fault") == 0) app_fault_set(a, b && b[0] ? atoi(b) : 10);
        else
        {
            /* blocks allocated and forgotten on purpose: inside a session, then a warning in it; "session":
             * without the warning; "plain": without the session either, as a route that says nothing */
            int n = atoi(a) > 0 ? atoi(a) : 60000;
            int plain = strcmp(b, "plain") == 0, session = strcmp(b, "session") == 0;
            if (!plain) app_log_session_begin("test", "leak-test");
            for (int i = 0; i < n; i++) { volatile char* p = (char*)memop_alloc_raw(256); if (p) p[0] = 1; }
            if (session) app_log_session_end("test", "leak-test", NULL);
            else if (!plain) app_log(APPLOG_WARN, "test", "leak-test", NULL, "%d blocks of 256 bytes were left allocated on purpose", n);
        }
        const char* ok = "{\"ok\":true}";
        respond_json(message, HTTP_STATUS_OK, ok, (int)strlen(ok));
        return 0;
    }

    /* ---- the server log (appserver_log.h): GET /api/health/log[/debug|info|warn|error] ---- */
    if (strcmp(action_name, "log") == 0)
    {
        char lv[16];
        route_at(message, base + 2, lv, sizeof(lv));
        AppLogLevel min = !strcmp(lv, "debug") ? APPLOG_DEBUG : !strcmp(lv, "warn") ? APPLOG_WARN : !strcmp(lv, "error") ? APPLOG_ERROR : APPLOG_INFO;
        enum { LOG_JSON_MAX = 512 * 1024 };
        char* json = (char*)memop_alloc_raw(LOG_JSON_MAX);
        if (!json)
        {
            const char* e = "{\"error\":\"out of memory\"}";
            respond_json(message, HTTP_STATUS_INTERNAL_ERROR, e, (int)strlen(e));
            return 0;
        }
        uint64_t per[4] = { 0 }, scans = 0;
        app_log_counters(per, &scans);
        char path_esc[2100];
        json_escape(app_log_path(), (int)strlen(app_log_path()), path_esc, sizeof(path_esc));
        int o = snprintf(json, LOG_JSON_MAX, "{\"file\":\"%s\",\"counts\":{\"debug\":%llu,\"info\":%llu,\"warn\":%llu,\"error\":%llu},\"scans\":%llu,\"lines\":",
                         path_esc, (unsigned long long)per[0], (unsigned long long)per[1], (unsigned long long)per[2], (unsigned long long)per[3],
                         (unsigned long long)scans);
        o += app_log_tail_json(min, 300, json + o, (size_t)(LOG_JSON_MAX - o - 2));
        json[o++] = '}';
        json[o] = 0;
        respond_json(message, HTTP_STATUS_OK, json, o);
        memop_free_raw(json);
        return 0;
    }

    /* ---- varredura de vazamento, sob demanda ---- */
    if (strcmp(action_name, "leak-scan") == 0)
    {
        if (app_memory_instances(0, 0) > 1)
        {
            const char* e = "{\"ran\":false,\"clean\":false,\"summary\":\"not scanned: this process has more than one xplatbase instance (see instances in /api/health)\",\"bytes\":0,\"log\":\"\"}";
            respond_json(message, HTTP_STATUS_OK, e, (int)strlen(e));
            return 0;
        }
        // Alocados POR REQUISICAO. Eram 'static': duas varreduras simultaneas escreviam no
        // mesmo buffer e uma devolvia o texto da outra (ou texto pela metade).
        enum { ESC_MAX = LEAK_TAIL_BYTES * 6 + 8, JSON_MAX = LEAK_TAIL_BYTES * 6 + 256 };
        char* log  = (char*)memop_alloc_raw(LEAK_TAIL_BYTES);
        char* esc  = (char*)memop_alloc_raw(ESC_MAX);
        char* json = (char*)memop_alloc_raw(JSON_MAX);
        if (!log || !esc || !json)
        {
            if (log) memop_free_raw(log);
            if (esc) memop_free_raw(esc);
            if (json) memop_free_raw(json);
            const char* e = "{\"error\":\"out of memory\"}";
            respond_json(message, HTTP_STATUS_INTERNAL_ERROR, e, (int)strlen(e));
            return 0;
        }

        int n = health_monitor_leak_scan(log, LEAK_TAIL_BYTES);
        json_escape(log, n, esc, ESC_MAX);

        MemLeakReport rep;
        MemLeakItem items[MEM_LEAK_MAX_ITEMS];
        mem_leak_verify_report_text(log, &rep, items, MEM_LEAK_MAX_ITEMS);

        char esc_summary[512] = { 0 };
        json_escape(rep.Summary, (int)strlen(rep.Summary), esc_summary, sizeof(esc_summary));

        int len = snprintf(json, JSON_MAX,
            "{\"ran\":%s,\"clean\":%s,\"total_candidates\":%u,\"app_candidates\":%u,"
            "\"total_bytes\":%llu,\"app_bytes\":%llu,\"internal_roots\":%u,\"summary\":\"%s\","
            "\"bytes\":%d,\"log\":\"%s\"}",
            n > 0 ? "true" : "false",
            rep.IsClean ? "true" : "false",
            rep.TotalCandidates,
            rep.AppLeakCandidates,
            (unsigned long long)rep.TotalBytes,
            (unsigned long long)rep.AppLeakBytes,
            rep.InternalRoots,
            esc_summary,
            n, esc);
        respond_json(message, HTTP_STATUS_OK, json, len);   // copia o conteudo

        memop_free_raw(log);
        memop_free_raw(esc);
        memop_free_raw(json);
        return 0;
    }

    /* ---- amostra ---- */
    {
        HealthSample h;
        char json[8192], part[2600] = "", instances[2600] = "";
        part_json(part, sizeof(part));
        if (!app_memory_instances_json(instances, sizeof(instances))) snprintf(instances, sizeof(instances), "null");

        /* the volumes of the pages (and, by default, the video library) and of the upload temporaries; -1 = unknown */
        int64 web_free = -1, web_total = -1, temp_free = -1, temp_total = -1;
        AppServerInfo* srv = message->Client ? message->Client->Server : 0;
        if (srv)
        {
            if (srv->AbsLocal.Length > 0) app_disk_space(srv->AbsLocal.Content, &web_free, &web_total);
            app_disk_space(srv->TempDir, &temp_free, &temp_total);
        }
        if (!health_monitor_sample(&h))
        {
            const char* e = "{\"error\":\"sample unavailable\"}";
            respond_json(message, HTTP_STATUS_INTERNAL_ERROR, e, (int)strlen(e));
            return 0;
        }

        int len = snprintf(json, sizeof(json),
            "{"
              "\"cpu\":{\"percent\":%.1f,\"cores\":%d},"
              "\"memory\":{"
                  "\"rssBytes\":%llu,\"virtualBytes\":%llu,"
                  "\"poolLiveBlocks\":%lld,\"poolAllocCount\":%llu,\"poolFreeCount\":%llu,"
                  "\"poolReservedBytes\":%llu,\"poolCachedChunks\":%llu,\"poolPurgeCount\":%llu,"
                  "\"poolLanesCreated\":%llu,\"poolLanesDestroyed\":%llu,\"poolRemoteFrees\":%llu"
              "},"
              "\"gpu\":{\"available\":%s,\"percent\":%.1f,\"videoPercent\":%.1f,\"memoryBytes\":%llu},"
              "\"leak\":{\"level\":%d,\"floorDelta\":%lld,\"floorPerMin\":%lld,\"windowSec\":%d},"
              "\"leakWatch\":{\"available\":%s},"
              "\"instances\":%s,"
              "\"disk\":{\"web\":{\"freeBytes\":%lld,\"totalBytes\":%lld},\"temp\":{\"freeBytes\":%lld,\"totalBytes\":%lld}}%s"
            "}",
            h.CpuPercent, h.CpuCores,
            (unsigned long long)h.RssBytes, (unsigned long long)h.VirtualBytes,
            (long long)h.PoolLiveBlocks,
            (unsigned long long)h.PoolAllocCount, (unsigned long long)h.PoolFreeCount,
            (unsigned long long)h.PoolReservedBytes, (unsigned long long)h.PoolCachedChunks,
            (unsigned long long)h.PoolPurgeCount,
            (unsigned long long)h.PoolLanesCreated, (unsigned long long)h.PoolLanesDestroyed,
            (unsigned long long)h.PoolRemoteFrees,
            h.GpuAvailable ? "true" : "false", h.GpuPercent, h.GpuEncodePercent,
            (unsigned long long)h.GpuMemoryBytes,
            h.LeakLevel, (long long)h.LeakFloorDelta, (long long)h.LeakFloorPerMin, h.LeakWindowSec,
            h.LeakWatchAvailable ? "true" : "false", instances,
            (long long)web_free, (long long)web_total, (long long)temp_free, (long long)temp_total, part);

        respond_json(message, HTTP_STATUS_OK, json, len);
        return 0;
    }
}
