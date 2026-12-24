//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  CAMADA 2 (HTTP): canal de eventos (SSE) sobre uma conexao.
//
//  Substitui o SSE escrito a mao nos controllers (send() cru no socket, cabecalho montado
//  na mao). O canal usa o formatador unico e a fila de saida da conexao: escrever num
//  cliente lento nao bloqueia quem publica, e um cliente que nao le cai ao passar do limite
//  da fila, em vez de segurar memoria sem fim.
//
//  Dois usos:
//    - canal do handler (app_channel_sse numa rota longa): vive enquanto o handler roda; ao
//      retornar, o despacho fecha o canal e a conexao;
//    - canal de assinatura (topicos, app_subscribe): destacado da requisicao, sobrevive ao
//      handler, que ja retornou. Nao ocupa thread nenhuma: so a conexao aberta no reator.
//
//  Heartbeat: a cada Config.SseHeartbeatMs sem evento, um comentario SSE (": \n\n"). Mantem
//  proxies sem cortar a conexao ociosa e descobre cliente que sumiu (o envio falha).

#include "http_channel.h"
#include "http_response.h"
#include "http_connection.h"
#include "../net/net_server.h"
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
  static long long now_ms(void) { return (long long)GetTickCount64(); }
#else
  #include <time.h>
  static long long now_ms(void)
  {
      struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
      return (long long)t.tv_sec * 1000LL + t.tv_nsec / 1000000;
  }
#endif

struct AppChannel
{
    NetConnection*        Net;
    AppClientInfo*     Cli;
    AppServerInfo*     Srv;
    volatile int       Dead;          // a conexao caiu ou um envio falhou
    volatile long long LastSend;
    struct AppChannel   *Next, *Prev;     // lista do servidor (ChannelsLock)
};

static void channel_list_remove(AppServerInfo* s, AppChannel* k)
{
    if (k->Prev) k->Prev->Next = k->Next; else s->Channels = k->Next;
    if (k->Next) k->Next->Prev = k->Prev;
    k->Next = k->Prev = 0;
}

AppChannel* app_channel_sse(Message* request)
{
    if (!request || !request->Client || !request->Client->Net) return 0;
    AppClientInfo* c = request->Client;
    AppServerInfo* s = c->Server;

    ResourceBuffer b; resource_buffer_init(&b);
    http_response_sse(&b, s ? s->Config.AgentName : 0);
    bool ok = net_send(c->Net, b.Data, b.Length);
    resource_buffer_release(&b, true);
    request->StreamHandled = true;   // a resposta e o proprio fluxo: o despacho nao manda outra
    if (!ok) return 0;

    AppChannel* k = (AppChannel*)memop_calloc_raw(1, sizeof(AppChannel));
    if (!k) return 0;
    k->Net = c->Net; k->Cli = c; k->Srv = s;
    k->LastSend = now_ms();
    net_hold(k->Net);
    net_add_busy(k->Net, +1);   // canal aberto: a conexao nao e fechada por ociosidade

    thread_mutex_lock_inline(&s->ChannelsLock);
    k->Next = s->Channels; if (s->Channels) s->Channels->Prev = k; s->Channels = k;
    c->Channel = k;
    c->InChannel = true;        // o que o cliente ainda mandar nesta conexao e ignorado
    thread_mutex_unlock_inline(&s->ChannelsLock);

    request->Channel = k;
    net_request_tick(k->Net);   // agora ha canal: o reator agenda o heartbeat
    return k;
}

void http_channel_detach(Message* request)
{
    if (request) request->Channel = 0;   // o despacho nao fecha: quem guardou o canal fecha
}

bool app_channel_active(AppChannel* k) { return k && !k->Dead; }

static bool send_raw(AppChannel* k, const void* d, int n)
{
    if (k->Dead) return false;
    if (!net_send(k->Net, d, n)) { k->Dead = 1; return false; }
    k->LastSend = now_ms();
    return true;
}

// "event: <nome>\n" (opcional) + uma linha "data: " por linha de 'dados' + linha em branco.
void http_channel_format(ResourceBuffer* b, const char* name, const char* data)
{
    if (name && name[0]) resource_buffer_append_format(b, "event: %s\n", name);
    const char* p = data ? data : "";
    for (;;)
    {
        const char* nl = strchr(p, '\n');
        int n = nl ? (int)(nl - p) : (int)strlen(p);
        resource_buffer_append_string(b, "data: ");
        if (n > 0) resource_buffer_append(b, (byte*)p, n);
        resource_buffer_append_string(b, "\n");
        if (!nl) break;
        p = nl + 1;
    }
    resource_buffer_append_string(b, "\n");
}

bool http_channel_send_ready(AppChannel* k, const byte* d, int n)
{
    return k && send_raw(k, d, n);
}

bool app_channel_event(AppChannel* k, const char* name, const char* data)
{
    if (!k || k->Dead) return false;
    ResourceBuffer b; resource_buffer_init(&b);
    http_channel_format(&b, name, data);
    bool ok = send_raw(k, b.Data, b.Length);
    resource_buffer_release(&b, true);
    return ok;
}

void app_channel_close(AppChannel* k)
{
    if (!k) return;
    AppServerInfo* s = k->Srv;
    thread_mutex_lock_inline(&s->ChannelsLock);
    channel_list_remove(s, k);
    if (k->Cli && k->Cli->Channel == k) k->Cli->Channel = 0;
    thread_mutex_unlock_inline(&s->ChannelsLock);

    net_close(k->Net, true);   // SSE nao tem Content-Length: o fim do fluxo e o fim da conexao
    net_add_busy(k->Net, -1);
    net_release(k->Net);
    memop_free_raw(k);
}

void http_channel_connection_lost(AppClientInfo* c)
{
    AppServerInfo* s = c->Server;
    thread_mutex_lock_inline(&s->ChannelsLock);
    if (c->Channel) c->Channel->Dead = 1;
    thread_mutex_unlock_inline(&s->ChannelsLock);
}

int http_channel_tick(AppServerInfo* s)
{
    int hb = s->Config.SseHeartbeatMs;
    if (hb <= 0) return -1;
    long long now = now_ms();
    long long next_due = -1;   // ms ate o proximo heartbeat devido
    static const char comment[] = ": \n\n";
    thread_mutex_lock_inline(&s->ChannelsLock);
    for (AppChannel* k = s->Channels; k; k = k->Next)
    {
        if (k->Dead) continue;
        if (now - k->LastSend >= hb) send_raw(k, comment, (int)sizeof(comment) - 1);
        long long remaining = k->LastSend + hb - now;
        if (remaining < 0) remaining = 0;
        if (next_due < 0 || remaining < next_due) next_due = remaining;
    }
    thread_mutex_unlock_inline(&s->ChannelsLock);
    return next_due < 0 ? -1 : (int)(next_due > 0x7fffffff ? 0x7fffffff : next_due);
}
