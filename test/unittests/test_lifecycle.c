// Real loopback lifecycle tests. No server/client implementation types are visible here.
#include "../../appserver/src/utils/net_compat.h"
#include "../../appserver/include/appserver.h"
#include "testes.h"
#include "atomics.h"
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
static void pause_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <time.h>
static void pause_ms(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, 0); }
#endif

static Element* life_ping(Message* m)
{
    m->Response = message_response_create_text(HTTP_STATUS_OK, "lifecycle-ok");
    return 0;
}
static Element* life_subscribe(Message* m) { app_assinar(m, "lifecycle"); return 0; }
static xatomic_int life_started, life_finished;
static void life_job(AppJob* job, void* arg)
{
    (void)arg;
    atomic_set_inline(&life_started, 1);
    pause_ms(80);
    app_job_publicar(job, 0, "finished");
    atomic_set_inline(&life_finished, 1);
}
static FunctionBindList* life_routes(void)
{
    FunctionBindList* b = bind_list_create();
    app_add_receiver(b, "ping", life_ping, false);
    app_add_receiver(b, "events", life_subscribe, false);
    return b;
}
static SOCKET life_connect(int port)
{
    SOCKET k = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((unsigned short)port);
    if (connect(k, (struct sockaddr*)&a, sizeof(a)) != 0) { closesocket(k); return INVALID_SOCKET; }
    net_set_recv_timeout(k, 3000);
    return k;
}
static int life_request(SOCKET k, const char* path, char* out, int cap)
{
    char req[256];
    int n = snprintf(req, sizeof(req), "GET /api/%s HTTP/1.1\r\nHost: localhost\r\n\r\n", path);
    if (send(k, req, n, 0) != n) return 0;
    int used = 0; out[0] = 0;
    while (used < cap - 1)
    {
        int got = recv(k, out + used, cap - 1 - used, 0);
        if (got <= 0) return 0;
        used += got; out[used] = 0;
        if ((!strcmp(path, "events") && strstr(out, "\r\n\r\n")) || strstr(out, "lifecycle-ok")) return 1;
    }
    return 0;
}

void teste_lifecycle_destroy_e_reinicio(TestResult* r)
{
    t_start(r);
    AppServerConfig c = appserver_config_default(); c.Port = 0; c.Prefix = "api"; c.LogRequests = false;
    FunctionBindList* routes = life_routes();
    AppServerInfo* s = appserver_create(&c, routes);
    T_ASSERT(r, s, "create failed");
    int port = appserver_port(s);
    SOCKET k = life_connect(port); char b[1024];
    T_ASSERT(r, k != INVALID_SOCKET && life_request(k, "events", b, sizeof(b)), "SSE did not open");
    atomic_set_inline(&life_started, 0); atomic_set_inline(&life_finished, 0);
    T_ASSERT(r, app_job_iniciar(s, "lifecycle", life_job, 0, 0), "job rejected");
    for (int i = 0; i < 1000 && !atomic_get_inline(&life_started); i++) pause_ms(1);
    T_ASSERT(r, atomic_get_inline(&life_started), "accepted job did not start");
    appserver_destroy(s);
    T_ASSERT(r, atomic_get_inline(&life_finished), "destroy returned before the accepted job finished");
    int n; do { n = recv(k, b, sizeof(b), 0); } while (n > 0);
    closesocket(k);
    T_ASSERT(r, n == 0, "SSE connection remained open after destroy (recv=%d)", n);
    k = life_connect(port);
    if (k != INVALID_SOCKET) closesocket(k);
    T_ASSERT(r, k == INVALID_SOCKET, "listener still accepts after destroy");
    // Reuse the caller-owned routes and the same port: no stale fake client or listener.
    c.Port = port;
    s = appserver_create(&c, routes);
    T_ASSERT(r, s, "same-port restart failed");
    k = life_connect(port);
    T_ASSERT(r, k != INVALID_SOCKET && life_request(k, "ping", b, sizeof(b)), "restarted server failed request");
    closesocket(k); appserver_destroy(s); bind_list_release(routes);
}

#ifdef APPSERVER_LIFECYCLE_PROBE
// Isolated process: global shutdown must not invalidate servers cached by other unit cases.
static void life_global_shutdown(TestResult* r)
{
    t_start(r);
#ifdef _WIN32
    // O cliente do teste possui uma referencia Winsock independente da biblioteca.
    // Depois do shutdown da biblioteca, recv/connect ainda precisam funcionar aqui.
    WSADATA client_wsa;
    T_ASSERT(r, WSAStartup(MAKEWORD(2, 2), &client_wsa) == 0, "client Winsock initialization failed");
#endif
    AppServerConfig c = appserver_config_default(); c.Port = 0; c.Prefix = "api"; c.LogRequests = false;
    FunctionBindList* a = life_routes(); FunctionBindList* b = life_routes();
    AppServerInfo* sa = appserver_create(&c, a); AppServerInfo* sb = appserver_create(&c, b);
    T_ASSERT(r, sa && sb, "two-server create failed");
    int pa = appserver_port(sa), pb = appserver_port(sb); char bytes[1024];
    SOCKET ka = life_connect(pa), kb = life_connect(pb);
    T_ASSERT(r, ka != INVALID_SOCKET && kb != INVALID_SOCKET, "connect failed");
    T_ASSERT(r, life_request(ka, "ping", bytes, sizeof(bytes)), "normal request failed");
    T_ASSERT(r, life_request(kb, "events", bytes, sizeof(bytes)), "subscription failed");
    app_publicar(sb, "lifecycle", "progress", "retained");
    atomic_set_inline(&life_started, 0); atomic_set_inline(&life_finished, 0);
    T_ASSERT(r, app_job_iniciar(sb, "lifecycle", life_job, 0, 0), "job rejected");
    appserver_shutdown();
    T_ASSERT(r, atomic_get_inline(&life_finished), "shutdown did not finish the accepted job");
    int na; do { na = recv(ka, bytes, sizeof(bytes), 0); } while (na > 0);
    int nb; do { nb = recv(kb, bytes, sizeof(bytes), 0); } while (nb > 0);
    closesocket(ka); closesocket(kb);
    T_ASSERT(r, na == 0 && nb == 0, "shutdown did not close ordinary/SSE connections (%d,%d)", na, nb);
    ka = life_connect(pa); kb = life_connect(pb);
    if (ka != INVALID_SOCKET) closesocket(ka); if (kb != INVALID_SOCKET) closesocket(kb);
    T_ASSERT(r, ka == INVALID_SOCKET && kb == INVALID_SOCKET, "shutdown left an accepting listener");
    c.Port = pa; sa = appserver_create(&c, a);
    T_ASSERT(r, sa, "global restart failed");
    ka = life_connect(pa);
    T_ASSERT(r, ka != INVALID_SOCKET && life_request(ka, "ping", bytes, sizeof(bytes)), "request after global restart failed");
    closesocket(ka); appserver_shutdown(); appserver_shutdown();
    bind_list_release(a); bind_list_release(b);
#ifdef _WIN32
    WSACleanup();
#endif
}
int main(void)
{
    TestResult r;
    life_global_shutdown(&r);
    if (!r.ok) { fprintf(stderr, "%s\n", r.msg); return 1; }
    teste_lifecycle_destroy_e_reinicio(&r);
    appserver_shutdown();
    if (!r.ok) { fprintf(stderr, "%s\n", r.msg); return 1; }
    puts("lifecycle shutdown/restart: passed");
    return 0;
}
#endif
