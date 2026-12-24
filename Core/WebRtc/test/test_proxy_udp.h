//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Proxy UDP controlavel para os testes de rede ruim e troca de rota (etapas 0.6, 3.3, 4.8 e 6.8).
//
//  Abre dois sockets UDP em loopback (um voltado para o lado 0 e outro voltado para o lado 1) e
//  roda uma thread propria que encaminha os datagramas nos dois sentidos aplicando atraso, jitter,
//  perda, duplicacao, reordenacao e corte de rota configuraveis em tempo real. Para a rede de
//  radio (6.8): gargalo de banda com fila (o que passa da fila e descartado), perda em rajada
//  (Gilbert-Elliott: estados bom e ruim, troca a cada pacote com as chances p e r) e um programa
//  de passos no tempo (quedas, banda e RTT que mudam).
//  Para o ICE manter a simetria de enderecos (RFC 8445 7.2.5.2.1), o lado 0 enxerga o lado 1 como
//  end[0] (envia para end[0] e recebe de end[0]), e o lado 1 enxerga o lado 0 como end[1].

#ifndef WRTC_TEST_PROXY_UDP_H
#define WRTC_TEST_PROXY_UDP_H

#include "base/wrtc_udp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ProxyUdp ProxyUdp;

typedef struct ProxyUdpLink
{
    uint32_t delay_us;      /* latencia fixa adicionada a cada pacote (us) */
    uint32_t variation_us;    /* variacao aleatoria uniforme em [0, variacao_us] (us) */
    uint32_t loss_pm;       /* perda em partes por mil (0..1000; 100 = 10%) */
    uint32_t dup_pm;         /* duplicacao em partes por mil (0..1000) */
    uint32_t reorder_pm;     /* reordenacao em partes por mil (0..1000) */
    uint32_t reorder_us;     /* atraso extra dos pacotes reordenados (0 = 15000 us) */
    int      isBlocked;      /* 1 = descarta tudo neste sentido */
    uint32_t rate_bps;       /* gargalo: 0 = sem limite */
    uint32_t queue_ms;        /* fila do gargalo, em ms da taxa (0 = 300): o que nao cabe e descartado */
    uint32_t ge_p_ppm;       /* Gilbert-Elliott: chance de bom -> ruim a cada pacote (por milhao); 0 = desligado */
    uint32_t ge_r_ppm;       /* chance de ruim -> bom a cada pacote (por milhao) */
    uint32_t ge_loss_pm;    /* perda no estado ruim (por mil; 0 = 1000) */
} ProxyUdpLink;

/* Um passo do programa: os enlaces dos dois sentidos durante 'duracao_ms'. */
typedef struct ProxyStep
{
    uint32_t       length_ms;
    ProxyUdpLink ida;      /* lado 0 -> lado 1 */
    ProxyUdpLink run_loop;    /* lado 1 -> lado 0 */
} ProxyStep;

typedef struct ProxyUdpCounters
{
    long long received_count;
    long long deliveredCount;
    long long lost_count;
    long long duplicates;
    long long reordered;
    long long blockedList;
    long long no_space;
    long long queue_full;    /* descartados pelo gargalo */
    long long burst;        /* perdidos no estado ruim do Gilbert-Elliott */
} ProxyUdpCounters;

ProxyUdp* proxy_udp_create(uint32_t seed);
void      proxy_udp_destroy(ProxyUdp* p);

/* Endereco do socket do proxy voltado para 'lado' (0 ou 1). */
const WrtcAddress* proxy_udp_address(const ProxyUdp* p, int side);

/* Fixa ou atualiza o endereco real do socket do 'lado' (0 ou 1); tambem aprendido ao receber. */
void      proxy_udp_destination(ProxyUdp* p, int side, const WrtcAddress* real);

/* Ajusta o enlace que sai de 'de_lado' (0 = 0->1, 1 = 1->0) ou ambos de uma vez. */
void      proxy_udp_link(ProxyUdp* p, int of_side, const ProxyUdpLink* e);
void      proxy_udp_both(ProxyUdp* p, const ProxyUdpLink* e);
void      proxy_udp_block(ProxyUdp* p, int isBlocked);

/* Programa: aplica os passos em sequencia a partir de agora (os passos sao copiados); repete = 1
 * volta ao primeiro no fim; n = 0 para o programa (o ultimo enlace fica). No fim de um programa
 * sem repeticao, o ultimo passo fica valendo. */
int       proxy_udp_program(ProxyUdp* p, const ProxyStep* passos, int n, int repeat);
/* Passo em vigor (-1 = sem programa ou acabou) e ms desde o comeco do programa. */
int       proxy_udp_step(ProxyUdp* p, uint32_t* ms);

void      proxy_udp_counters(ProxyUdp* p, int of_side, ProxyUdpCounters* c);
void      proxy_udp_clear_counters(ProxyUdp* p);

/* (test_proxy_sdp.c) Reescreve candidato/SDP emitido por 'de_lado' antes de entregar ao outro lado: grava o endereco
 * real de 'de_lado' no proxy e troca pelo endereco do proxy voltado para (1 - de_lado).
 * Em candidato: devolve >0 (tamanho), 0 se ignorado (ex.: IPv6), ou <0 em erro. */
int       proxy_udp_rewrite_candidate(ProxyUdp* p, int of_side, const char* line_in, char* line_out, size_t cap);
int       proxy_udp_rewrite_sdp(ProxyUdp* p, int of_side, const char* sdp_in, char* sdp_out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
