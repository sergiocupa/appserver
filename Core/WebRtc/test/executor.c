//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Executor de linha de comando dos testes do WebRtc (Linux, ARM pelo qemu, CTest, e
//  tambem no Windows fora do Visual Studio). Os casos sao os mesmos do registry.cpp.
//
//  uso:
//    webrtc_test             roda todos
//    webrtc_test <nome>      roda um (Grupo.Nome; e assim que o CTest registra cada caso)
//    webrtc_test --list     lista os nomes
//  Saida: 0 todos passaram, 1 houve falha, 77 o caso pedido foi pulado (CTest SKIP_RETURN_CODE).

#include "cases.h"
#include "run_case.h"
#include <stdio.h>
#include <string.h>

#define SKIPPED 77

typedef struct { const char* name; WrtcCaseFn fn; } Caso;

static const Caso CASES[] = {
#define CASE(group, name, function) { #group "." #name, function },
#define CASE_LONG(group, name, function) CASE(group, name, function)
#include "cases/all.inc"
#undef CASE
};
#define TOTAL ((int)(sizeof(CASES) / sizeof(CASES[0])))

static int run(const Caso* c)
{
    TestResult r;
    wrtc_test_run(c->fn, &r);
    if (!r.ok)      { printf("FAILED  %s: %s\n", c->name, r.msg); return 1; }
    if (r.skipped)  { printf("SKIPPED %s: %s\n", c->name, r.msg); return SKIPPED; }
    printf("ok      %s\n", c->name);
    return 0;
}

int main(int argc, char** argv)
{
    int i, failures = 0, pulados = 0;
    setvbuf(stdout, NULL, _IONBF, 0);

    if (argc > 1 && strcmp(argv[1], "--list") == 0)
    {
        for (i = 0; i < TOTAL; i++) printf("%s\n", CASES[i].name);
        return 0;
    }
    if (argc > 1)
    {
        for (i = 0; i < TOTAL; i++)
            if (strcmp(argv[1], CASES[i].name) == 0) return run(&CASES[i]);
        printf("unknown case: %s\n", argv[1]);
        return 2;
    }
    for (i = 0; i < TOTAL; i++)
    {
        int rc = run(&CASES[i]);
        if (rc == SKIPPED) pulados++; else failures += rc;
    }
    printf("\n%d of %d passed, %d skipped, %d failures\n", TOTAL - failures - pulados, TOTAL, pulados, failures);
    return failures ? 1 : 0;
}
