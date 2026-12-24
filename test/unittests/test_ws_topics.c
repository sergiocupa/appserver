//  Testes do WebSocket incremental (http_ws.c) e dos topicos (app_topic.c).
//
//  WebSocket: o decodificador e alimentado direto, com quadros partidos em pontos ruins.
//  Topicos: servidor de verdade (appserver_create, porta escolhida pelo sistema) e clientes
//  SSE por socket: assinatura recebe o retido e o que vem depois, o fim do topico fecha o
//  fluxo, e 50 assinantes nao custam thread.

#include "../../Core/HttpServer/src/utils/net_compat.h"   // antes de tudo: winsock2 antes do windows.h
#include "tests.h"
#include "atomics.h"   // dependencias proprias do teste; nao da API publica
#include "../../Core/HttpServer/include/appserver.h"
#include "../../Core/HttpServer/src/http/http_ws.h"
#include "../../Core/HttpServer/src/net/net_server.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef _WIN32
  #include <windows.h>
  #include <tlhelp32.h>
  static void sleep_ms(int ms) { Sleep((DWORD)ms); }
  static int threads_of_process(void)
  {
      int n = 0; DWORD pid = GetCurrentProcessId();
      HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
      THREADENTRY32 te; te.dwSize = sizeof(te);
      if (Thread32First(s, &te)) do { if (te.th32OwnerProcessID == pid) n++; } while (Thread32Next(s, &te));
      CloseHandle(s);
      return n;
  }
#else
  #include <time.h>
  #include <sys/stat.h>   // mkdir (pasta web do teste de Range)
  static void sleep_ms(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, 0); }
  static int threads_of_process(void)
  {
      FILE* f = fopen("/proc/self/status", "r"); char l[256]; int n = 0;
      while (f && fgets(l, sizeof(l), f)) if (!strncmp(l, "Threads:", 8)) n = atoi(l + 8);
      if (f) fclose(f);
      return n;
  }
#endif

// =========================================================================================
//  WebSocket
// =========================================================================================

typedef struct { char Msgs[8][256]; int N; byte Resp[256]; int NResp; } CollectWs;

static void ws_msg(void* ctx, const byte* d, int64 n)
{
    CollectWs* c = (CollectWs*)ctx;
    if (c->N < 8) { int k = n < 255 ? (int)n : 255; memcpy(c->Msgs[c->N], d, (size_t)k); c->Msgs[c->N][k] = 0; c->N++; }
}
static void ws_resp(void* ctx, const byte* q, int n)
{
    CollectWs* c = (CollectWs*)ctx;
    if (c->NResp + n <= (int)sizeof(c->Resp)) { memcpy(c->Resp + c->NResp, q, (size_t)n); c->NResp += n; }
}

// Quadro de CLIENTE (mascarado), como o navegador manda.
static int frame_client(byte* out, int fin, int op, const char* data, int n)
{
    static const byte m[4] = { 0x11, 0x22, 0x33, 0x44 };
    int k = 0;
    out[k++] = (byte)((fin ? 0x80 : 0) | op);
    if (n <= 125) out[k++] = (byte)(0x80 | n);
    else { out[k++] = 0x80 | 126; out[k++] = (byte)(n >> 8); out[k++] = (byte)n; }
    memcpy(out + k, m, 4); k += 4;
    for (int i = 0; i < n; i++) out[k + i] = (byte)(data[i] ^ m[i & 3]);
    return k + n;
}

void test_split_and_joined_frames(TestResult* r)
{
    t_start(r);
    CollectWs c; memset(&c, 0, sizeof(c));
    HttpWs* w = http_ws_create(1 << 20, ws_msg, &c);
    byte buf[4096]; int n = 0;
    n += frame_client(buf + n, 1, HTTP_WS_TEXT, "first", 5);
    char big[300]; memset(big, 'g', sizeof(big)); big[299] = 'Z';
    n += frame_client(buf + n, 1, HTTP_WS_TEXT, big, 300);   // tamanho de 16 bits
    // tudo junto, entregue de 1 em 1 byte
    for (int i = 0; i < n; i++) T_ASSERT(r, http_ws_receive(w, buf + i, 1, ws_resp), "refused byte %d", i);
    T_ASSERT(r, c.N == 2, "expected 2 messages, got %d", c.N);
    T_ASSERT(r, !strcmp(c.Msgs[0], "first"), "wrong 1st message: '%s'", c.Msgs[0]);
    T_ASSERT(r, (int)strlen(c.Msgs[1]) == 255 && c.Msgs[1][0] == 'g', "wrong 2nd message");
    // dois quadros num unico pedaco
    c.N = 0; n = 0;
    n += frame_client(buf + n, 1, HTTP_WS_TEXT, "a", 1);
    n += frame_client(buf + n, 1, HTTP_WS_TEXT, "b", 1);
    T_ASSERT(r, http_ws_receive(w, buf, n, ws_resp), "refused two frames together");
    T_ASSERT(r, c.N == 2 && !strcmp(c.Msgs[0], "a") && !strcmp(c.Msgs[1], "b"), "two frames in one recv: got %d", c.N);
    http_ws_destroy(w);
}

void test_fragmented_ping_and_close(TestResult* r)
{
    t_start(r);
    CollectWs c; memset(&c, 0, sizeof(c));
    HttpWs* w = http_ws_create(1 << 20, ws_msg, &c);
    byte buf[512]; int n = 0;
    n += frame_client(buf + n, 0, HTTP_WS_TEXT, "par", 3);      // inicio, FIN=0
    n += frame_client(buf + n, 1, HTTP_WS_PING, "oi", 2);        // controle no meio: permitido
    n += frame_client(buf + n, 1, 0x0, "ts", 2) ;                // continuacao final
    T_ASSERT(r, http_ws_receive(w, buf, n, ws_resp), "refused fragmented + ping");
    T_ASSERT(r, c.N == 1 && !strcmp(c.Msgs[0], "parts"), "wrong reassembled fragmented ('%s', %d)", c.N ? c.Msgs[0] : "", c.N);
    // pong: FIN|0xA, sem mascara, com o mesmo conteudo
    T_ASSERT(r, c.NResp == 4 && c.Resp[0] == 0x8A && c.Resp[1] == 2 && c.Resp[2] == 'o' && c.Resp[3] == 'i', "wrong pong (%d bytes, 0x%02x 0x%02x)", c.NResp, c.Resp[0], c.Resp[1]);

    c.NResp = 0;
    n = frame_client(buf, 1, HTTP_WS_CLOSE, "\x03\xe8", 2);      // close 1000
    T_ASSERT(r, !http_ws_receive(w, buf, n, ws_resp), "close should ask to end the connection");
    T_ASSERT(r, c.NResp == 4 && c.Resp[0] == 0x88 && c.Resp[1] == 2, "close was not answered");
    http_ws_destroy(w);

    // quadro SEM mascara vindo do cliente: invalido pelo RFC
    memset(&c, 0, sizeof(c));
    w = http_ws_create(1 << 20, ws_msg, &c);
    byte without[3] = { 0x81, 0x01, 'x' };
    T_ASSERT(r, !http_ws_receive(w, without, 3, ws_resp), "accepted a client frame without mask");
    http_ws_destroy(w);

    // quadro do servidor: sem mascara
    ResourceBuffer q; resource_buffer_init(&q);
    http_ws_frame(&q, HTTP_WS_TEXT, (const byte*)"ok", 2);
    T_ASSERT(r, q.Length == 4 && (q.Data[1] & 0x80) == 0, "the server frame came out masked");
    resource_buffer_release(&q, true);
}

// =========================================================================================
//  Topicos, com servidor de verdade
// =========================================================================================

static AppServerInfo* g_srv;

// GET /api/assina/<topico>
static Element* route_subscribe(Message* m)
{
    char top[64] = { 0 };
    if (m->Route.Count > 0)
    {
        StringX* u = (StringX*)m->Route.Items[m->Route.Count - 1];
        int n = u->Length < 63 ? (int)u->Length : 63;
        memcpy(top, u->Content, (size_t)n);
    }
    app_subscribe(m, top);
    return 0;
}

// GET /api/lenta: rota CURTA que dorme g_lenta_ms (o teste controla)
static volatile int g_slow_ms = 3;
static Element* route_slow(Message* m)
{
    if (g_slow_ms > 0) sleep_ms(g_slow_ms);
    m->Response = message_response_create_content(200, APPLICATION_JSON, "{\"ok\":1}", 8);
    return 0;
}

static AppServerInfo* server(void)
{
    if (g_srv) return g_srv;
    FunctionBindList* bind = bind_list_create();
    app_add_receiver(bind, "assina", route_subscribe, true);
    app_add_receiver(bind, "lenta", route_slow, true);
    AppServerConfig cfg = appserver_config_default();
    cfg.AgentName = "test"; cfg.Port = 0; cfg.Prefix = "api"; cfg.LogRequests = false;
    g_srv = appserver_create(&cfg, bind);
    return g_srv;
}

static SOCKET subscribe(int port, const char* topic)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((unsigned short)port);
    if (connect(s, (struct sockaddr*)&a, sizeof(a)) != 0) { closesocket(s); return INVALID_SOCKET; }
    net_set_recv_timeout(s, 3000);
    char req[256];
    int n = snprintf(req, sizeof(req), "GET /api/assina/%s HTTP/1.1\r\nHost: t\r\nAccept: text/event-stream\r\n\r\n", topic);
    send(s, req, n, 0);
    return s;
}

// Le ate achar 'fim' no que chegou (ou esgotar o tempo). Devolve o total lido.
static int read_ate(SOCKET s, char* b, int cap, const char* end)
{
    int t = 0; b[0] = 0;
    while (t < cap - 1)
    {
        int k = recv(s, b + t, cap - 1 - t, 0);
        if (k <= 0) break;
        t += k; b[t] = 0;
        if (end && strstr(b, end)) break;
    }
    return t;
}

void test_retained_and_live_topic(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = server();
    T_ASSERT(r, s != 0, "the server did not start");
    int port = appserver_port(s);

    app_publish(s, "test", 0, "{\"type\":\"start\"}");
    app_publish(s, "test", "progress", "{\"p\":10}");
    app_publish(s, "test", "progress", "{\"p\":20}");   // substitui o 10

    SOCKET k = subscribe(port, "test");
    T_ASSERT(r, k != INVALID_SOCKET, "did not connect");
    char b[4096];
    read_ate(k, b, sizeof(b), "{\"p\":20}");
    T_ASSERT(r, strstr(b, "HTTP/1.1 200") && strstr(b, "text/event-stream"), "wrong SSE header: %.80s", b);
    T_ASSERT(r, strstr(b, "data: {\"type\":\"start\"}"), "accumulated retained did not arrive");
    T_ASSERT(r, strstr(b, "data: {\"p\":20}") && !strstr(b, "{\"p\":10}"), "the slot should have only the last value");

    for (int i = 0; i < 50 && app_topic_subscribers(s, "test") < 1; i++) sleep_ms(10);
    app_publish(s, "test", 0, "{\"type\":\"done\"}");
    read_ate(k, b, sizeof(b), "done");
    T_ASSERT(r, strstr(b, "data: {\"type\":\"done\"}"), "the live event did not arrive");

    app_topic_close(s, "test");
    char x[64];
    int n = recv(k, x, sizeof(x), 0);
    T_ASSERT(r, n == 0, "closing the topic should close the stream (recv=%d)", n);
    closesocket(k);

    // quem chega depois do fim recebe o retido e o fluxo fecha
    k = subscribe(port, "test");
    read_ate(k, b, sizeof(b), 0);
    T_ASSERT(r, strstr(b, "{\"type\":\"done\"}") && strstr(b, "{\"type\":\"start\"}"), "the latecomer did not receive the retained");
    closesocket(k);
}

void test_topic_subscribers_without_thread(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = server();
    T_ASSERT(r, s != 0, "the server did not start");
    int port = appserver_port(s);

    enum { N = 50 };
    SOCKET k[N];
    k[0] = subscribe(port, "live");                      // aquece: a 1a conexao pode criar coisas
    for (int i = 0; i < 100 && app_topic_subscribers(s, "live") < 1; i++) sleep_ms(10);
    sleep_ms(100);
    int t0 = threads_of_process();
    for (int i = 1; i < N; i++) k[i] = subscribe(port, "live");
    for (int i = 0; i < 300 && app_topic_subscribers(s, "live") < N; i++) sleep_ms(10);
    T_ASSERT(r, app_topic_subscribers(s, "live") == N, "subscribers: %d of %d", app_topic_subscribers(s, "live"), N);
    int t1 = threads_of_process();
    // o paralelo usa o pool de tarefas (threads fixas): nenhuma thread por assinante
    T_ASSERT(r, t1 - t0 <= 1, "%d subscribers: threads from %d to %d", N, t0, t1);

    app_publish(s, "live", 0, "{\"all\":1}");
    char b[1024];
    int received = 0;
    for (int i = 0; i < N; i++)
    {
        read_ate(k[i], b, sizeof(b), "{\"all\":1}");
        if (strstr(b, "data: {\"all\":1}")) received++;
    }
    T_ASSERT(r, received == N, "event reached %d of %d subscribers", received, N);

    // clientes saem: na proxima publicacao eles somem do topico
    for (int i = 0; i < N; i++) closesocket(k[i]);
    sleep_ms(200);
    app_publish(s, "live", 0, "x");
    sleep_ms(100);
    app_publish(s, "live", 0, "y");
    T_ASSERT(r, app_topic_subscribers(s, "live") == 0, "subscribers who left remain in the topic (%d)", app_topic_subscribers(s, "live"));
}


// ---- rota curta que demora: aprendida e tirada do reator -----------------------------------

static int ask_slow(SOCKET k)
{
    static const char req[] = "GET /api/lenta HTTP/1.1\r\nHost: t\r\n\r\n";
    send(k, req, (int)sizeof(req) - 1, 0);
    char b[1024];
    read_ate(k, b, sizeof(b), "{\"ok\":1}");
    return strstr(b, "HTTP/1.1 200") && strstr(b, "{\"ok\":1}");
}

void test_slow_route_learned(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = server();
    T_ASSERT(r, s != 0, "the server did not start");
    T_ASSERT(r, app_route_is_slow(s, "lenta") == 0, "the route started marked as slow");
    SOCKET k = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((unsigned short)appserver_port(s));
    T_ASSERT(r, connect(k, (struct sockaddr*)&a, sizeof(a)) == 0, "did not connect");
    net_set_recv_timeout(k, 3000);

    g_slow_ms = 3;
    for (int i = 0; i < 3; i++) T_ASSERT(r, ask_slow(k), "response %d wrong", i);
    T_ASSERT(r, app_route_is_slow(s, "lenta") == 1, "3 runs of 3 ms and the route was not learned as slow");
    // marcada: continua respondendo (agora fora do reator), na mesma conexao, em ordem
    for (int i = 0; i < 3; i++) T_ASSERT(r, ask_slow(k), "wrong response %d after marking", i);

    g_slow_ms = 0;   // ficou rapida: o contador desce e a marca sai
    for (int i = 0; i < 10; i++) T_ASSERT(r, ask_slow(k), "quick response %d wrong", i);
    T_ASSERT(r, app_route_is_slow(s, "lenta") == 0, "the route became fast again and stays marked");
    T_ASSERT(r, app_route_is_slow(s, "does-not-exist") == -1, "a missing route should give -1");
    closesocket(k);
}


// ---- perfil do pool: economia com pedidos de performance (jobs) ------------------------------

static volatile int g_profile_in_job = -1;
static void job_read_profile(AppJob* job, void* arg) { (void)job; (void)arg; g_profile_in_job = pool_perfil_atual(); sleep_ms(50); }

void test_economy_profile_and_jobs(TestResult* r)
{
    t_start(r);
    int original = pool_perfil_atual();
    FunctionBindList* bind = bind_list_create();
    AppServerConfig cfg = appserver_config_default();
    cfg.AgentName = "profile"; cfg.Port = 0; cfg.Prefix = "api"; cfg.LogRequests = false;
    cfg.PoolProfile = POOL_PERFIL_ECONOMIA;
    AppServerInfo* s = appserver_create(&cfg, bind);
    T_ASSERT(r, s != 0, "the server did not start");
    T_ASSERT(r, pool_perfil_atual() == POOL_PERFIL_ECONOMIA, "Config.PoolProfile did not apply economy");

    // pedidos aninhados: so o ultimo fim devolve economia
    app_performance_profile_begin(s);
    app_performance_profile_begin(s);
    T_ASSERT(r, pool_perfil_atual() == POOL_PERFIL_PERFORMANCE, "performance request did not apply");
    app_performance_profile_end(s);
    T_ASSERT(r, pool_perfil_atual() == POOL_PERFIL_PERFORMANCE, "went back to economy with a request still active");
    app_performance_profile_end(s);
    T_ASSERT(r, pool_perfil_atual() == POOL_PERFIL_ECONOMIA, "the last end did not return economy");

    // job: performance enquanto roda, economia depois
    g_profile_in_job = -1;
    T_ASSERT(r, app_job_start(s, "profile/job", job_read_profile, 0, 0), "the job did not start");
    for (int i = 0; i < 300 && app_job_running(s, "profile/job"); i++) sleep_ms(10);
    T_ASSERT(r, g_profile_in_job == POOL_PERFIL_PERFORMANCE, "during the job the pool was at %d", g_profile_in_job);
    for (int i = 0; i < 100 && pool_perfil_atual() != POOL_PERFIL_ECONOMIA; i++) sleep_ms(10);
    T_ASSERT(r, pool_perfil_atual() == POOL_PERFIL_ECONOMIA, "after the job the pool did not go back to economy");

    pool_perfil(original);   // o pool global e do processo de testes inteiro
}


// ---- entrega SSE em pistas ----------------------------------------------------------------
// Orcamento grande: tudo na thread de quem publica, nenhuma pista. Orcamento de 1 us e pista
// de 4: quase toda entrega vira pistas no pool -- o caso que pode errar ordem ou perder evento.

static AppServerInfo* server_sse(int return_us, int max_track)
{
    FunctionBindList* bind = bind_list_create();
    app_add_receiver(bind, "assina", route_subscribe, true);
    AppServerConfig cfg = appserver_config_default();
    cfg.AgentName = "sse"; cfg.Port = 0; cfg.Prefix = "api"; cfg.LogRequests = false;
    cfg.SseTurnUs = return_us; cfg.SseMaxPerLane = max_track;
    return appserver_create(&cfg, bind);
}

static AppServerInfo* g_sse_tracks;
static AppServerInfo* sse_tracks(void) { if (!g_sse_tracks) g_sse_tracks = server_sse(1, 4); return g_sse_tracks; }

static int open_subscribers(AppServerInfo* s, const char* topic, SOCKET* k, int n)
{
    int port = appserver_port(s);
    for (int i = 0; i < n; i++) k[i] = subscribe(port, topic);
    for (int i = 0; i < 300 && app_topic_subscribers(s, topic) < n; i++) sleep_ms(10);
    return app_topic_subscribers(s, topic);
}

// Le o fluxo ate 'fim' e extrai a sequencia de eventos "data: <letra><numero>".
static int read_sequence(SOCKET k, const char* end, char* letters, int* nums, int cap)
{
    static char b[64 * 1024];
    read_ate(k, b, sizeof(b), end);
    int n = 0;
    for (char* p = strstr(b, "data: "); p && n < cap; p = strstr(p + 6, "data: "))
    {
        letters[n] = p[6];
        nums[n] = atoi(p + 7);
        n++;
    }
    return n;
}

void test_sse_few_subscribers_without_lane(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = server_sse(100000, 64);   // 100 ms de orcamento: cabe tudo
    T_ASSERT(r, s != 0, "the server did not start");
    enum { N = 10, EV = 20 };
    SOCKET k[N];
    T_ASSERT(r, open_subscribers(s, "few", k, N) == N, "subscribers did not get in");
    for (int e = 0; e < EV; e++) { char d[16]; snprintf(d, sizeof(d), "a%d", e); app_publish(s, "few", 0, d); }
    T_ASSERT(r, app_topic_lanes(s) == 0, "spare budget and still %d lanes went to the pool", app_topic_lanes(s));
    for (int i = 0; i < N; i++)
    {
        char l[64]; int v[64];
        int n = read_sequence(k[i], "a19\n", l, v, 64);
        T_ASSERT(r, n == EV, "subscriber %d received %d of %d events", i, n, EV);
        for (int e = 0; e < EV; e++) T_ASSERT(r, l[e] == 'a' && v[e] == e, "subscriber %d: event %d out of order (%c%d)", i, e, l[e], v[e]);
        closesocket(k[i]);
    }
}

void test_sse_lanes_order_and_all(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = sse_tracks();
    T_ASSERT(r, s != 0, "the server did not start");
    enum { N = 64, EV = 30 };
    SOCKET k[N];
    T_ASSERT(r, open_subscribers(s, "order", k, N) == N, "subscribers did not get in");
    int p0 = app_topic_lanes(s);
    for (int e = 0; e < EV; e++) { char d[16]; snprintf(d, sizeof(d), "a%d", e); app_publish(s, "order", 0, d); }
    T_ASSERT(r, app_topic_lanes(s) > p0, "1 us budget and no lane went to the pool");
    for (int i = 0; i < N; i++)
    {
        char l[64]; int v[64];
        int n = read_sequence(k[i], "a29\n", l, v, 64);
        T_ASSERT(r, n == EV, "subscriber %d received %d of %d events", i, n, EV);
        for (int e = 0; e < EV; e++) T_ASSERT(r, l[e] == 'a' && v[e] == e, "subscriber %d: event %d out of order (%c%d)", i, e, l[e], v[e]);
        closesocket(k[i]);
    }
}

// Metade dos assinantes sai; as pistas seguem entregando ao resto e os que sairam somem.
void test_sse_lanes_subscribers_leave(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = sse_tracks();
    T_ASSERT(r, s != 0, "the server did not start");
    enum { N = 48, EV = 20 };
    SOCKET k[N];
    T_ASSERT(r, open_subscribers(s, "saem", k, N) == N, "subscribers did not get in");
    for (int i = 0; i < N; i += 2) { closesocket(k[i]); k[i] = INVALID_SOCKET; }
    for (int e = 0; e < EV; e++) { char d[16]; snprintf(d, sizeof(d), "a%d", e); app_publish(s, "saem", 0, d); sleep_ms(2); }
    for (int i = 1; i < N; i += 2)
    {
        char l[64]; int v[64];
        int n = read_sequence(k[i], "a19\n", l, v, 64);
        T_ASSERT(r, n == EV, "subscriber %d received %d of %d events", i, n, EV);
        for (int e = 0; e < EV; e++) T_ASSERT(r, v[e] == e, "subscriber %d: event %d out of order (%d)", i, e, v[e]);
    }
    for (int i = 0; i < 100 && app_topic_subscribers(s, "saem") != N / 2; i++) { app_publish(s, "saem", 0, "x"); sleep_ms(10); }
    T_ASSERT(r, app_topic_subscribers(s, "saem") == N / 2, "subscribers: %d (expected %d)", app_topic_subscribers(s, "saem"), N / 2);
    for (int i = 1; i < N; i += 2) closesocket(k[i]);
}

// Dois publicadores ao mesmo tempo (tarefas do pool), com pistas: cada assinante recebe os
// dois fluxos inteiros, cada um em ordem, e TODOS na mesma ordem global.
static AppServerInfo* g_pub_srv;
static xatomic_int    g_pub_end;
static void publisher(void* arg)
{
    char letter = (char)(intptr_t)arg;
    for (int e = 0; e < 40; e++) { char d[16]; snprintf(d, sizeof(d), "%c%d", letter, e); app_publish(g_pub_srv, "dois", 0, d); }
    atomic_add_inline(&g_pub_end, 1);
}

void test_sse_lanes_two_publishers(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = sse_tracks();
    T_ASSERT(r, s != 0, "the server did not start");
    enum { N = 32, EV = 80 };
    SOCKET k[N];
    T_ASSERT(r, open_subscribers(s, "dois", k, N) == N, "subscribers did not get in");
    g_pub_srv = s; atomic_set_inline(&g_pub_end, 0);
    T_ASSERT(r, pool_submit(publisher, (void*)(intptr_t)'a') && pool_submit(publisher, (void*)(intptr_t)'b'), "publishers did not start");
    for (int i = 0; i < 500 && atomic_get_inline(&g_pub_end) < 2; i++) sleep_ms(10);
    T_ASSERT(r, atomic_get_inline(&g_pub_end) == 2, "publishers did not finish");
    app_publish(s, "dois", 0, "z0");   // marca de fim
    char l0[128]; int v0[128];
    int n0 = 0;
    for (int i = 0; i < N; i++)
    {
        char l[128]; int v[128];
        int n = read_sequence(k[i], "z0\n", l, v, 128);
        T_ASSERT(r, n == EV + 1, "subscriber %d received %d of %d events", i, n, EV + 1);
        int pa = -1, pb = -1;
        for (int e = 0; e < EV; e++)
        {
            if (l[e] == 'a') { T_ASSERT(r, v[e] == pa + 1, "subscriber %d: a%d after a%d", i, v[e], pa); pa = v[e]; }
            else if (l[e] == 'b') { T_ASSERT(r, v[e] == pb + 1, "subscriber %d: b%d after b%d", i, v[e], pb); pb = v[e]; }
            else T_ASSERT(r, 0, "subscriber %d: unexpected event %c", i, l[e]);
        }
        if (i == 0) { memcpy(l0, l, sizeof(l0)); memcpy(v0, v, sizeof(v0)); n0 = n; }
        else for (int e = 0; e < n0; e++) T_ASSERT(r, l[e] == l0[e] && v[e] == v0[e], "subscriber %d saw a different order from 0 at position %d", i, e);
        closesocket(k[i]);
    }
}


// =========================================================================================
//  Arquivos estaticos: pedido parcial (cabecalho Range)
// =========================================================================================
// Players de video (MP4) pedem faixas para avancar no meio do arquivo (RFC 7233). Confere 206,
// Content-Range e o trecho exato nos dois tamanhos de arquivo (o pequeno sai da memoria quando
// e inteiro, o grande em blocos), varias faixas em multipart/byteranges, 416 para faixa fora do
// arquivo, os Range ignorados (200 com o arquivo inteiro, que a RFC permite) e
// "Accept-Ranges: bytes" na resposta normal.

static char g_web[512];

static AppServerInfo* server_web(void)
{
    static AppServerInfo* srv;
    if (srv) return srv;
#ifdef _WIN32
    char tmp[MAX_PATH]; GetTempPathA(MAX_PATH, tmp);
    snprintf(g_web, sizeof(g_web), "%sappsrv_test_web", tmp);
    CreateDirectoryA(g_web, 0);
#else
    snprintf(g_web, sizeof(g_web), "/tmp/appsrv_test_web");
    mkdir(g_web, 0755);
#endif
    FunctionBindList* bind = bind_list_create();
    AppServerConfig cfg = appserver_config_default();
    cfg.AgentName = "web"; cfg.Port = 0; cfg.Prefix = "api"; cfg.LogRequests = false;
    cfg.WebContentPath = g_web;
    srv = appserver_create(&cfg, bind);
    return srv;
}

static char* create_file_web(const char* name, int tam)
{
    char cam[700]; snprintf(cam, sizeof(cam), "%s/%s", g_web, name);
    char* d = (char*)malloc((size_t)tam);
    for (int i = 0; i < tam; i++) d[i] = (char)('A' + (i * 7 + (i >> 8)) % 26);
    FILE* f = fopen(cam, "wb"); if (f) { fwrite(d, 1, (size_t)tam, f); fclose(f); }
    return d;
}

typedef struct { int Status; long long Tam; char ContentRange[128]; char ContentType[160]; char ETag[64]; char LastMod[64];
                 int AcceptTrack; char* Body; int NBody; } RespRange;

static void value_header(const char* cab, const char* name, char* out, int cap)
{
    out[0] = 0;
    const char* p = strstr(cab, name); if (!p) return;
    p += strlen(name); while (*p == ' ') p++;
    int i = 0; while (p[i] && p[i] != '\r' && i < cap - 1) { out[i] = p[i]; i++; } out[i] = 0;
}

// GET /<nome> com cabecalhos a mais (linhas "Nome: valor\r\n"; 0 = nenhum); le cabecalho e
// corpo (Content-Length; 304 nao tem corpo)
static int ask(int port, const char* name, const char* extras, RespRange* o)
{
    memset(o, 0, sizeof(*o));
    SOCKET k = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((unsigned short)port);
    if (connect(k, (struct sockaddr*)&a, sizeof(a)) != 0) { closesocket(k); return 0; }
    net_set_recv_timeout(k, 3000);
    char req[2048];
    int n = snprintf(req, sizeof(req), "GET /%s HTTP/1.1\r\nHost: t\r\n%s\r\n", name, extras ? extras : "");
    send(k, req, n, 0);
    int cap = 4 << 20, tot = 0;
    char* b = (char*)malloc((size_t)cap + 1);
    char* fimcab = 0;
    while (tot < cap)
    {
        int r = recv(k, b + tot, cap - tot, 0);
        if (r <= 0) break;
        tot += r; b[tot] = 0;
        if (!fimcab) fimcab = strstr(b, "\r\n\r\n");
        if (fimcab)
        {
            const char* cl = strstr(b, "Content-Length:");
            long long len = cl && cl < fimcab ? atoll(cl + 15) : 0;
            if (tot - (int)(fimcab + 4 - b) >= len) break;
        }
    }
    closesocket(k);
    if (!fimcab) { free(b); return 0; }
    *fimcab = 0;
    o->Status = atoi(b + 9);
    const char* cl = strstr(b, "Content-Length:");
    o->Tam = cl ? atoll(cl + 15) : -1;
    value_header(b, "Content-Range:", o->ContentRange, sizeof(o->ContentRange));
    value_header(b, "Content-Type:", o->ContentType, sizeof(o->ContentType));
    value_header(b, "ETag:", o->ETag, sizeof(o->ETag));
    value_header(b, "Last-Modified:", o->LastMod, sizeof(o->LastMod));
    o->AcceptTrack = strstr(b, "Accept-Ranges: bytes") != 0;
    o->NBody = tot - (int)(fimcab + 4 - b);
    o->Body = (char*)malloc((size_t)o->NBody + 1);
    memcpy(o->Body, fimcab + 4, (size_t)o->NBody);
    o->Body[o->NBody] = 0;
    free(b);
    return 1;
}

static int ask_track(int port, const char* name, const char* track, RespRange* o)
{
    char ex[512] = "";
    if (track) snprintf(ex, sizeof(ex), "Range: %s\r\n", track);
    return ask(port, name, ex, o);
}

// Confere um corpo multipart/byteranges: k partes, cada uma com Content-Range "bytes a-b/total"
// e exatamente os bytes do arquivo; fronteira final no fim. 0 = ok; senao, a parte que falhou.
static int check_multipart(const RespRange* o, const char* datum, const long long* ini, const long long* end, int k, long long total, char* msg, int cap)
{
    const char* bd = strstr(o->ContentType, "boundary=");
    if (strncmp(o->ContentType, "multipart/byteranges", 20) || !bd) { snprintf(msg, cap, "Content-Type '%s'", o->ContentType); return -1; }
    char delim[96]; snprintf(delim, sizeof(delim), "\r\n--%s", bd + 9);
    const char* p = o->Body; const char* fimc = o->Body + o->NBody;
    for (int i = 0; i < k; i++)
    {
        if ((size_t)(fimc - p) < strlen(delim) || memcmp(p, delim, strlen(delim))) { snprintf(msg, cap, "part %d: no boundary", i); return i + 1; }
        const char* hc = p + strlen(delim) + 2;
        const char* fh = strstr(hc, "\r\n\r\n");
        if (!fh) { snprintf(msg, cap, "part %d: no end of header", i); return i + 1; }
        char cr[128] = "", esp[128];
        const char* q = strstr(hc, "Content-Range:");
        if (q && q < fh) { q += 14; while (*q == ' ') q++; int j = 0; while (q[j] != '\r' && j < 127) { cr[j] = q[j]; j++; } cr[j] = 0; }
        snprintf(esp, sizeof(esp), "bytes %lld-%lld/%lld", ini[i], end[i], total);
        if (strcmp(cr, esp)) { snprintf(msg, cap, "part %d: Content-Range '%s' (expected '%s')", i, cr, esp); return i + 1; }
        long long nb = end[i] - ini[i] + 1;
        const char* d = fh + 4;
        if (d + nb > fimc || memcmp(d, datum + ini[i], (size_t)nb)) { snprintf(msg, cap, "part %d: slice differs from the file", i); return i + 1; }
        p = d + nb;
    }
    char fin[100]; snprintf(fin, sizeof(fin), "%s--\r\n", delim);
    if ((size_t)(fimc - p) != strlen(fin) || memcmp(p, fin, strlen(fin))) { snprintf(msg, cap, "final boundary missing or extra in the body"); return k + 1; }
    if (o->Tam != o->NBody) { snprintf(msg, cap, "Content-Length %lld, body %d", o->Tam, o->NBody); return k + 2; }
    return 0;
}

void test_static_file_range(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = server_web();
    T_ASSERT(r, s != 0, "the server did not start");
    int port = appserver_port(s);
    enum { SMALL = 100000, GRD = 1500000 };
    char* smallFile = create_file_web("range_pequeno.bin", SMALL);
    char* grd = create_file_web("range_large.bin", GRD);

    // 206: o trecho exato
    struct { const char* Arq; const char* Track; long long Ini, End, Total; const char* Datum; } cases[] = {
        { "range_pequeno.bin", "bytes=1000-1999",     1000,      1999,    SMALL, smallFile },
        { "range_pequeno.bin", "bytes=-100",          SMALL - 100, SMALL - 1, SMALL, smallFile },
        { "range_pequeno.bin", "bytes=99000-200000",  99000,     SMALL - 1, SMALL, smallFile },   // fim alem do arquivo: corta
        { "range_large.bin",  "bytes=700000-700999", 700000,    700999,  GRD, grd },
        { "range_large.bin",  "bytes=1400000-",      1400000,   GRD - 1, GRD, grd },
        { "range_large.bin",  "bytes=0-0",           0,         0,       GRD, grd },
        { "range_pequeno.bin", "bytes=0-9,200000-",   0,         9,       SMALL, smallFile },   // so uma das faixas cabe: 206 simples
    };
    for (int i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++)
    {
        RespRange o;
        T_ASSERT(r, ask_track(port, cases[i].Arq, cases[i].Track, &o), "%s %s: no response", cases[i].Arq, cases[i].Track);
        long long n = cases[i].End - cases[i].Ini + 1;
        char cr[128]; snprintf(cr, sizeof(cr), "bytes %lld-%lld/%lld", cases[i].Ini, cases[i].End, cases[i].Total);
        T_ASSERT(r, o.Status == 206, "%s %s: status %d (expected 206)", cases[i].Arq, cases[i].Track, o.Status);
        T_ASSERT(r, !strcmp(o.ContentRange, cr), "%s %s: Content-Range '%s' (expected '%s')", cases[i].Arq, cases[i].Track, o.ContentRange, cr);
        T_ASSERT(r, o.Tam == n && o.NBody == (int)n, "%s %s: body %d / Content-Length %lld (expected %lld)", cases[i].Arq, cases[i].Track, o.NBody, o.Tam, n);
        T_ASSERT(r, !memcmp(o.Body, cases[i].Datum + cases[i].Ini, (size_t)n), "%s %s: slice differs from the file", cases[i].Arq, cases[i].Track);
        free(o.Body);
    }

    // 206 multipart/byteranges: varias faixas, nos dois tamanhos (com espaco depois da virgula)
    {
        long long pi[] = { 0, 20, SMALL - 5 }, pf[] = { 9, 29, SMALL - 1 };
        long long gi[] = { 100, 1400000 }, gf[] = { 199, 1400099 };
        struct { const char* Arq; const char* Track; const char* Datum; long long* Ini; long long* End; int K; long long Total; } mp[] = {
            { "range_pequeno.bin", "bytes=0-9,20-29,-5",            smallFile, pi, pf, 3, SMALL },
            { "range_large.bin",  "bytes=100-199, 1400000-1400099", grd, gi, gf, 2, GRD },
        };
        for (int i = 0; i < 2; i++)
        {
            RespRange o; char msg[200];
            T_ASSERT(r, ask_track(port, mp[i].Arq, mp[i].Track, &o), "%s %s: no response", mp[i].Arq, mp[i].Track);
            T_ASSERT(r, o.Status == 206 && !o.ContentRange[0], "%s %s: status %d, top Content-Range '%s' (expected 206 without)", mp[i].Arq, mp[i].Track, o.Status, o.ContentRange);
            int e = check_multipart(&o, mp[i].Datum, mp[i].Ini, mp[i].End, mp[i].K, mp[i].Total, msg, sizeof(msg));
            T_ASSERT(r, e == 0, "%s %s: %s", mp[i].Arq, mp[i].Track, msg);
            free(o.Body);
        }
    }

    // 416: nenhuma faixa dentro do arquivo
    const char* outside[] = { "bytes=200000-", "bytes=200000-,300000-300010" };
    RespRange o;
    char esp[64]; snprintf(esp, sizeof(esp), "bytes */%d", SMALL);
    for (int i = 0; i < 2; i++)
    {
        T_ASSERT(r, ask_track(port, "range_pequeno.bin", outside[i], &o), "%s: no response", outside[i]);
        T_ASSERT(r, o.Status == 416 && !strcmp(o.ContentRange, esp) && o.Tam == 0, "%s: status %d, Content-Range '%s', Content-Length %lld (expected 416, '%s', 0)", outside[i], o.Status, o.ContentRange, o.Tam, esp);
        free(o.Body);
    }

    // ignoradas -> 200 com o arquivo inteiro: outra unidade, sintaxe invalida, mais de 16 faixas,
    // faixas sobrepostas pedindo mais que o arquivo
    const char* ignored[] = { "itens=1-2", "bytes=5-2", "bytes=0-0,1-1,2-2,3-3,4-4,5-5,6-6,7-7,8-8,9-9,10-10,11-11,12-12,13-13,14-14,15-15,16-16", "bytes=0-,0-" };
    for (int i = 0; i < 4; i++)
    {
        T_ASSERT(r, ask_track(port, "range_pequeno.bin", ignored[i], &o), "%s: no response", ignored[i]);
        T_ASSERT(r, o.Status == 200 && o.NBody == SMALL && !memcmp(o.Body, smallFile, SMALL), "%s: status %d, %d bytes (expected 200 with the whole file)", ignored[i], o.Status, o.NBody);
        free(o.Body);
    }

    // resposta normal anuncia que aceita faixas (o navegador so busca no video se vir isso)
    const char* files[] = { "range_pequeno.bin", "range_large.bin" };
    int tams[] = { SMALL, GRD };
    for (int i = 0; i < 2; i++)
    {
        T_ASSERT(r, ask_track(port, files[i], 0, &o), "%s without Range: no response", files[i]);
        T_ASSERT(r, o.Status == 200 && o.NBody == tams[i], "%s without Range: status %d, %d bytes", files[i], o.Status, o.NBody);
        T_ASSERT(r, o.AcceptTrack, "%s: 200 response without 'Accept-Ranges: bytes'", files[i]);
        free(o.Body);
    }

    free(smallFile); free(grd);
    char cam[700];
    snprintf(cam, sizeof(cam), "%s/range_pequeno.bin", g_web); remove(cam);
    snprintf(cam, sizeof(cam), "%s/range_large.bin", g_web);  remove(cam);
}

// Validadores e pedidos condicionais (RFC 7232): ETag e Last-Modified nas respostas; 304 para
// If-None-Match (comparacao fraca) e If-Modified-Since; If-Range so entrega a faixa se o arquivo
// e o mesmo (etiqueta forte ou data igual) -- senao, o arquivo inteiro. Nos dois tamanhos (o
// pequeno sai da memoria, o grande em blocos).
void test_static_file_conditional(TestResult* r)
{
    t_start(r);
    AppServerInfo* s = server_web();
    T_ASSERT(r, s != 0, "the server did not start");
    int port = appserver_port(s);
    enum { SMALL = 50000, GRD = 1200000 };
    char* data[2] = { create_file_web("cond_pequeno.bin", SMALL), create_file_web("cond_large.bin", GRD) };
    const char* files[2] = { "cond_pequeno.bin", "cond_large.bin" };
    int tams[2] = { SMALL, GRD };
    for (int a = 0; a < 2; a++)
    {
        RespRange o; char ex[512], etag[64], mod[64];
        T_ASSERT(r, ask(port, files[a], 0, &o), "%s: no response", files[a]);
        T_ASSERT(r, o.Status == 200 && o.ETag[0] == '"' && o.LastMod[0], "%s: status %d, ETag '%s', Last-Modified '%s' (expected 200 with both)", files[a], o.Status, o.ETag, o.LastMod);
        strcpy(etag, o.ETag); strcpy(mod, o.LastMod); free(o.Body);

        // 304: o cliente ja tem esta versao
        const char* equal_count[] = { "If-None-Match: %s\r\n", "If-None-Match: \"other\", W/%s\r\n", "If-None-Match: *\r\n", "If-Modified-Since: %s\r\n" };
        for (int i = 0; i < 4; i++)
        {
            snprintf(ex, sizeof(ex), equal_count[i], i == 3 ? mod : etag);
            T_ASSERT(r, ask(port, files[a], ex, &o), "%s %s: no response", files[a], ex);
            T_ASSERT(r, o.Status == 304 && o.NBody == 0 && !strcmp(o.ETag, etag), "%s with '%.*s': status %d, %d bytes, ETag '%s' (expected 304 without body)", files[a], (int)strlen(ex) - 2, ex, o.Status, o.NBody, o.ETag);
            free(o.Body);
        }
        // 200: versao diferente (ou data anterior a modificacao)
        const char* difs[] = { "If-None-Match: \"other\"\r\n", "If-Modified-Since: Sun, 06 Nov 1994 08:49:37 GMT\r\n", "If-Modified-Since: data-estranha\r\n" };
        for (int i = 0; i < 3; i++)
        {
            T_ASSERT(r, ask(port, files[a], difs[i], &o), "%s %s: no response", files[a], difs[i]);
            T_ASSERT(r, o.Status == 200 && o.NBody == tams[a] && !memcmp(o.Body, data[a], (size_t)tams[a]), "%s with '%s': status %d, %d bytes (expected whole 200)", files[a], difs[i], o.Status, o.NBody);
            free(o.Body);
        }
        // If-Range: mesma versao -> 206 com a faixa; outra -> 200 com o arquivo inteiro
        const char* go_ok[] = { etag, mod };
        for (int i = 0; i < 2; i++)
        {
            snprintf(ex, sizeof(ex), "Range: bytes=10-19\r\nIf-Range: %s\r\n", go_ok[i]);
            T_ASSERT(r, ask(port, files[a], ex, &o), "%s If-Range %s: no response", files[a], go_ok[i]);
            T_ASSERT(r, o.Status == 206 && o.NBody == 10 && !memcmp(o.Body, data[a] + 10, 10), "%s If-Range '%s': status %d, %d bytes (expected 206 with 10)", files[a], go_ok[i], o.Status, o.NBody);
            free(o.Body);
        }
        char weak[80]; snprintf(weak, sizeof(weak), "W/%s", etag);
        const char* go_not[] = { "\"other\"", weak, "Sun, 06 Nov 1994 08:49:37 GMT" };
        for (int i = 0; i < 3; i++)
        {
            snprintf(ex, sizeof(ex), "Range: bytes=10-19\r\nIf-Range: %s\r\n", go_not[i]);
            T_ASSERT(r, ask(port, files[a], ex, &o), "%s If-Range %s: no response", files[a], go_not[i]);
            T_ASSERT(r, o.Status == 200 && o.NBody == tams[a], "%s If-Range '%s': status %d, %d bytes (expected whole 200)", files[a], go_not[i], o.Status, o.NBody);
            free(o.Body);
        }
    }
    free(data[0]); free(data[1]);
    char cam[700];
    snprintf(cam, sizeof(cam), "%s/cond_pequeno.bin", g_web); remove(cam);
    snprintf(cam, sizeof(cam), "%s/cond_large.bin", g_web);  remove(cam);
}
