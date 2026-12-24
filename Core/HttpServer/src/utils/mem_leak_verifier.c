#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Verificador de relatorio do mem_leak_watch (xplatbase) em C puro.

#include "mem_leak_verifier.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <share.h>
#include "mem_leak_watch.h"
#endif

static void copy_str(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t len = strlen(src);
    if (len >= cap) len = cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

/* Extrai o nome base de um arquivo a partir de um caminho completo */
static void extract_file_name(const char* path_text, char* out, size_t out_cap)
{
    const char* slash1 = strrchr(path_text, '/');
    const char* slash2 = strrchr(path_text, '\\');
    const char* f = path_text;
    if (slash1 && slash1 >= f) f = slash1 + 1;
    if (slash2 && slash2 >= f) f = slash2 + 1;

    size_t len = strlen(f);
    if (len >= out_cap) len = out_cap - 1;
    memcpy(out, f, len);
    out[len] = '\0';
}

/* Verifica se uma moldura pertence a arquivos internos do xplatbase */
static boolean frame_belongs_to_xplatbase(const char* func, const char* file_name)
{
    if (file_name && file_name[0])
    {
        if (strstr(file_name, "xplatbase") != NULL ||
            strstr(file_name, "memory_pool") != NULL ||
            strstr(file_name, "mem_leak_watch") != NULL ||
            strstr(file_name, "thread_handler") != NULL ||
            strstr(file_name, "thread_activity") != NULL ||
            strstr(file_name, "list_hander") != NULL ||
            strstr(file_name, "string_handler") != NULL)
        {
            return true;
        }
    }
    if (func && func[0])
    {
        if (strncmp(func, "memop_", 6) == 0 ||
            strncmp(func, "span_", 5) == 0 ||
            strncmp(func, "mlw_", 4) == 0 ||
            strncmp(func, "thread_", 7) == 0)
        {
            return true;
        }
    }
    return false;
}

/* Analisa uma moldura individual no formato "func+0x12 (caminho:linha)" */
static void parse_frame(const char* frame_str, char* out_func, size_t func_cap,
                        char* out_file, size_t file_cap, int* out_line, boolean* out_is_xplat)
{
    out_func[0] = '\0';
    out_file[0] = '\0';
    *out_line = 0;
    *out_is_xplat = false;

    while (*frame_str == ' ' || *frame_str == '\t') frame_str++;
    if (!*frame_str) return;

    /* Extrai o nome da funcao ate o '+' ou '(' ou espaco */
    const char* p = frame_str;
    while (*p && *p != '+' && *p != '(' && *p != ' ' && *p != '\t') p++;
    size_t flen = (size_t)(p - frame_str);
    if (flen >= func_cap) flen = func_cap - 1;
    memcpy(out_func, frame_str, flen);
    out_func[flen] = '\0';

    /* Procura '(' para ler caminho:linha */
    const char* open_paren = strchr(frame_str, '(');
    const char* close_paren = strrchr(frame_str, ')');
    if (open_paren && close_paren && close_paren > open_paren + 1)
    {
        char temp_path[256];
        size_t tlen = (size_t)(close_paren - (open_paren + 1));
        if (tlen >= sizeof(temp_path)) tlen = sizeof(temp_path) - 1;
        memcpy(temp_path, open_paren + 1, tlen);
        temp_path[tlen] = '\0';

        char* colon_pos = strrchr(temp_path, ':');
        if (colon_pos)
        {
            *colon_pos = '\0';
            *out_line = atoi(colon_pos + 1);
            extract_file_name(temp_path, out_file, file_cap);
        }
        else
        {
            extract_file_name(temp_path, out_file, file_cap);
        }
    }

    *out_is_xplat = frame_belongs_to_xplatbase(out_func, out_file);
}

/* Analisa a pilha completa no site procurando a primeira moldura fora do xplatbase */
static void resolve_primary_site(const char* site, char* out_func, size_t func_cap,
                                 char* out_file, size_t file_cap, int* out_line,
                                 boolean* out_is_internal_root)
{
    out_func[0] = '\0';
    out_file[0] = '\0';
    *out_line = 0;
    *out_is_internal_root = true;

    char buffer[512];
    size_t slen = strlen(site);
    if (slen >= sizeof(buffer)) slen = sizeof(buffer) - 1;
    memcpy(buffer, site, slen);
    buffer[slen] = '\0';

    char* cursor = buffer;
    char first_func[64] = { 0 };
    char first_file[64] = { 0 };
    int  first_line = 0;
    boolean had_first = false;

    while (cursor && *cursor)
    {
        char* next_due = strstr(cursor, " <- ");
        if (next_due)
        {
            *next_due = '\0';
        }

        char cur_func[64], cur_file[64];
        int cur_line = 0;
        boolean is_xplat = false;

        parse_frame(cursor, cur_func, sizeof(cur_func), cur_file, sizeof(cur_file), &cur_line, &is_xplat);

        if (!had_first && cur_func[0])
        {
            copy_str(first_func, sizeof(first_func), cur_func);
            copy_str(first_file, sizeof(first_file), cur_file);
            first_line = cur_line;
            had_first = true;
        }

        if (!is_xplat && cur_func[0])
        {
            /* Achou moldura na aplicacao! */
            copy_str(out_func, func_cap, cur_func);
            copy_str(out_file, file_cap, cur_file);
            *out_line = cur_line;
            *out_is_internal_root = false;
            return;
        }

        if (next_due) cursor = next_due + 4;
        else break;
    }

    /* Se todas as molduras forem do xplatbase, mantem a primeira e marca como raiz interna */
    copy_str(out_func, func_cap, first_func);
    copy_str(out_file, file_cap, first_file);
    *out_line = first_line;
    *out_is_internal_root = true;
}

boolean mem_leak_verify_report_text(const char* tsv_text, MemLeakReport* out_report,
                                    MemLeakItem* out_items, int max_items)
{
    if (!tsv_text || !out_report) return false;

    memset(out_report, 0, sizeof(*out_report));
    out_report->ScanExecuted = true;
    out_report->IsClean = true;

    if (out_items && max_items > 0)
    {
        memset(out_items, 0, (size_t)max_items * sizeof(MemLeakItem));
    }

    const char* line = tsv_text;
    while (*line)
    {
        /* Pula espacos e linhas em branco */
        while (*line == '\r' || *line == '\n') line++;
        if (!*line) break;

        const char* line_end = line;
        while (*line_end && *line_end != '\r' && *line_end != '\n') line_end++;

        size_t line_len = (size_t)(line_end - line);
        char line_buf[1024];
        if (line_len >= sizeof(line_buf)) line_len = sizeof(line_buf) - 1;
        memcpy(line_buf, line, line_len);
        line_buf[line_len] = '\0';

        line = line_end;

        /* Ignora cabecalho */
        if (strncmp(line_buf, "ts_ms", 5) == 0) continue;

        /* scan_clean explicito */
        if (strstr(line_buf, "scan_clean") != NULL)
        {
            continue;
        }

        if (strstr(line_buf, "leak_candidate") != NULL)
        {
            /* Extrai colunas separadas por tabulacao:
             * ts \t level \t kind \t span \t size \t used \t age_ms \t site */
            char* cols[8] = { 0 };
            int col_count = 0;
            char* p = line_buf;
            cols[col_count++] = p;

            while (*p && col_count < 8)
            {
                if (*p == '\t')
                {
                    *p = '\0';
                    cols[col_count++] = p + 1;
                }
                p++;
            }

            if (col_count >= 8)
            {
                void* span_ptr = NULL;
                uint64 size = 0;
                uint32 used = 0;
                uint64 age_ms = 0;

                if (cols[3])
                {
                    #if defined(_MSC_VER)
                    sscanf_s(cols[3], "%p", &span_ptr);
                    #else
                    sscanf(cols[3], "%p", &span_ptr);
                    #endif
                }
                if (cols[4]) size = (uint64)strtoull(cols[4], NULL, 10);
                if (cols[5]) used = (uint32)strtoul(cols[5], NULL, 10);
                if (cols[6]) age_ms = (uint64)strtoull(cols[6], NULL, 10);
                const char* site = cols[7];

                out_report->TotalCandidates++;
                out_report->TotalBytes += size;

                char primary_func[64] = { 0 };
                char primary_file[64] = { 0 };
                int primary_line = 0;
                boolean is_internal = false;

                resolve_primary_site(site, primary_func, sizeof(primary_func),
                                     primary_file, sizeof(primary_file),
                                     &primary_line, &is_internal);

                if (is_internal)
                {
                    out_report->InternalRoots++;
                }
                else
                {
                    out_report->AppLeakCandidates++;
                    out_report->AppLeakBytes += size;
                    out_report->IsClean = false;
                }

                if (out_items && (int)out_report->TotalCandidates <= max_items)
                {
                    int idx = (int)out_report->TotalCandidates - 1;
                    MemLeakItem* item = &out_items[idx];
                    item->SpanBase = span_ptr;
                    item->Bytes = size;
                    item->UsedBlocks = used;
                    item->AgeMs = age_ms;
                    copy_str(item->RawSite, sizeof(item->RawSite), site);
                    copy_str(item->PrimaryFunc, sizeof(item->PrimaryFunc), primary_func);
                    copy_str(item->PrimaryFile, sizeof(item->PrimaryFile), primary_file);
                    item->PrimaryLine = primary_line;
                    item->IsInternalFalsePositive = is_internal;
                }
            }
        }
    }

    if (out_report->IsClean)
    {
        if (out_report->InternalRoots > 0)
        {
            snprintf(out_report->Summary, sizeof(out_report->Summary),
                     "OK: 0 leaks in the application (%u internal static roots ignored in xplatbase).",
                     out_report->InternalRoots);
        }
        else
        {
            snprintf(out_report->Summary, sizeof(out_report->Summary),
                     "OK: 0 memory leaks detected (0 candidates in the pool).");
        }
    }
    else
    {
        snprintf(out_report->Summary, sizeof(out_report->Summary),
                 "ALERT: %u leak candidate(s) in the application (%llu bytes in total).",
                 out_report->AppLeakCandidates, (unsigned long long)out_report->AppLeakBytes);
    }

    return true;
}

#ifdef _WIN32
static boolean resolve_log_path(char* out, int out_size)
{
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)out_size);
    if (n == 0 || n >= (DWORD)out_size) return false;
    char* slash = strrchr(out, '\\');
    if (!slash) return false;
    slash[1] = '\0';
    if ((int)strlen(out) + 20 >= out_size) return false;
    snprintf(out + strlen(out), (size_t)out_size - strlen(out), "%s", "mem_leak_watch.log");
    return true;
}
#endif

boolean mem_leak_verify_scan_now(MemLeakReport* out_report, MemLeakItem* out_items, int max_items)
{
    if (!out_report) return false;

#ifdef _WIN32
    mem_leak_watch_scan_now();

    char path[MAX_PATH * 2];
    if (!resolve_log_path(path, sizeof(path)))
    {
        memset(out_report, 0, sizeof(*out_report));
        snprintf(out_report->Summary, sizeof(out_report->Summary), "Failed to resolve the memory log path");
        return false;
    }

    FILE* f = _fsopen(path, "rb", _SH_DENYNO);
    if (!f)
    {
        memset(out_report, 0, sizeof(*out_report));
        out_report->ScanExecuted = true;
        out_report->IsClean = true;
        snprintf(out_report->Summary, sizeof(out_report->Summary), "The mem_leak_watch.log file is empty or missing.");
        return true;
    }

    fseek(f, 0, SEEK_END);
    long file_size = ftell(f);
    long wanted = 16384; /* Le os ultimos 16KB */
    long from_pos = file_size > wanted ? file_size - wanted : 0;
    fseek(f, from_pos, SEEK_SET);

    char* buffer = (char*)malloc((size_t)(file_size - from_pos) + 1);
    if (!buffer)
    {
        fclose(f);
        return false;
    }

    size_t n_read = fread(buffer, 1, (size_t)(file_size - from_pos), f);
    fclose(f);
    buffer[n_read] = '\0';

    /* Se pegou fatia no meio, corta ate o inicio da primeira linha inteira */
    if (from_pos > 0)
    {
        char* q = strchr(buffer, '\n');
        if (q && *(q + 1))
        {
            size_t remaining = n_read - (size_t)(q + 1 - buffer);
            memmove(buffer, q + 1, remaining);
            buffer[remaining] = '\0';
        }
    }

    boolean ok = mem_leak_verify_report_text(buffer, out_report, out_items, max_items);
    free(buffer);
    return ok;
#else
    memset(out_report, 0, sizeof(*out_report));
    out_report->ScanExecuted = true;
    out_report->IsClean = true;
    snprintf(out_report->Summary, sizeof(out_report->Summary), "mem_leak_watch is natively supported on Windows.");
    (void)out_items;
    (void)max_items;
    return true;
#endif
}

int mem_leak_report_to_json(const MemLeakReport* report, const MemLeakItem* items,
                            int item_count, char* out, int out_size)
{
    if (!report || !out || out_size <= 2) return 0;

    int o = snprintf(out, (size_t)out_size,
                     "{\"scan_executed\":%s,\"clean\":%s,\"total_candidates\":%u,\"app_candidates\":%u,"
                     "\"total_bytes\":%llu,\"app_bytes\":%llu,\"internal_roots\":%u,\"summary\":\"",
                     report->ScanExecuted ? "true" : "false",
                     report->IsClean ? "true" : "false",
                     report->TotalCandidates,
                     report->AppLeakCandidates,
                     (unsigned long long)report->TotalBytes,
                     (unsigned long long)report->AppLeakBytes,
                     report->InternalRoots);

    /* Escapa string do resumo */
    for (int i = 0; report->Summary[i] && o < out_size - 64; i++)
    {
        char c = report->Summary[i];
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = c; }
        else if (c == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (c == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
        else out[o++] = c;
    }
    out[o++] = '"';

    if (items && item_count > 0)
    {
        o += snprintf(out + o, (size_t)(out_size - o), ",\"items\":[");
        for (int i = 0; i < item_count && o < out_size - 128; i++)
        {
            const MemLeakItem* it = &items[i];
            o += snprintf(out + o, (size_t)(out_size - o),
                          "%s{\"bytes\":%llu,\"used\":%u,\"func\":\"%s\",\"file\":\"%s\",\"line\":%d,\"internal\":%s}",
                          (i > 0 ? "," : ""),
                          (unsigned long long)it->Bytes,
                          it->UsedBlocks,
                          it->PrimaryFunc,
                          it->PrimaryFile,
                          it->PrimaryLine,
                          it->IsInternalFalsePositive ? "true" : "false");
        }
        o += snprintf(out + o, (size_t)(out_size - o), "]");
    }

    o += snprintf(out + o, (size_t)(out_size - o), "}");
    return o;
}
