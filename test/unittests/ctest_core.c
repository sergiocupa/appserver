#include "ctest_core.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#define T_PID() ((long)_getpid())
#else
#include <unistd.h>
#define T_PID() ((long)getpid())
#endif

// Tabela pequena e preenchida na primeira chamada de cada 'sub' (no comeco do caso, antes das
// threads dele): o ponteiro devolvido nao muda depois.
#define T_TMP_MAX 24
static struct { char sub[32]; char file_path[96]; } g_tmp[T_TMP_MAX];
static int  g_ntmp;
static int  g_per_process;
static char g_root[64] = "unittests_tmp";

void t_tmp_per_process(void)
{
    g_per_process = 1;
    snprintf(g_root, sizeof(g_root), "unittests_tmp/p%ld", T_PID());
}

const char* t_tmp_root(void) { return g_root; }

const char* t_tmp(const char* sub)
{
    int i;
    if (!sub) sub = "";
    for (i = 0; i < g_ntmp; i++)
        if (!strcmp(g_tmp[i].sub, sub)) return g_tmp[i].file_path;
    if (g_ntmp == T_TMP_MAX || strlen(sub) >= sizeof(g_tmp[0].sub)) return g_root;   // nao acontece: poucos grupos
    snprintf(g_tmp[g_ntmp].sub, sizeof(g_tmp[0].sub), "%s", sub);
    if (*sub) snprintf(g_tmp[g_ntmp].file_path, sizeof(g_tmp[0].file_path), "%s/%s", g_root, sub);
    else      snprintf(g_tmp[g_ntmp].file_path, sizeof(g_tmp[0].file_path), "%s", g_root);
    return g_tmp[g_ntmp++].file_path;
}

void t_start(TestResult* r)
{
    if (!r) return;
    r->ok = 1;
    r->skipped = 0;
    r->msg[0] = '\0';
}

void t_failf(TestResult* r, const char* file, int line, const char* fmt, ...)
{
    char detalhe[384];
    va_list ap;
    const char* base;

    if (!r) return;
    va_start(ap, fmt);
    vsnprintf(detalhe, sizeof(detalhe), fmt, ap);
    va_end(ap);

    // So o nome do arquivo: o caminho inteiro empurra a mensagem para fora da tela.
    base = strrchr(file, '\\');
    if (!base) base = strrchr(file, '/');
    base = base ? base + 1 : file;

    r->ok = 0;
    snprintf(r->msg, sizeof(r->msg), "%s(%d): %s", base, line, detalhe);
}

void t_skipf(TestResult* r, const char* fmt, ...)
{
    va_list ap;
    if (!r) return;
    va_start(ap, fmt);
    vsnprintf(r->msg, sizeof(r->msg), fmt, ap);
    va_end(ap);
    r->ok = 1;          // pulado nao e falha
    r->skipped = 1;
}
