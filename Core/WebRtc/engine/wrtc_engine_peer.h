//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 4 (motor): o que o motor e uma sessao dividem (a conexao WebRTC e a sessao
//  direta). Nao e API para a aplicacao.
//
//  Vida de uma sessao no motor (WrtcEnginePeer, embutida no comeco da sessao):
//    - referencias: a da aplicacao, a de cada tarefa no pool, a de cada evento na fila, a de cada
//      comando na fila do motor e a do temporizador armado. Na ultima, ops->libera;
//    - os sockets sao lidos so pela thread de rede; o envio sai da tarefa da sessao (sendto/send
//      em threads diferentes no mesmo socket e seguro);
//    - o que chega vai para a fila 'entrada' da sessao em WrtcDatagrama (buffers do motor,
//      devolvidos com wrtc_engine_give_back): datagrama UDP, pedaco de fluxo TCP, fim de fluxo TCP
//      (o motor para de esperar aquele socket) ou conexao TCP aceita (o WrtcTcp* vai em d->d e
//      passa a ser da sessao);
//    - agendamento: 'pedidos' conta os pedidos; quem leva de 0 para 1 poe a tarefa no pool, e a
//      tarefa repete enquanto chegarem pedidos durante a volta (uma tarefa por vez por sessao);
//    - eventos: a sessao monta o seu evento (memoria dela) e o poe na fila com wrtc_engine_event;
//      o motor so guarda o ponteiro e chama ops->entrega na thread da aplicacao e ops->descarta
//      depois (ou sem entregar, se a sessao ja fechou ou o motor foi destruido);
//    - fechar: a sessao pede wrtc_engine_remove (espera a thread de rede soltar os sockets e o
//      temporizador) e wrtc_engine_wait_task (espera a tarefa em andamento acabar).
//  Para fechar um socket que o motor espera, a sessao tira ele antes com wrtc_engine_change_sockets.

#ifndef WRTC_ENGINE_PEER_H
#define WRTC_ENGINE_PEER_H

#include "engine/wrtc_engine.h"
#include "base/wrtc_udp.h"
#include "base/wrtc_tcp.h"
#include "atomics.h"
#include "ring_queue.h"
#include "thread_handler.h"
#include "thread_wait.h"

#define WRTC_DG_MAX          1600         /* buffer de um datagrama (MTU com folga) ou pedaco TCP */
#define WRTC_INPUT_CAP     512          /* datagramas esperando a tarefa da sessao */
#define WRTC_ENGINE_MAX_UDP   8            /* sockets UDP por sessao (as bases do ICE) */
#define WRTC_ENGINE_MAX_TCP   4            /* sockets TCP por sessao (fluxo ou escuta) */

/* O que chegou (WrtcDatagrama.tipo). */
enum
{
    WRTC_DG_UDP = 0,                      /* datagrama: base = indice do socket UDP */
    WRTC_DG_TCP,                          /* pedaco do fluxo: base = indice do socket TCP */
    WRTC_DG_TCP_END,                      /* fim do fluxo ou erro (n = 0): o motor parou de esperar */
    WRTC_DG_TCP_NEW                      /* conexao aceita na escuta 'base': WrtcTcp* em d (memcpy) */
};

typedef struct WrtcDatagrama
{
    uint8_t      type;
    int          base;
    uint16_t     n;
    WrtcAddress origin;
    uint8_t      d[WRTC_DG_MAX];
} WrtcDatagrama;

typedef struct WrtcEnginePeer WrtcEnginePeer;

/* O motor chama a sessao por aqui. */
typedef struct WrtcEngineOps
{
    void (*task)(WrtcEnginePeer* p);                  /* a volta da sessao (no pool) */
    void (*deliver)(WrtcEnginePeer* p, void* event);   /* callback, na thread da aplicacao */
    void (*drop)(WrtcEnginePeer* p, void* event);  /* libera o evento (entregue ou nao) */
    void (*release)(WrtcEnginePeer* p);                  /* memoria, na ultima referencia */
    int  (*alive)(WrtcEnginePeer* p);                    /* 0 depois que a aplicacao fechou */
    void (*do_close)(WrtcEnginePeer* p);                   /* wrtc_engine_destroy fechando o que sobrou */
} WrtcEngineOps;

struct WrtcEnginePeer
{
    WrtcEngine*          m;
    const WrtcEngineOps* ops;
    WrtcUdp*            socks[WRTC_ENGINE_MAX_UDP];
    int                 n_socks;
    WrtcTcp*            tcp[WRTC_ENGINE_MAX_TCP];
    uint8_t             tcp_listen[WRTC_ENGINE_MAX_TCP];   /* 1 = socket de escuta (aceita conexoes) */
    int                 n_tcp;
    WrtcUdp*            new_socks[WRTC_ENGINE_MAX_UDP];
    int                 n_new_socks;
    WrtcTcp*            new_tcp[WRTC_ENGINE_MAX_TCP];
    uint8_t             new_listen[WRTC_ENGINE_MAX_TCP];
    int                 n_new_tcp;
    RingQueue           input;          /* WrtcDatagrama*: da thread de rede para a tarefa */
    void*               input_buf;
    xatomic_int         requests;
    xatomic_int         ref;
    xatomic_int         deadline_pending;
    xatomic_int64       deadline;            /* us; INT64_MAX = sem prazo */
    xatomic_uint32      removed;         /* a thread de rede ja soltou (resposta ao REMOVE); acquire/release */
    xatomic_uint32      swapped_socks;     /* resposta ao TROCA_SOCKS; acquire/release */
    xatomic_uint32      waiting;        /* quem fecha ou troca sockets esta dormindo em 'espera' */
    xwait_t             wait_obj;
    /* so a thread de rede */
    uint32_t            timer;
    int                 registered;
    struct WrtcEnginePeer* next_list;    /* lista do motor (trava do motor) */
};

/* Prepara a ponta (referencia da aplicacao = 1, fila de entrada). WRTC_OK ou erro de memoria. */
int   wrtc_engine_peer_init(WrtcEnginePeer* p, WrtcEngine* m, const WrtcEngineOps* ops);
/* Desfaz o _inicia (no ops->libera da sessao). */
void  wrtc_engine_peer_finish(WrtcEnginePeer* p);
int   wrtc_engine_register(WrtcEngine* m, WrtcEnginePeer* p);            /* a thread de rede passa a ler os sockets */
void  wrtc_engine_remove(WrtcEngine* m, WrtcEnginePeer* p);              /* espera a thread de rede soltar */
/* Troca o conjunto de sockets esperados (UDP e TCP) e espera a thread de rede aplicar. Os que
 * sairam podem ser fechados depois que isto volta. */
void  wrtc_engine_change_sockets(WrtcEngine* m, WrtcEnginePeer* p, WrtcUdp* const* udp, int n_udp,
                               WrtcTcp* const* tcp, const uint8_t* listener, int n_tcp);
void  wrtc_engine_schedule(WrtcEnginePeer* p);                            /* roda a tarefa da sessao no pool */
void  wrtc_engine_wait_task(WrtcEnginePeer* p);                     /* ate nao haver tarefa agendada nem rodando */
void  wrtc_engine_deadline(WrtcEnginePeer* p, uint64_t deadline_us);          /* UINT64_MAX = sem prazo */
void  wrtc_engine_give_back(WrtcEngine* m, WrtcDatagrama* d);
void  wrtc_engine_drain(WrtcEnginePeer* p);                           /* devolve o que esta na entrada */
/* Poe o evento na fila (so o ponteiro). 0 se a fila estava cheia: o evento continua da sessao. */
int   wrtc_engine_event(WrtcEnginePeer* p, void* event);
void  wrtc_engine_take(WrtcEnginePeer* p);                              /* +1 referencia */
void  wrtc_engine_release(WrtcEnginePeer* p);                             /* -1; na ultima, ops->libera */

#endif
