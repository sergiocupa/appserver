//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 4 (motor): o motor das sessoes (conexao WebRTC e sessao direta). Um motor tem:
//    - uma thread de rede (thread_create do xplatbase) que espera, num poll so, todos os sockets
//      das suas sessoes (UDP e TCP) e o proximo prazo de cada uma. Ela so le datagramas e pedacos
//      TCP, aceita conexoes TCP e acorda sessoes: nao roda protocolo;
//    - o trabalho de cada sessao (ICE, DTLS, SCTP, SRTP, RTP, RTCP, ritmo, canal de controle) em
//      tarefas no pool de threads do xplatbase, uma tarefa por vez por sessao (a ordem dos pacotes
//      se mantem; sessoes diferentes rodam em paralelo). Os datagramas vao da thread de rede para a
//      sessao em buffers reaproveitados: nada e alocado por pacote;
//    - a fila de eventos para a aplicacao (RingQueue de varios produtores). Os callbacks das
//      sessoes rodam SO dentro de wrtc_engine_events, na thread que a chamou: nenhuma thread
//      nossa chama codigo da aplicacao.
//  Um servidor pode ter um motor so ou varios (um por nucleo de rede); cada sessao e de um motor.
//  O motor nao conhece os tipos das sessoes: elas se ligam por engine/wrtc_engine_peer.h.

#ifndef WRTC_ENGINE_H
#define WRTC_ENGINE_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcEngine WrtcEngine;

typedef struct WrtcEngineConfig
{
    int capacity_events;               /* potencia de 2; 0 = 8192 */
    int buffers;                          /* datagramas em transito da rede para as sessoes; 0 = 4096 */
} WrtcEngineConfig;

typedef struct WrtcEngineCounters
{
    long long datagrams,                 /* lidos dos sockets */
              no_buffer,                 /* descartados: todos os buffers em uso */
              queue_full,                 /* descartados: a sessao nao acompanhou */
              tasks,                    /* tarefas de sessao no pool */
              events,                    /* entregues */
              wraps,                     /* do laco da thread de rede */
              buffers, buffers_free;    /* de datagrama: no total e livres agora */
} WrtcEngineCounters;

WrtcEngine* wrtc_engine_create(const WrtcEngineConfig* c);
/* Fecha as sessoes que ainda existirem (os ponteiros deixam de valer), para a thread de rede e
 * espera as tarefas no pool. Nao chame de dentro de um callback. */
void       wrtc_engine_destroy(WrtcEngine* m);
/* Entrega os eventos pendentes, chamando o callback de cada sessao NESTA thread. Espera ate
 * espera_ms pelo primeiro (0 = nao espera, -1 = ate chegar ou wrtc_engine_wake). Devolve
 * quantos entregou. */
int        wrtc_engine_events(WrtcEngine* m, int wait_ms);
/* Faz um wrtc_engine_events que esta esperando voltar (para encerrar o laco da aplicacao). */
void       wrtc_engine_wake(WrtcEngine* m);
/* Copia dos contadores (lidos com atomico: eles mudam em outras threads). */
int        wrtc_engine_counters(WrtcEngine* m, WrtcEngineCounters* output);
/* Id da thread de rede (wrtc_thread_id), para conferencia. */
uint64_t   wrtc_engine_thread(const WrtcEngine* m);

#ifdef __cplusplus
}
#endif

#endif
