//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  CAMADA 0 (plataforma): espera por prontidao de MUITOS sockets numa thread so.
//
//  E a unica peca do servidor que conhece epoll/WSAPoll. Acima dela (net_servidor, o
//  reator) nada sabe de sistema operacional:
//
//      Linux    epoll + eventfd para acordar
//      Windows  WSAPoll + socket UDP de loopback para acordar
//      outros   poll() + pipe para acordar
//
//  Regras de uso:
//    - net_poll_set / net_poll_remove / net_poll_wait: SO a thread do reator.
//      Quem esta em outra thread (uma tarefa do pool) pede a mudanca ao reator por uma
//      fila e chama net_poll_wake -- essa sim pode ser chamada de qualquer thread.
//    - Interesse 0 = DESARMADO: o socket continua registrado, mas nada e reportado, nem
//      fechamento nem erro. E o que garante "uma tarefa por conexao por vez": o reator
//      desarma antes de entregar a conexao ao pool e so rearma quando a tarefa devolve.
//    - Por nivel (level-triggered): enquanto houver dado nao lido, o evento se repete.

#ifndef APPSERVER_NET_POLL_H
#define APPSERVER_NET_POLL_H

#include "../utils/net_compat.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

    // interesse (entrada)
    #define NET_POLL_READ       1u
    #define NET_POLL_WRITE  2u

    // eventos (saida): os dois acima e mais
    #define NET_POLL_END       4u   // o outro lado fechou, ou erro no socket

    typedef struct NetPoll NetPoll;

    typedef struct
    {
        void*    Data;      // o que foi passado em net_poll_set
        unsigned Events;   // NET_POLL_READ | NET_POLL_WRITE | NET_POLL_END
    }
    NetPollEvent;

    NetPoll* net_poll_create(void);
    void     net_poll_destroy(NetPoll* p);

    // Registra o socket ou troca o interesse dele (acrescenta se ainda nao estava).
    bool     net_poll_set(NetPoll* p, SOCKET s, unsigned interest, void* user_data);
    void     net_poll_remove(NetPoll* p, SOCKET s);

    // Espera ate timeout_ms (-1 = sem limite). Devolve quantos eventos escreveu em ev
    // (0 = acordado por net_poll_wake ou tempo esgotado; nunca negativo).
    int      net_poll_wait(NetPoll* p, NetPollEvent* ev, int max, int timeout_ms);

    // Faz um net_poll_wait em andamento (ou o proximo) voltar ja. Qualquer thread.
    // Varias chamadas seguidas viram um acordar so.
    void     net_poll_wake(NetPoll* p);

#ifdef __cplusplus
}
#endif

#endif  // APPSERVER_NET_POLL_H
