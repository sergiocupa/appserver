//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Testes do WebRtc: execucao de um caso com verificacao de vazamento (ver run_case.h).

#include "run_case.h"
#include "xplatbase.h"
#include "memory_pool.h"
#include "base/wrtc_base.h"
#include "test_util.h"
#include <stdio.h>
#include <string.h>

#define MAX_TYPES 64

typedef struct Snapshot { const WrtcCounter* c; long long alive; } Snapshot;

static int g_started = 0;

void wrtc_test_init(void)
{
    if (g_started) return;
    platform_init();
    g_started = 1;
}

long long wrtc_test_live_blocks(void)
{
    MemPoolStats s;
    memop_get_stats(&s);
    return (long long)s.alloc_count - (long long)s.free_count;
}

static int snapshots(Snapshot* f)
{
    int n = 0;
    for (const WrtcCounter* c = wrtc_counters(); c && n < MAX_TYPES; c = c->next)
    {
        f[n].c = c;
        f[n].alive = wrtc_counter_live(c);
        n++;
    }
    return n;
}

static long long before_of(const Snapshot* f, int n, const WrtcCounter* c)
{
    for (int i = 0; i < n; i++) if (f[i].c == c) return f[i].alive;
    return 0;                                   /* tipo que nasceu pela primeira vez neste caso */
}

/* "left over 1 WrtcIceAgent, left over 2 BoringSSL X509, ..." ou vazio. */
static int leftovers(const Snapshot* f, int n, char* buf, size_t cap)
{
    size_t pos = 0;
    int found = 0;
    buf[0] = '\0';
    for (const WrtcCounter* c = wrtc_counters(); c; c = c->next)
    {
        long long d = wrtc_counter_live(c) - before_of(f, n, c);
        if (!d || pos + 1 >= cap) continue;
        int k = d > 0 ? snprintf(buf + pos, cap - pos, "%sleft over %lld %s", found ? ", " : "", d, c->name)
                      : snprintf(buf + pos, cap - pos, "%s%s destroyed %lld time(s) too many", found ? ", " : "", c->name, -d);
        if (k > 0) pos += (size_t)k < cap - pos ? (size_t)k : cap - pos - 1;
        found = 1;
    }
    return found;
}

void wrtc_test_run(WrtcCaseFn fn, TestResult* r)
{
    Snapshot snapshot[MAX_TYPES];
    char types[400];
    char reason[512];
    wrtc_test_init();
    /* antes de qualquer caso: dados gerados e ambiente verificados (etapa 7.2) */
    if (!wrtc_test_data_ready(reason, sizeof reason))
    {
        t_start(r);
        r->ok = 0;
        snprintf(r->msg, sizeof(r->msg), "test environment: %.480s", reason);
        return;
    }
    int n = snapshots(snapshot);
    long long before = wrtc_test_live_blocks();
    fn(r);
    long long blocks = wrtc_test_live_blocks() - before;
    if (!r->ok || r->skipped) return;           /* falha ou pulo: a mensagem do caso vale mais */
    int objects = leftovers(snapshot, n, types, sizeof types);
    if (objects)
    {
        r->ok = 0;
        if (blocks) snprintf(r->msg, sizeof(r->msg), "leak: %s (and %lld pool block(s))", types, blocks);
        else snprintf(r->msg, sizeof(r->msg), "leak: %s", types);
    }
    else if (blocks)
    {
        r->ok = 0;
        snprintf(r->msg, sizeof(r->msg), "leak: %lld more pool block(s) alive at the end of the case", blocks);
    }
}
