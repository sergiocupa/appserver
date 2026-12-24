//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Executor (etapa 0.5): a infraestrutura de teste acusa falha, vazamento e pulo, e diz
//  qual tipo de objeto sobrou (contadores de objetos vivos, base/).
//  Um verde so vale se o executor for capaz de dar vermelho: cada caso aqui roda um caso
//  interno que falha, vaza ou pula DE PROPOSITO e confere que o executor percebeu.

#include "cases.h"
#include "run_case.h"
#include "base/wrtc_base.h"
#include "base/wrtc_timer.h"
#include <string.h>

/* ---- casos internos, de proposito ---- */

static void internal_failure(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, 1 + 1 == 3, "deliberate failure");
}

static void* g_leaked = NULL;
static void internal_leaks(TestResult* r)
{
    t_start(r);
    g_leaked = wrtc_alloc(64);          /* nao libera: o executor tem de acusar */
    T_ASSERT(r, g_leaked != NULL, "allocation failed");
}

static void internal_skip(TestResult* r)
{
    t_start(r);
    T_SKIP(r, "skipped on purpose");
}

static WrtcTimers* g_obj_leaked = NULL;
static void internal_leaks_object(TestResult* r)
{
    t_start(r);
    g_obj_leaked = wrtc_timers_create();   /* objeto da biblioteca, nao destruido */
    T_ASSERT(r, g_obj_leaked != NULL, "create");
}

/* Como um objeto da BoringSSL: so o contador sabe dele, o pool nao ve nada. */
static WrtcCounter g_outside_of_pool = WRTC_COUNTER("ObjetoForaDoPool");
static void internal_leaks_outside_of_pool(TestResult* r)
{
    t_start(r);
    wrtc_counter_add(&g_outside_of_pool);
}

static WrtcCounter g_a_mais = WRTC_COUNTER("ObjetoDestruidoAMais");
static void internal_destroy_a_mais(TestResult* r)
{
    t_start(r);
    wrtc_counter_remove(&g_a_mais);
}

/* ---- casos do grupo ---- */

void test_executor_caso_that_passes(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, strcmp(wrtc_error_text(WRTC_OK), "ok") == 0, "wrtc_error_text(WRTC_OK) should be \"ok\"");
    T_ASSERT(r, wrtc_version() != NULL && wrtc_version()[0] != '\0', "empty wrtc_version");
}

void test_executor_failure_e_flagged(TestResult* r)
{
    TestResult internal;
    t_start(r);
    wrtc_test_run(internal_failure, &internal);
    T_ASSERT(r, internal.ok == 0, "the executor let a failing case pass");
    T_ASSERT(r, strstr(internal.msg, "deliberate failure") != NULL, "failure message lost: \"%s\"", internal.msg);
    T_ASSERT(r, strstr(internal.msg, "test_executor.c(") != NULL, "the failure should carry file and line: \"%s\"", internal.msg);
}

void test_executor_leak_e_flagged(TestResult* r)
{
    TestResult internal;
    t_start(r);
#ifdef WRTC_SANITIZAR
    T_SKIP(r, "with WRTC_SANITIZAR the allocation is the system one and the pool counts no blocks (AddressSanitizer finds the leaks)");
#endif
    wrtc_test_run(internal_leaks, &internal);
    wrtc_free(g_leaked);                     /* devolve, para este caso nao vazar */
    g_leaked = NULL;
    T_ASSERT(r, internal.ok == 0, "the executor did not report a deliberately leaked block");
    T_ASSERT(r, strstr(internal.msg, "leak: 1 more pool block") != NULL, "unexpected leak message: \"%s\"", internal.msg);
}

void test_executor_object_leaked_e_nominated(TestResult* r)
{
    TestResult internal;
    t_start(r);
#ifdef WRTC_SANITIZAR
    T_SKIP(r, "with WRTC_SANITIZAR the pool counts no blocks: the blocks part does not apply");
#endif
    wrtc_test_run(internal_leaks_object, &internal);
    wrtc_timers_destroy(g_obj_leaked);    /* devolve, para este caso nao vazar */
    g_obj_leaked = NULL;
    T_ASSERT(r, internal.ok == 0, "the executor did not report a deliberately leaked object");
    T_ASSERT(r, strstr(internal.msg, "left over 1 WrtcTimers") != NULL, "the failure should name the type: \"%s\"", internal.msg);
    T_ASSERT(r, strstr(internal.msg, "pool block(s)") != NULL, "and the pool blocks: \"%s\"", internal.msg);
}

void test_executor_object_outside_of_pool_appears(TestResult* r)
{
    TestResult internal;
    t_start(r);
    wrtc_test_run(internal_leaks_outside_of_pool, &internal);
    wrtc_counter_remove(&g_outside_of_pool);
    T_ASSERT(r, internal.ok == 0, "an object outside the pool (like BoringSSL's) passed without being reported");
    T_ASSERT(r, strstr(internal.msg, "left over 1 ObjetoForaDoPool") != NULL && strstr(internal.msg, "block") == NULL,
             "only the counter sees it, without a pool block: \"%s\"", internal.msg);
}

void test_executor_destruido_a_mais_appears(TestResult* r)
{
    TestResult internal;
    t_start(r);
    wrtc_test_run(internal_destroy_a_mais, &internal);
    wrtc_counter_add(&g_a_mais);
    T_ASSERT(r, internal.ok == 0, "destroying too many (destroyed twice) passed without being reported");
    T_ASSERT(r, strstr(internal.msg, "ObjetoDestruidoAMais destroyed 1 time(s) too many") != NULL, "message: \"%s\"", internal.msg);
}

void test_executor_skipped_appears(TestResult* r)
{
    TestResult internal;
    t_start(r);
    wrtc_test_run(internal_skip, &internal);
    T_ASSERT(r, internal.ok == 1 && internal.skipped == 1, "a skipped case should come out ok=1 skipped=1 (came ok=%d skipped=%d)", internal.ok, internal.skipped);
    T_ASSERT(r, strstr(internal.msg, "skipped on purpose") != NULL, "skip reason lost: \"%s\"", internal.msg);
}
