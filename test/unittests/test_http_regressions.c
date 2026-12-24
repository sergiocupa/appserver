// Regressao HTTP com sockets reais em loopback e porta escolhida pelo sistema.
#include "../../Core/HttpServer/src/utils/net_compat.h"
#include "tests.h"
#include "../../Core/HttpServer/include/appserver.h"
#include "atomics.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
static void sleep_http(int ms) { Sleep((DWORD)ms); }
#else
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static void sleep_http(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, 0); }
#endif

static AppServerInfo* g_http;
static xatomic_int g_http_calls;
static char g_http_web[1024];

static Element* http_echo(Message* m)
{
    atomic_add_inline(&g_http_calls, 1);
    const char* value = "";
    for (MessageFieldParam* p = m->Param; p; p = p->Next)
        if (p->Name.Length == 4 && !memcmp(p->Name.Content, "path", 4)) value = p->Value.Content;
    char json[512];
    int n = snprintf(json, sizeof(json), "{\"bytes\":%lld,\"mem\":%llu,\"type\":%d,\"path\":\"%s\"}",
                     (long long)m->ContentLength, (unsigned long long)m->Content.Length, (int)m->ContentType, value ? value : "");
    m->Response = message_response_create_content(200, APPLICATION_JSON, json, n);
    return 0;
}

static Element* http_long(Message* m)
{
    sleep_http(80);
    m->Response = message_response_create_content(200, TEXT_PLAIN, "longa", 5);
    return 0;
}

static Element* http_short(Message* m)
{
    m->Response = message_response_create_content(200, TEXT_PLAIN, "curta", 5);
    return 0;
}

static AppServerInfo* http_fixture(void)
{
    if (g_http) return g_http;
#ifdef _WIN32
    char tmp[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, tmp)) return 0;
    snprintf(g_http_web, sizeof(g_http_web), "%sappsrv_regressao_%lu_%llu", tmp,
             (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    if (!CreateDirectoryA(g_http_web, 0)) return 0;
#else
    snprintf(g_http_web, sizeof(g_http_web), "/tmp/appsrv_regressao_%ld_XXXXXX", (long)getpid());
    if (!mkdtemp(g_http_web)) return 0;
#endif
    char file[1200]; snprintf(file, sizeof(file), "%s/head.txt", g_http_web);
    FILE* f = fopen(file, "wb");
    if (!f) return 0;
    size_t n = fwrite("head-recurso", 1, 12, f);
    if (fclose(f) != 0 || n != 12) return 0;
    FunctionBindList* bind = bind_list_create();
    app_add_receiver(bind, "eco", http_echo, true);
    app_add_receiver(bind, "curta", http_short, true);
    app_add_receiver_long(bind, "longa", http_long);
    AppServerConfig cfg = appserver_config_default();
    cfg.AgentName = "http-regressao"; cfg.Port = 0; cfg.Prefix = "api";
    cfg.WebContentPath = g_http_web; cfg.LogRequests = false;
    g_http = appserver_create(&cfg, bind);
    return g_http;
}

static SOCKET http_connect(int port)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return s;
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((unsigned short)port);
    if (connect(s, (struct sockaddr*)&a, sizeof(a)) != 0) { closesocket(s); return INVALID_SOCKET; }
    net_set_recv_timeout(s, 3000);
    return s;
}

static int http_switch(const char* request, bool half_close, const char* ate, char* out, int cap)
{
    AppServerInfo* server = http_fixture();
    if (!server) return -1;
    SOCKET s = http_connect(appserver_port(server));
    if (s == INVALID_SOCKET) return -1;
    int len = (int)strlen(request), sent = 0, total = 0;
    while (sent < len)
    {
        int n = send(s, request + sent, len - sent, NET_SEND_FLAGS);
        if (n <= 0) { closesocket(s); return -1; }
        sent += n;
    }
    if (half_close) shutdown(s, SD_SEND);
    out[0] = 0;
    while (total < cap - 1)
    {
        int n = recv(s, out + total, cap - total - 1, 0);
        if (n < 0) { closesocket(s); return -1; }
        if (!n) break;
        total += n; out[total] = 0;
        if (ate && strstr(out, ate)) break;
    }
    closesocket(s);
    return total;
}

static int http_responses(const char* out)
{
    int n = 0;
    while ((out = strstr(out, "HTTP/1.1 ")) != 0) { n++; out += 9; }
    return n;
}

void test_lowercase_headers_and_query(TestResult* r)
{
    t_start(r);
    char out[4096];
    const char* req = "POST /api/eco HTTP/1.1\r\nhost: test\r\ncontent-length: 7\r\ncontent-type: application/json\r\n\r\n{\"a\":1}"
                      "GET /api/eco?path=a/b?c HTTP/1.1\r\nHost: test\r\n\r\n";
    T_ASSERT(r, http_switch(req, true, 0, out, sizeof(out)) > 0, "HTTP exchange failed");
    T_ASSERT(r, http_responses(out) == 2 && !strstr(out, "404"), "query or framing created another route: %.300s", out);
    T_ASSERT(r, strstr(out, "\"bytes\":7,\"mem\":7,\"type\":6"), "the handler did not receive the full JSON: %.300s", out);
    T_ASSERT(r, strstr(out, "\"path\":\"a/b?c\""), "the query value did not reach the handler");
}

void test_refuses_framing_without_handler(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, http_fixture() != 0, "the server did not start");
    const struct { const char* Headers; int Status; } cases[] = {
        { "Transfer-Encoding: chunked\r\n", 501 },
        { "transfer-encoding: chunked\r\nContent-Length: 4\r\n", 400 },
        { "Content-Length: 4 garbage\r\n", 400 },
        { "Content-Length: 4\r\nContent-Length: 5\r\n", 400 }
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        int before = atomic_get_inline(&g_http_calls);
        char req[1024], out[4096], status[32];
        snprintf(req, sizeof(req), "POST /api/eco HTTP/1.1\r\nHost: t\r\n%s\r\n4\r\ntest\r\n0\r\n\r\nGET /api/eco HTTP/1.1\r\n\r\n", cases[i].Headers);
        T_ASSERT(r, http_switch(req, true, 0, out, sizeof(out)) > 0, "HTTP exchange failed (%d)", (int)i);
        snprintf(status, sizeof(status), "HTTP/1.1 %d ", cases[i].Status);
        T_ASSERT(r, !strncmp(out, status, strlen(status)) && http_responses(out) == 1, "framing not refused exactly once: %.250s", out);
        T_ASSERT(r, atomic_get_inline(&g_http_calls) == before, "handler run before the refusal (%d)", (int)i);
    }
}

void test_parser_error_respects_pipeline(TestResult* r)
{
    t_start(r);
    const char* req = "GET /api/longa HTTP/1.1\r\nHost: t\r\n\r\n"
                      "GET /api/curta HTTP/1.1\r\nHost: t\r\n\r\n"
                      "POST /api/eco HTTP/1.1\r\nHost: t\r\nContent-Length: -1\r\n\r\n";
    for (int half = 0; half <= 1; half++)
    {
        char out[4096];
        T_ASSERT(r, http_switch(req, half != 0, half ? 0 : "Connection: close\r\n\r\n", out, sizeof(out)) > 0, "pipeline exchange failed (half=%d)", half);
        const char* first = strstr(out, "HTTP/1.1 200 ");
        const char* long_buf = strstr(out, "\r\n\r\nlonga");
        const char* second = first ? strstr(first + 9, "HTTP/1.1 200 ") : 0;
        const char* curta = strstr(out, "\r\n\r\ncurta");
        const char* error = strstr(out, "HTTP/1.1 400 ");
        T_ASSERT(r, first == out && long_buf && second && long_buf < second && curta && error && second < curta && curta < error,
                 "responses out of the long/short/refusal order (half=%d): %.350s", half, out);
        T_ASSERT(r, http_responses(out) == 3 && strstr(error, "Connection: close\r\n\r\n"), "refusal missing or response after the refusal");
    }
}

void test_head_and_options_without_handler(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, http_fixture() != 0, "the server did not start");
    int before = atomic_get_inline(&g_http_calls);
    char out[4096];
    const char* req = "HEAD /api/eco HTTP/1.1\r\nHost: t\r\n\r\nOPTIONS /api/eco HTTP/1.1\r\nHost: t\r\n\r\nGET /api/eco HTTP/1.1\r\nHost: t\r\n\r\n";
    T_ASSERT(r, http_switch(req, true, 0, out, sizeof(out)) > 0, "HEAD/OPTIONS failed");
    const char* head_end = strstr(out, "\r\n\r\n");
    T_ASSERT(r, !strncmp(out, "HTTP/1.1 405 ", 13) && head_end && !strncmp(head_end + 4, "HTTP/1.1 200 ", 13), "HEAD sent a body or ran the handler: %.250s", out);
    const char* options = head_end + 4;
    const char* options_end = strstr(options, "\r\n\r\n");
    T_ASSERT(r, options_end && strstr(options, "Access-Control-Allow-Methods: GET, POST, OPTIONS") && strstr(options, "Content-Length: 0\r\n"), "OPTIONS lost the preflight headers");
    T_ASSERT(r, !strncmp(options_end + 4, "HTTP/1.1 200 ", 13) && http_responses(out) == 3 && atomic_get_inline(&g_http_calls) == before + 1, "HEAD or OPTIONS ran the route");

    req = "HEAD /head.txt HTTP/1.1\r\nHost: t\r\n\r\nGET /head.txt HTTP/1.1\r\nHost: t\r\n\r\n";
    T_ASSERT(r, http_switch(req, true, 0, out, sizeof(out)) > 0, "static HEAD failed");
    head_end = strstr(out, "\r\n\r\n");
    T_ASSERT(r, !strncmp(out, "HTTP/1.1 200 ", 13) && head_end && !strncmp(head_end + 4, "HTTP/1.1 200 ", 13), "static HEAD sent a body");
    T_ASSERT(r, strstr(out, "Content-Length: 12\r\n") && strstr(head_end + 4, "Content-Length: 12\r\n") && strstr(head_end + 4, "\r\n\r\nhead-recurso"), "HEAD/GET differ in size or content");
}

void test_method_and_version_refused(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, http_fixture() != 0, "the server did not start");
    const struct { const char* Line; int Status; } cases[] = {
        { "GE(T /api/eco HTTP/1.1", 400 }, { "GET /api/eco HTTP/1.x", 400 },
        { "BREW /api/eco HTTP/1.1", 501 }, { "GET /api/eco HTTP/2.0", 505 }
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        int before = atomic_get_inline(&g_http_calls);
        char req[256], out[1024], status[32];
        snprintf(req, sizeof(req), "%s\r\nHost: t\r\n\r\n", cases[i].Line);
        T_ASSERT(r, http_switch(req, true, 0, out, sizeof(out)) > 0, "HTTP exchange failed (%d)", (int)i);
        snprintf(status, sizeof(status), "HTTP/1.1 %d ", cases[i].Status);
        T_ASSERT(r, !strncmp(out, status, strlen(status)) && http_responses(out) == 1 && atomic_get_inline(&g_http_calls) == before, "invalid method/version ran the handler: %.200s", out);
    }
}
