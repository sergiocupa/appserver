//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Rede simulada dos testes (grupos Sctp e Datachannel): duas pontas sem I/O ligadas por enlaces
//  de relogio virtual, com atraso, variacao, perda, duplicacao e reordenacao sorteadas por
//  semente, e um gancho para derrubar ou adulterar pacotes escolhidos.
//
//  Cada ponta e descrita pelas quatro funcoes de sempre (recebe, proximo_envio, tique, prazo).
//  Como o laco de I/O de verdade, a ponta responde a cada datagrama que chega: depois de cada
//  recebe vem o 'colhe' (eventos) e o envio e esvaziado.

#ifndef TEST_NETWORK_H
#define TEST_NETWORK_H

#include <stdint.h>
#include <stddef.h>

#define NETWORK_SEG 1000000ull
#define NETWORK_MS  1000ull
#define NETWORK_MAX_FLIGHT 4096

typedef struct NetworkPeer
{
    void*    obj;
    int      (*receive)(void* obj, const uint8_t* p, size_t n, uint64_t now);
    int      (*next_send)(void* obj, uint8_t* buf, size_t cap, uint64_t now);
    void     (*tick)(void* obj, uint64_t now);
    uint64_t (*deadline)(const void* obj);
} NetworkPeer;

typedef struct NetworkLink { uint32_t delay_us, variation_us, loss_pm, dup_pm, reorder_pm, reorder_us; } NetworkLink;

typedef struct Network Network;
typedef int  (*NetworkHook)(Network* r, int from, uint8_t* p, size_t n);   /* 1 = derruba (pode adulterar o pacote) */
typedef void (*NetworkCollects)(Network* r, int k);                           /* le os eventos da ponta k */
typedef int  (*NetworkCondition)(Network* r);                               /* 1 = para de rodar */

typedef struct NetworkFlight { uint64_t arrives, order; int to; uint16_t n; uint8_t d[1500]; } NetworkFlight;

struct Network
{
    uint64_t   now, order;
    uint32_t   seed;
    NetworkPeer  p[2];
    NetworkLink e[2];                       /* e[0]: da ponta 0 para a 1 (atraso inicial 20 ms) */
    NetworkHook hook;
    NetworkCollects  collects;
    void*      data;                      /* do gancho */
    void*      owner;                       /* de quem usa a rede (o teste) */
    long long  packets[2], droppedPkts;
    NetworkFlight*   flight;                        /* vagas; 'livres' e o heap (por chegada) as indexam */
    int        free_list[NETWORK_MAX_FLIGHT], n_free, heap[NETWORK_MAX_FLIGHT], n_heap;
};

Network*    network_create(uint32_t seed);
void     network_destroy(Network* r);
uint32_t network_draws(Network* r);
/* Poe um pacote no enlace (passa pelo gancho, pela perda e pela duplicacao). */
void     network_transmits(Network* r, int from, uint8_t* p, size_t n);
/* Esvazia o envio da ponta k para a rede. */
void     network_drain(Network* r, int k);
/* Roda ate 'fim' ou ate 'para' devolver 1. */
void     network_run(Network* r, uint64_t end, NetworkCondition to);

#endif
