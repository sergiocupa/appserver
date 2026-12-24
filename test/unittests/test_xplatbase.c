//  Testes do xplatbase, em C.
//
//  O que eles guardam: a partir da preparacao de instancia unica, TODO modulo do processo
//  usa o mesmo pool de memoria e o mesmo pool de tarefas. Se alguem linkar o xplatbase
//  estaticamente de novo, o primeiro teste aqui falha -- e essa e a ideia.

#include "tests.h"
#include "xplatbase.h"
#include "memory_pool.h"
#include "thread_pool.h"
#include "atomics.h"
#include <string.h>

void test_process_has_a_single_instance(TestResult* r)
{
    XplatInstanceInfo first;
    t_start(r);

    T_ASSERT(r, xplat_instance_check(&first) == 0,
             "there is another xplatbase instance in the process (the first came from %s)", first.Module);
}

void test_instance_comes_from_the_shared_library(TestResult* r)
{
    const char* module;
    t_start(r);
    SKIP_SE_XPLATBASE_STATIC(r);

    module = xplat_instance_module();
    T_ASSERT(r, module != 0 && module[0] != '\0', "instance module not identified");

    // Se isto falhar, o teste esta rodando contra uma copia ESTATICA -- o que derruba a
    // garantia inteira assim que houver plugin no processo.
    T_ASSERT(r, strstr(module, "Xplatbase.dll") != 0 || strstr(module, "libxplatbase.so") != 0,
             "expected the shared library; the instance came from '%s'", module);
}

void test_counts_allocation_and_free(TestResult* r)
{
    MemPoolStats before, after;
    void* blocks[8];
    int i;

    t_start(r);

    memop_get_stats(&before);
    for (i = 0; i < 8; i++) blocks[i] = memop_alloc_raw(4096);
    memop_get_stats(&after);

    for (i = 0; i < 8; i++) T_ASSERT(r, blocks[i] != 0, "allocation %d returned null", i);
    T_ASSERT(r, after.alloc_count - before.alloc_count >= 8,
             "expected at least 8 allocations counted, got %llu",
             (unsigned long long)(after.alloc_count - before.alloc_count));

    memop_get_stats(&before);
    for (i = 0; i < 8; i++) memop_free_raw(blocks[i]);
    memop_get_stats(&after);

    T_ASSERT(r, after.free_count - before.free_count >= 8,
             "expected at least 8 frees counted, got %llu",
             (unsigned long long)(after.free_count - before.free_count));
}

void test_writes_and_reads_a_large_block(TestResult* r)
{
    const uint64 size = 64 * 1024;   // acima da classe pequena: outro caminho do pool
    unsigned char* p;
    uint64 i;

    t_start(r);

    p = (unsigned char*)memop_alloc_raw(size);
    T_ASSERT(r, p != 0, "allocation of %llu bytes returned null", (unsigned long long)size);

    for (i = 0; i < size; i++) p[i] = (unsigned char)(i & 0xFF);
    for (i = 0; i < size; i++)
    {
        if (p[i] != (unsigned char)(i & 0xFF))
        {
            memop_free_raw(p);
            T_ASSERT(r, 0, "byte %llu came back %u, expected %u",
                     (unsigned long long)i, (unsigned)p[i], (unsigned)(i & 0xFF));
        }
    }
    memop_free_raw(p);
}

// ---- pool de tarefas --------------------------------------------------------

static xatomic_int g_counter;

static void task_increment(void* arg)
{
    (void)arg;
    atomic_add_inline(&g_counter, 1);
}

void test_runs_all_tasks(TestResult* r)
{
    ThreadPool* pool;
    const int total = 64;
    int i;

    t_start(r);

    atomic_set_inline(&g_counter, 0);

    pool = pool_create_relative(2);
    T_ASSERT(r, pool != 0, "could not create the task pool");

    for (i = 0; i < total; i++) pool_submit_relative(pool, task_increment, 0);
    pool_wait_idle_relative(pool);

    i = atomic_get_inline(&g_counter);
    pool_destroy_relative(pool);

    T_ASSERT(r, i == total, "expected %d tasks run, were %d", total, i);
}

#include "mem_leak_verifier.h"

void test_checks_the_mem_leak_watch_report(TestResult* r)
{
    t_start(r);

    /* 1. Parse de relatorio com scan_clean */
    {
        const char* clean_log =
            "ts_ms\tlevel\tkind\tspan\tsize\tused\tage_ms\tsite\n"
            "1000\tWARN\tscan_clean\t0x0\t0\t0\t0\tno leak candidate in this scan\n";
        MemLeakReport rep;
        MemLeakItem items[8];
        boolean ok = mem_leak_verify_report_text(clean_log, &rep, items, 8);
        T_ASSERT(r, ok, "failed to process the scan_clean report");
        T_ASSERT(r, rep.IsClean, "expected IsClean true for scan_clean");
        T_ASSERT(r, rep.TotalCandidates == 0, "expected 0 raw candidates");
        T_ASSERT(r, rep.AppLeakCandidates == 0, "expected 0 application candidates");
    }

    /* 2. Parse de candidato falso positivo interno (raiz estatica em thread_handler.c) */
    {
        const char* internal_log =
            "ts_ms\tlevel\tkind\tspan\tsize\tused\tage_ms\tsite\n"
            "1001\tWARN\tleak_candidate\t0x000001B4\t65536\t1\t100\tspan_create+0x10 (submodules\\xplatbase\\src\\memory_pool.c:120) <- thread_enum+0x20 (submodules\\xplatbase\\src\\thread_handler.c:45)\n";
        MemLeakReport rep;
        MemLeakItem items[8];
        boolean ok = mem_leak_verify_report_text(internal_log, &rep, items, 8);
        T_ASSERT(r, ok, "failed to process the report with an internal static root");
        T_ASSERT(r, rep.TotalCandidates == 1, "expected 1 total candidate");
        T_ASSERT(r, rep.InternalRoots == 1, "expected 1 internal root identified");
        T_ASSERT(r, rep.AppLeakCandidates == 0, "expected 0 leaks attributed to the application");
        T_ASSERT(r, rep.IsClean, "expected IsClean true with only an internal root");
        T_ASSERT(r, items[0].IsInternalFalsePositive, "item 0 should be marked as an internal false positive");
    }

    /* 3. Parse de candidato real na aplicacao */
    {
        const char* app_leak_log =
            "ts_ms\tlevel\tkind\tspan\tsize\tused\tage_ms\tsite\n"
            "1002\tWARN\tleak_candidate\t0x000002A0\t131072\t2\t500\tspan_create+0x10 (memory_pool.c:120) <- memop_alloc_raw+0x30 (memory_pool.c:350) <- video_init+0x50 (appserver\\src\\video_pipeline.c:88)\n";
        MemLeakReport rep;
        MemLeakItem items[8];
        boolean ok = mem_leak_verify_report_text(app_leak_log, &rep, items, 8);
        T_ASSERT(r, ok, "failed to process the report with an application leak");
        T_ASSERT(r, rep.TotalCandidates == 1, "expected 1 total candidate");
        T_ASSERT(r, rep.AppLeakCandidates == 1, "expected 1 application candidate");
        T_ASSERT(r, rep.AppLeakBytes == 131072, "expected 131072 bytes reported");
        T_ASSERT(r, !rep.IsClean, "expected IsClean false for a real leak");
        T_ASSERT(r, strcmp(items[0].PrimaryFunc, "video_init") == 0, "wrong primary function");
        T_ASSERT(r, strcmp(items[0].PrimaryFile, "video_pipeline.c") == 0, "incorrect primary file");
        T_ASSERT(r, items[0].PrimaryLine == 88, "wrong primary line");

        /* Verificacao do formato JSON exportado */
        char json[1024];
        int jlen = mem_leak_report_to_json(&rep, items, 1, json, sizeof(json));
        T_ASSERT(r, jlen > 0, "exported json cannot be empty");
        T_ASSERT(r, strstr(json, "\"clean\":false") != NULL, "json must contain clean:false");
        T_ASSERT(r, strstr(json, "\"video_init\"") != NULL, "json must contain video_init");
    }

    /* 4. Execucao de varredura real via mem_leak_verify_scan_now */
    {
        MemLeakReport live_rep;
        MemLeakItem live_items[MEM_LEAK_MAX_ITEMS];
        boolean ok = mem_leak_verify_scan_now(&live_rep, live_items, MEM_LEAK_MAX_ITEMS);
        T_ASSERT(r, ok, "mem_leak_verify_scan_now failed");
        T_ASSERT(r, live_rep.ScanExecuted, "ScanExecuted must be true");
        T_ASSERT(r, live_rep.Summary[0] != '\0', "Summary must be filled");
    }
}

