//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Rede simulada dos testes. Ver o .h.

#include "test_network.h"
#include <stdlib.h>
#include <string.h>

Network* network_create(uint32_t seed)
{
    Network* r = (Network*)calloc(1, sizeof *r);
    if (!r) return NULL;
    r->flight = (NetworkFlight*)calloc(NETWORK_MAX_FLIGHT, sizeof(NetworkFlight));
    if (!r->flight) { free(r); return NULL; }
    r->seed = seed ? seed : 1;
    for (int i = 0; i < NETWORK_MAX_FLIGHT; i++) r->free_list[i] = NETWORK_MAX_FLIGHT - 1 - i;
    r->n_free = NETWORK_MAX_FLIGHT;
    r->e[0].delay_us = r->e[1].delay_us = 20000;
    return r;
}

void network_destroy(Network* r)
{
    if (!r) return;
    free(r->flight);
    free(r);
}

uint32_t network_draws(Network* r) { r->seed = r->seed * 1103515245u + 12345u; return (r->seed >> 8) & 0xFFFFFF; }

/* heap de chegadas: o menor (chega, ordem) no topo */
static int before(const Network* r, int a, int b)
{
    const NetworkFlight *x = &r->flight[a], *y = &r->flight[b];
    return x->arrives < y->arrives || (x->arrives == y->arrives && x->order < y->order);
}

static void heap_put(Network* r, int v)
{
    int i = r->n_heap++;
    r->heap[i] = v;
    while (i > 0 && before(r, r->heap[i], r->heap[(i - 1) / 2])) { int p = (i - 1) / 2, t = r->heap[p]; r->heap[p] = r->heap[i]; r->heap[i] = t; i = p; }
}

static int heap_remove(Network* r)
{
    int v = r->heap[0];
    r->heap[0] = r->heap[--r->n_heap];
    for (int i = 0;;)
    {
        int m = i, a = 2 * i + 1, b = a + 1;
        if (a < r->n_heap && before(r, r->heap[a], r->heap[m])) m = a;
        if (b < r->n_heap && before(r, r->heap[b], r->heap[m])) m = b;
        if (m == i) break;
        int t = r->heap[m]; r->heap[m] = r->heap[i]; r->heap[i] = t; i = m;
    }
    return v;
}

void network_transmits(Network* r, int from, uint8_t* p, size_t n)
{
    const NetworkLink* e = &r->e[from];
    r->packets[from]++;
    if (r->hook && r->hook(r, from, p, n)) { r->droppedPkts++; return; }
    if (e->loss_pm && network_draws(r) % 1000 < e->loss_pm) { r->droppedPkts++; return; }
    int copies = 1 + (e->dup_pm && network_draws(r) % 1000 < e->dup_pm);
    for (int c = 0; c < copies; c++)
    {
        uint64_t delay = e->delay_us;
        if (e->variation_us) delay = delay + network_draws(r) % (2u * e->variation_us + 1) - e->variation_us;
        if (e->reorder_pm && network_draws(r) % 1000 < e->reorder_pm) delay += network_draws(r) % (e->reorder_us + 1);
        if (!r->n_free || n > sizeof r->flight[0].d) return;  /* rede cheia: perde */
        int i = r->free_list[--r->n_free];
        r->flight[i].arrives = r->now + delay;
        r->flight[i].order = r->order++;
        r->flight[i].to = 1 - from;
        r->flight[i].n = (uint16_t)n;
        memcpy(r->flight[i].d, p, n);
        heap_put(r, i);
    }
}

void network_drain(Network* r, int k)
{
    uint8_t b[1500];
    int n;
    while ((n = r->p[k].next_send(r->p[k].obj, b, sizeof b, r->now)) > 0) network_transmits(r, k, b, (size_t)n);
}

void network_run(Network* r, uint64_t end, NetworkCondition to)
{
    long passos = 0;
    while (r->now < end && passos++ < 20000000)
    {
        for (int k = 0; k < 2; k++) { if (r->collects) r->collects(r, k); network_drain(r, k); }
        if (to && to(r)) return;
        uint64_t t = end;
        for (int k = 0; k < 2; k++) { uint64_t p = r->p[k].deadline(r->p[k].obj); if (p < t) t = p; }
        if (r->n_heap && r->flight[r->heap[0]].arrives < t) t = r->flight[r->heap[0]].arrives;
        if (t < r->now) t = r->now;
        r->now = t;
        while (r->n_heap && r->flight[r->heap[0]].arrives <= r->now)
        {
            int m = heap_remove(r), k = r->flight[m].to;
            r->p[k].receive(r->p[k].obj, r->flight[m].d, r->flight[m].n, r->now);
            r->flight[m].n = 0;
            r->free_list[r->n_free++] = m;
            if (r->collects) r->collects(r, k);                     /* como o laco de I/O: responde a cada datagrama */
            network_drain(r, k);
        }
        for (int k = 0; k < 2; k++) r->p[k].tick(r->p[k].obj, r->now);
    }
}
