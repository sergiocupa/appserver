//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): temporizadores em heap binario (ver wrtc_timer.h).

#include "base/wrtc_timer.h"

typedef struct Item
{
    uint64_t           deadline;
    uint64_t           order;    /* desempate: agendado antes dispara antes */
    uint32_t           id;
    WrtcTimerFn fn;
    void*              ctx;
} Item;

struct WrtcTimers
{
    Item*    v;
    size_t   n, cap;
    uint32_t next_id;
    uint64_t next_order;
};

static int before(const Item* a, const Item* b)
{
    return a->deadline < b->deadline || (a->deadline == b->deadline && a->order < b->order);
}

static void sobe(Item* v, size_t i)
{
    while (i > 0)
    {
        size_t parent = (i - 1) / 2;
        if (!before(&v[i], &v[parent])) break;
        Item x = v[i]; v[i] = v[parent]; v[parent] = x;
        i = parent;
    }
}

static void go_down(Item* v, size_t n, size_t i)
{
    for (;;)
    {
        size_t e = 2 * i + 1, d = e + 1, m = i;
        if (e < n && before(&v[e], &v[m])) m = e;
        if (d < n && before(&v[d], &v[m])) m = d;
        if (m == i) break;
        Item x = v[i]; v[i] = v[m]; v[m] = x;
        i = m;
    }
}

static WrtcCounter g_alive = WRTC_COUNTER("WrtcTimers");

WrtcTimers* wrtc_timers_create(void)
{
    WrtcTimers* t = (WrtcTimers*)wrtc_alloc_zero(sizeof(*t));
    if (!t) return NULL;
    t->next_id = 1;
    wrtc_counter_add(&g_alive);
    return t;
}

void wrtc_timers_destroy(WrtcTimers* t)
{
    if (!t) return;
    if (t->v) wrtc_free(t->v);
    wrtc_free(t);
    wrtc_counter_remove(&g_alive);
}

uint32_t wrtc_timer_schedule(WrtcTimers* t, uint64_t deadline_us, WrtcTimerFn fn, void* ctx)
{
    if (!t || !fn) return 0;
    if (t->n == t->cap)
    {
        size_t cap = t->cap ? t->cap * 2 : 16;
        Item* nv = (Item*)wrtc_realloc(t->v, cap * sizeof(Item));
        if (!nv) return 0;
        t->v = nv;
        t->cap = cap;
    }
    uint32_t id = t->next_id++;
    if (t->next_id == 0) t->next_id = 1;          /* 0 e reservado para "falhou" */
    Item* it = &t->v[t->n];
    it->deadline = deadline_us;
    it->order = t->next_order++;
    it->id = id;
    it->fn = fn;
    it->ctx = ctx;
    sobe(t->v, t->n);
    t->n++;
    return id;
}

int wrtc_timer_cancel(WrtcTimers* t, uint32_t id)
{
    if (!t || id == 0) return 0;
    for (size_t i = 0; i < t->n; i++)
    {
        if (t->v[i].id != id) continue;
        t->n--;
        if (i != t->n)
        {
            t->v[i] = t->v[t->n];
            sobe(t->v, i);
            go_down(t->v, t->n, i);
        }
        return 1;
    }
    return 0;
}

uint64_t wrtc_timers_next(const WrtcTimers* t)
{
    return (t && t->n) ? t->v[0].deadline : UINT64_MAX;
}

int wrtc_timers_trigger(WrtcTimers* t, uint64_t now_us)
{
    int triggered = 0;
    if (!t) return 0;
    /* So dispara o que ja estava agendado ao entrar: um callback que se reagenda para "agora"
     * nao prende esta chamada num laco (fica para a proxima). */
    uint64_t limit = t->next_order;
    /* Tira do heap ANTES de chamar: o callback pode mexer a vontade na fila. */
    while (t->n && t->v[0].deadline <= now_us && t->v[0].order < limit)
    {
        Item it = t->v[0];
        t->n--;
        if (t->n)
        {
            t->v[0] = t->v[t->n];
            go_down(t->v, t->n, 0);
        }
        it.fn(it.ctx, now_us);
        triggered++;
    }
    return triggered;
}

size_t wrtc_timers_pending(const WrtcTimers* t)
{
    return t ? t->n : 0;
}
