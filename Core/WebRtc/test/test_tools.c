//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  As ferramentas de teste que os outros casos usam tambem tem caso (pendencia 4.9, A4): eram duas
//  promessas do documento sem teste -- "o leitor de codigo de barras recupera 100% dos quadros nao
//  comprimidos" e "o Chrome abre, executa JavaScript e fecha; sem navegador sai 77". Cada caso roda
//  o auto-teste da ferramenta (test/tools/bars.py e browser.py, opcao --check).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include <stdio.h>
#include <stdlib.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif

#ifdef _WIN32
#define PY "python"
#define WITHOUT_BROWSER "set WEBRTC_NO_BROWSER=1&& "
#else
#define PY "python3"
#define WITHOUT_BROWSER "WEBRTC_NO_BROWSER=1 "
#endif

/* Codigo de saida do comando (o system do POSIX devolve o estado do wait). */
static int run(const char* command)
{
    fflush(stdout);
    int rc = system(command);
#ifndef _WIN32
    if (rc != -1 && WIFEXITED(rc)) rc = WEXITSTATUS(rc);
#endif
    return rc;
}

void test_tools_reader_of_barras(TestResult* r)
{
    char command[1024];
    t_start(r);
    int n = snprintf(command, sizeof command, PY " \"%s/test/tools/bars.py\" --check", WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "command does not fit");
    int rc = run(command);
    T_ASSERT(r, rc == 0, "the bar reader did not recover 100%% of the uncompressed frames, or the drawing differs from the generators (code %d)", rc);
}

void test_tools_browser_open_runs_close(TestResult* r)
{
    char command[1024];
    t_start(r);
    /* sem navegador (simulado): sai 77, sem abrir nada */
    int n = snprintf(command, sizeof command, WITHOUT_BROWSER PY " \"%s/test/tools/browser.py\" --check", WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "command does not fit");
    int silence = run(command);
    T_ASSERT(r, silence == 77, "without a browser the self-test should exit 77, exited %d", silence);
    /* com o navegador da maquina */
    n = snprintf(command, sizeof command, PY " \"%s/test/tools/browser.py\" --check", WEBRTC_ROOT);
    T_ASSERT(r, n > 0 && (size_t)n < sizeof command, "command does not fit");
    int rc = run(command);
    if (rc == 77) T_SKIP(r, "no Chrome/Chromium/Edge on this machine (the no-browser path was checked)");
    T_ASSERT(r, rc == 0, "the browser did not open, did not run the JavaScript or did not close (code %d)", rc);
}
