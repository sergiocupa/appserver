//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  CAMADA 1 (transporte): servidor TCP com UM reator e tarefas no pool.
//
//  Uma unica thread (o reator) espera por TODAS as conexoes com net_poll. Quando chegam
//  bytes numa conexao, o reator a DESARMA e entrega uma tarefa ao pool; a tarefa le o que
//  houver (sem bloquear), passa ao protocolo e devolve a conexao ao reator, que a rearma.
//  Consequencias:
//
//    - conexao parada (keep-alive, SSE esperando evento, cliente lento) nao custa thread;
//    - nunca ha duas tarefas da mesma conexao ao mesmo tempo: o protocolo recebe os bytes
//      em ordem, sem lock proprio para isso;
//    - escrever e de qualquer thread (net_send): o que o socket nao aceita na hora vai
//      para a fila da conexao, e o reator escoa quando o socket deixa;
//    - so o reator mexe no conjunto do poll; os outros pedem por uma fila + net_poll_wake.
//
//  Nao sabe nada de HTTP: quem interpreta os bytes e o NetProtocol (a camada 2).

#ifndef APPSERVER_NET_SERVER_H
#define APPSERVER_NET_SERVER_H

#include <stdbool.h>
#include "xplatbase.h"
#include "thread_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

    typedef struct NetServer NetServer;
    typedef struct NetConnection  NetConnection;

    typedef struct
    {
        // Conexao aceita. Devolve o contexto do protocolo para ela (0 = recusa e fecha).
        // Roda no reator: nao pode bloquear.
        void* (*OnOpen)(NetConnection* c, void* server_ctx);

        // Bytes recebidos. Roda numa tarefa do pool, NUNCA em paralelo com outra chamada
        // da mesma conexao. Pode chamar net_send, net_close, net_pause_read.
        void  (*OnReceive)(NetConnection* c, const byte* data, int n);

        // A conexao acabou (o outro lado fechou, erro, ociosidade ou net_close). Chamado uma
        // vez, no reator, depois da ultima OnReceive. Quem ainda segura a conexao
        // (net_hold) continua podendo chamar net_send -- que so devolve false.
        void  (*OnClose)(NetConnection* c);

        // Ninguem mais usa a conexao: libera o contexto. Ultima chamada; qualquer thread.
        void  (*OnRelease)(void* ctx);

        // Relogio do protocolo (heartbeat de canais...): no reator, nao pode bloquear. Devolve
        // em quantos ms precisa ser chamado de novo, ou -1 se nao precisa (ate net_request_tick).
        // O reator NAO acorda periodicamente: so no prazo que alguem pediu. Pode ser 0.
        int   (*OnTick)(void* server_ctx);

        // O outro lado fechou o envio (recv devolveu 0). A conexao ainda escoa o que esta na
        // fila e termina o que esta em andamento antes de fechar; o protocolo que sabe que nao
        // ha mais nada a esperar (um fluxo SSE) pode fechar ja. No reator. Pode ser 0.
        void  (*OnReadEnd)(NetConnection* c);
    }
    NetProtocol;

    typedef struct
    {
        int         Port;            // 0 = o sistema escolhe (testes); ver net_server_port
        int         MaxConnections;      // acima disso, a conexao nova recebe FullRefusal e fecha
        int         IdleMs;         // sem bytes chegando nem nada em andamento: fecha
        int64       MaxOutputQueue;     // bytes na fila de uma conexao; acima, ela e fechada
        ThreadPool* Pool;             // 0 = pool global
        const char* FullRefusal;      // resposta crua para a conexao acima do limite (pode ser 0)
        int         MaxInlinePerTurn; // conexoes que o proprio reator atende por volta (0 = 1); o resto vai ao pool
    }
    NetConfig;

    NetServer* net_server_create(const NetConfig* cfg, const NetProtocol* proto, void* server_ctx);
    void         net_server_stop(NetServer* s);    // fecha tudo e espera o reator sair
    // After stopping and releasing protocol-held connections, waits for tasks/references and frees.
    void         net_server_destroy(NetServer* s);
    int          net_server_port(NetServer* s);
    int          net_server_connections(NetServer* s);

    // Diagnostico: quantas leituras foram feitas no modo sincrono (no proprio reator) e
    // quantas viraram tarefa no pool (modo paralelo, por demanda).
    void         net_server_counters(NetServer* s, long long* inline_count, long long* task_count);

    // Diagnostico: quantas vezes o envio passou do orcamento do reator e foi para uma tarefa
    // de envio no pool (arquivo ou resposta grande).
    long long    net_server_flushes(NetServer* s);

    // ---- conexao ---------------------------------------------------------------------
    void*       net_context(NetConnection* c);
    const char* net_remote(NetConnection* c);     // "ip:porta" do cliente
    const char* net_local(NetConnection* c);      // "ip:porta" local
    int         net_id(NetConnection* c);          // numero do socket, so para log

    // Copia e envia (ou enfileira). Qualquer thread. false = conexao fechada ou a fila
    // passou de MaxOutputQueue (cliente que nao le: a conexao e fechada).
    bool  net_send(NetConnection* c, const void* data, int n);

    // Envia um trecho de arquivo sem carrega-lo: vai para a fila e sai em blocos, conforme o
    // socket aceita. O arquivo e aberto aqui (false se nao abriu). tam < 0 = ate o fim.
    bool  net_send_file(NetConnection* c, const char* path_text, int64 start_pos, int64 length);

    // Encerra. after_send: escoa a fila, fecha o envio e drena o que o cliente ainda
    // mandar por uns segundos (fechar com dado nao lido vira RST e o cliente perde a resposta).
    void  net_close(NetConnection* c, bool after_send);

    // Pausa: a tarefa atual devolve a conexao SEM rearmar a leitura. Para o protocolo que
    // entregou uma requisicao longa a outra thread e nao quer ler a proxima ainda.
    // net_resume_read (qualquer thread) rearma.
    void  net_pause_read(NetConnection* c);
    void  net_resume_read(NetConnection* c);

    // Algo em andamento na conexao (requisicao longa, canal SSE aberto): ela nao e fechada
    // por ociosidade enquanto o contador for > 0.
    void  net_add_busy(NetConnection* c, int delta);

    // Referencia para quem guarda a conexao fora da tarefa (thread de rota longa, canal).
    void  net_hold(NetConnection* c);
    void  net_release(NetConnection* c);

    // O protocolo passou a precisar do relogio (ex.: abriu um canal com heartbeat): o reator
    // chama OnTick na proxima volta e agenda pelo prazo devolvido. Qualquer thread.
    void  net_request_tick(NetConnection* c);

    // Diagnostico: quantas vezes o reator acordou (parado e sem prazo, nao deve acordar).
    long long net_server_wakeups(NetServer* s);

    // Roda fn no pool de tarefas do servidor (o mesmo das leituras em paralelo): para o
    // protocolo tirar trabalho do reator. Qualquer thread.
    bool  net_submit(NetConnection* c, void (*fn)(void*), void* arg);

    // A thread atual e um reator? (o protocolo decide se pode bloquear ali)
    bool  net_in_reactor(void);

    // Diagnostico: conexoes vivas em todos os servidores do processo.
    int   net_connections_total(void);

#ifdef __cplusplus
}
#endif

#endif  // APPSERVER_NET_SERVER_H
