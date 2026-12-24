//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Conexao HTTP sobre o reator. Ver http_connection.h.
//
//  Quem tem a vez de despachar requisicoes de uma conexao, em cada momento, e UM so:
//    - a tarefa de leitura, enquanto a conexao nao esta Ocupada e a fila esta vazia;
//    - a rota longa em andamento (Ocupada = true); o que chega nesse meio tempo entra na fila;
//    - a continuacao (tarefa do pool) que, terminada a longa, esvazia a fila em ordem.
//  Assim as respostas saem na ordem das requisicoes, que e o que o HTTP/1.1 exige.

#include "http_connection.h"
#include "appserver_log.h"
#include "../server_type.h"
#include "http_parser.h"
#include "http_response.h"
#include "http_ws.h"
#include "http_channel.h"
#include "atomics.h"
#include "../utils/lane.h"
#include <stdio.h>
#include <string.h>

static void dispatch(AppClientInfo* c, Message* msg);

// ---- fila de requisicoes esperando a vez (sob c->Lock) ------------------------------------

static void queue_put(AppClientInfo* c, Message* m)
{
    if (c->QueueCount == c->QueueCap)
    {
        int cap = c->QueueCap ? c->QueueCap * 2 : 8;
        Message** n = (Message**)memop_calloc_raw((uint64)cap, sizeof(Message*));
        for (int i = 0; i < c->QueueCount; i++) n[i] = c->Queue[(c->QueueHead + i) % c->QueueCap];
        if (c->Queue) memop_free_raw(c->Queue);
        c->Queue = n; c->QueueCap = cap; c->QueueHead = 0;
    }
    c->Queue[(c->QueueHead + c->QueueCount) % c->QueueCap] = m;
    c->QueueCount++;
}

static Message* queue_take(AppClientInfo* c)
{
    if (c->QueueCount == 0) return 0;
    Message* m = c->Queue[c->QueueHead];
    c->QueueHead = (c->QueueHead + 1) % c->QueueCap;
    c->QueueCount--;
    return m;
}

// ---- rota longa ---------------------------------------------------------------------------

typedef struct { AppClientInfo* C; Message* M; } LongCall;

static void continue_queue(void* arg);

static void run_long(void* arg)
{
    LongCall* l = (LongCall*)arg;
    AppClientInfo* c = l->C;
    if (c->IsConnected) c->Server->Dispatch(l->M);
    message_release(l->M);
    memop_free_raw(l);
    // A fila anda na pista normal: as proximas requisicoes costumam ser curtas.
    if (!net_submit(c->Net, continue_queue, c)) continue_queue(c);
}

// Terminada uma longa: despacha o que ficou na fila, em ordem; vazia, a leitura volta.
static void continue_queue(void* arg)
{
    AppClientInfo* c = (AppClientInfo*)arg;
    NetConnection* net = c->Net;
    for (;;)
    {
        thread_mutex_lock_inline(&c->Lock);
        Message* m = queue_take(c);
        HttpStatusCode error_status = HTTP_STATUS_NONE;
        if (!m)
        {
            c->Busy = false;
            error_status = c->PendingParserError;
            c->PendingParserError = HTTP_STATUS_NONE;
        }
        thread_mutex_unlock_inline(&c->Lock);
        if (!m)
        {
            // A recusa ocupa a posicao da requisicao invalida, depois de todas as anteriores.
            // Nunca retomar a leitura de um parser que ja recusou o enquadramento.
            if (error_status != HTTP_STATUS_NONE) appclient_reject(c, error_status);
            else net_resume_read(net);
            break;
        }
        if (!c->IsConnected) { message_release(m); continue; }
        // aqui ja e uma tarefa do pool: so a LONGA sai para a pista dela
        if (c->Server->Classify && c->Server->Classify(m) == ROUTE_LONG) { dispatch(c, m); break; }
        c->Server->Dispatch(m);
        message_release(m);
    }
    // A conexao permanece ocupada tambem durante a continuacao: um half-close do cliente
    // nao pode fechar o socket entre a resposta da longa e a fila (ou recusa) pendente.
    net_add_busy(net, -1);
    net_release(net);   // a referencia tomada quando a longa comecou
}

// Pista longa: criada na primeira rota longa. Servidor sem rota longa nao paga as threads.
bool http_long_lane(AppServerInfo* s, void (*fn)(void*), void* arg)
{
    Lane* p = s->LongLane;
    if (!p)
    {
        thread_mutex_lock_inline(&s->ClientsLock);
        if (!s->LongLane) s->LongLane = lane_create(s->Config.LongWorkers > 0 ? s->Config.LongWorkers : 16);
        p = s->LongLane;
        thread_mutex_unlock_inline(&s->ClientsLock);
    }
    return p && lane_submit(p, fn, arg);
}

static void dispatch(AppClientInfo* c, Message* msg)
{
    AppServerInfo* s = c->Server;
    int mode = s->Classify ? s->Classify(msg) : ROUTE_SHORT;
    // LENTA so precisa sair do REATOR (no modo sincrono ele e quem esta despachando); numa
    // tarefa do pool ela roda ali mesmo.
    if (mode == ROUTE_SLOW && !net_in_reactor()) mode = ROUTE_SHORT;
    if (mode != ROUTE_SHORT)
    {
        thread_mutex_lock_inline(&c->Lock);
        c->Busy = true;
        thread_mutex_unlock_inline(&c->Lock);
        net_pause_read(c->Net);
        net_add_busy(c->Net, +1);   // em andamento: nao fecha por ociosidade
        net_hold(c->Net);      // ate a continuacao terminar

        LongCall* l = (LongCall*)memop_alloc_raw(sizeof(LongCall));
        l->C = c; l->M = msg;
        bool ok;
        if (mode == ROUTE_LONG) ok = http_long_lane(s, run_long, l);
        else ok = net_submit(c->Net, run_long, l);   // LENTA: fora do reator, nos leitores
        if (!ok) run_long(l);
        return;
    }
    s->Dispatch(msg);
    message_release(msg);
}

// ---- callbacks do parser ------------------------------------------------------------------

static void on_message(void* ctx, Message* msg)
{
    AppClientInfo* c = (AppClientInfo*)ctx;
    msg->Client = c;
    thread_mutex_lock_inline(&c->Lock);
    bool waiting = c->Busy || c->QueueCount > 0;
    if (waiting) queue_put(c, msg);
    thread_mutex_unlock_inline(&c->Lock);
    if (!waiting) dispatch(c, msg);
}

static void on_error(void* ctx, HttpStatusCode st)
{
    AppClientInfo* c = (AppClientInfo*)ctx;
    net_pause_read(c->Net);
    thread_mutex_lock_inline(&c->Lock);
    bool waiting = c->Busy || c->QueueCount > 0;
    if (waiting && c->PendingParserError == HTTP_STATUS_NONE) c->PendingParserError = st;
    thread_mutex_unlock_inline(&c->Lock);
    if (!waiting) appclient_reject(c, st);
}

// ---- NetProtocol -------------------------------------------------------------------------

static void* con_open(NetConnection* n, void* ctx_srv)
{
    AppServerInfo* s = (AppServerInfo*)ctx_srv;
    AppClientInfo* c = (AppClientInfo*)memop_calloc_raw(1, sizeof(AppClientInfo));
    if (!c) return 0;
    c->Server = s;
    c->Net = n;
    c->Handle = (void*)(intptr_t)net_id(n);
    c->IsConnected = true;
    const char* l = net_local(n); const char* r = net_remote(n);
    string_init(&c->LocalHost);  string_appends(&c->LocalHost, l, (int)strlen(l), 0, (int)strlen(l));
    string_init(&c->RemoteHost); string_appends(&c->RemoteHost, r, (int)strlen(r), 0, (int)strlen(r));
    thread_mutex_init_inline(&c->Lock);
    HttpParserLimits limits = http_parser_limits(&s->Config);
    c->Parser = http_parser_create(&limits, on_message, on_error, c);

    thread_mutex_lock_inline(&s->ClientsLock);
    appclient_list_add(s->Clients, c);
    thread_mutex_unlock_inline(&s->ClientsLock);
    return c;
}

// WebSocket: cada mensagem completa vai ao parser (mensagens AOTP); controle (ping, close)
// e respondido direto na conexao.
static void ws_message(void* ctx, const byte* d, int64 n)
{
    AppClientInfo* c = (AppClientInfo*)ctx;
    if (n > 0) http_parser_feed(c->Parser, d, (int)n);
}

static void ws_responder(void* ctx, const byte* q, int n)
{
    net_send(((AppClientInfo*)ctx)->Net, q, n);
}

static void con_receive(NetConnection* n, const byte* d, int k)
{
    AppClientInfo* c = (AppClientInfo*)net_context(n);
    if (!c->IsConnected || c->InChannel) return;   // fluxo SSE: o cliente nao manda mais nada util
    if (!c->IsWebSocketMode)
    {
        http_parser_feed(c->Parser, d, k);
        return;
    }
    if (!c->Ws) c->Ws = http_ws_create(c->Server->Config.MaxBodyBytes, ws_message, c);
    if (!c->Ws || !http_ws_receive(c->Ws, d, k, ws_responder)) net_close(n, true);
}

static void con_close(NetConnection* n)
{
    AppClientInfo* c = (AppClientInfo*)net_context(n);
    c->IsConnected = false;
    http_channel_connection_lost(c);
    AppServerInfo* s = c->Server;
    thread_mutex_lock_inline(&s->ClientsLock);
    appclient_list_remove(s->Clients, c);
    thread_mutex_unlock_inline(&s->ClientsLock);
}

static void con_release(void* ctx)
{
    AppClientInfo* c = (AppClientInfo*)ctx;
    Message* m;
    while ((m = queue_take(c)) != 0) message_release(m);
    if (c->Queue) memop_free_raw(c->Queue);
    if (c->Parser) http_parser_destroy(c->Parser);
    if (c->Ws) http_ws_destroy(c->Ws);
    if (c->LocalHost.Content)  string_release_data(&c->LocalHost);
    if (c->RemoteHost.Content) string_release_data(&c->RemoteHost);
    thread_mutex_destroy_inline(&c->Lock);
    memop_free_raw(c);
}

static int con_tick(void* ctx_srv) { return http_channel_tick((AppServerInfo*)ctx_srv); }

// O cliente fechou o envio. Numa conexao que virou fluxo SSE isso e o fim: ninguem mais le
// o fluxo. Fecha ja, em vez de descobrir so no proximo evento (ou heartbeat) que falhar.
static void con_read_end(NetConnection* n)
{
    AppClientInfo* c = (AppClientInfo*)net_context(n);
    if (!c->InChannel) return;   // requisicao comum: a resposta ainda sai (half-close e valido)
    http_channel_connection_lost(c);
    net_close(n, false);
}

static const NetProtocol g_proto = { con_open, con_receive, con_close, con_release, con_tick, con_read_end };

const NetProtocol* http_connection_protocol(void) { return &g_proto; }

// ---- envio --------------------------------------------------------------------------------

void appclient_send(AppClientInfo* cli, byte* content, int length, bool is_websocket)
{
    if (!cli || length <= 0) return;
    if (!is_websocket) { net_send(cli->Net, content, length); return; }
    // quadro de texto do SERVIDOR: sem mascara (o antigo mascarava; o RFC proibe)
    ResourceBuffer q; resource_buffer_init(&q);
    http_ws_frame(&q, HTTP_WS_TEXT, content, length);
    net_send(cli->Net, q.Data, q.Length);
    resource_buffer_release(&q, true);
}

bool appclient_send_file(AppClientInfo* cli, const char* path_text, int64 start_pos, int64 length)
{
    if (!cli) return false;
    if (net_send_file(cli->Net, path_text, start_pos, length)) return true;
    net_close(cli->Net, false);
    return false;
}

void appclient_reject(AppClientInfo* cli, HttpStatusCode status)
{
    char r[256];
    int n = http_response_refusal(r, sizeof(r), status);
    if (n > 0) net_send(cli->Net, r, n);
    if (cli->Server && cli->Server->Config.LogRequests)
        app_log(APPLOG_INFO, "server", NULL, NULL, "RESPONSE | Client: %d | Status: %d (connection closed)\n", (int)(intptr_t)cli->Handle, (int)status);
    // Escoa, fecha o envio e drena o que o cliente ainda manda: fechar com dado nao lido vira
    // RST e o cliente perde a propria resposta de erro (medido com o 431).
    net_close(cli->Net, true);
}

int appclient_count(void) { return net_connections_total(); }

void appclient_for_each(AppServerInfo* s, void (*fn)(AppClientInfo*, void*), void* arg)
{
    thread_mutex_lock_inline(&s->ClientsLock);
    for (int i = 0; i < s->Clients->Count; i++) fn(s->Clients->Items[i], arg);
    thread_mutex_unlock_inline(&s->ClientsLock);
}
