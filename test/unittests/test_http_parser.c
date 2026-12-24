//  Testes do parser HTTP incremental (Core/appserver/src/http/http_parser.c).
//
//  O parser nao sabe de socket: aqui ele e alimentado direto, em pedacos escolhidos para
//  quebrar cabecalho e corpo em pontos ruins (1 byte, no meio do "\r\n\r\n", etc.).

#include "tests.h"
#include "../../Core/HttpServer/src/http/http_parser.h"
#include "../../Core/HttpServer/src/utils/xpb_compat.h"
#include "../../Core/HttpServer/include/appserver.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef _WIN32
  #include <windows.h>
  static void folder_temp(char* out, int cap) { char t[MAX_PATH]; GetTempPathA(MAX_PATH, t); size_t n = strlen(t); if (n && (t[n-1] == '\\' || t[n-1] == '/')) t[n-1] = 0; snprintf(out, cap, "%s", t); }
#else
  static void folder_temp(char* out, int cap) { snprintf(out, cap, "/tmp"); }
#endif

#define MAX_MSG 16

typedef struct
{
    Message*       Msg[MAX_MSG];
    int            N;
    HttpStatusCode Error;
    int            NErrors;
}
Collect;

static void on_msg(void* ctx, Message* m) { Collect* c = (Collect*)ctx; if (c->N < MAX_MSG) c->Msg[c->N++] = m; else message_release(m); }
static void on_err(void* ctx, HttpStatusCode s) { Collect* c = (Collect*)ctx; c->Error = s; c->NErrors++; }

static void collect_free(Collect* c) { for (int i = 0; i < c->N; i++) message_release(c->Msg[i]); c->N = 0; }

static char g_temp[512];

static HttpParser* new_value(Collect* c, int64 max_header, int64 max_body, int64 disk)
{
    memset(c, 0, sizeof(*c));
    folder_temp(g_temp, sizeof(g_temp));
    HttpParserLimits l;
    l.MaxHeaderBytes = max_header; l.MaxBodyBytes = max_body; l.BodyToDiskBytes = disk; l.TempDir = g_temp;
    return http_parser_create(&l, on_msg, on_err, c);
}

static int route_is(Message* m, int i, const char* s)
{
    if (i >= m->Route.Count) return 0;
    StringX* x = (StringX*)m->Route.Items[i];
    return (int)strlen(s) == (int)x->Length && memcmp(x->Content, s, x->Length) == 0;
}

static long long size_file(const char* cam)
{
    FILE* f = fopen(cam, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long long t = ftell(f); fclose(f);
    return t;
}

void test_one_byte_chunks(TestResult* r)
{
    t_start(r);
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
    const char* req = "POST /api/eco/x HTTP/1.1\r\nHost: a\r\nContent-Type: application/json\r\nContent-Length: 11\r\n\r\n{\"a\":12345}";
    int n = (int)strlen(req);
    for (int i = 0; i < n; i++)
    {
        T_ASSERT(r, http_parser_feed(p, (const byte*)req + i, 1), "the parser refused byte %d", i);
        if (i < n - 1) T_ASSERT(r, c.N == 0, "delivered the message before the last byte (byte %d)", i);
    }
    T_ASSERT(r, c.N == 1, "expected 1 message, got %d", c.N);
    Message* m = c.Msg[0];
    T_ASSERT(r, m->Cmd == CMD_POST, "wrong method (%d)", (int)m->Cmd);
    T_ASSERT(r, route_is(m, 0, "api") && route_is(m, 1, "eco") && route_is(m, 2, "x"), "wrong route");
    T_ASSERT(r, m->ContentLength == 11 && m->Content.Length == 11 && !memcmp(m->Content.Content, "{\"a\":12345}", 11), "wrong body");
    T_ASSERT(r, app_body_file(m) == 0, "a small body should not go to disk");
    T_ASSERT(r, !http_parser_busy(p), "the parser stayed busy after the complete message");
    collect_free(&c);
    http_parser_destroy(p);
}

// Corpo grande EM MEMORIA (abaixo do limite de disco): o buffer nasce do tamanho do
// Content-Length e os pedacos sao copiados direto. Pedacos de tamanhos variados, o 1o grudado
// no cabecalho, e outra requisicao logo atras do corpo: o corpo tem de sair inteiro e exato, e
// a seguinte, intacta.
void test_large_body_in_memory(TestResult* r)
{
    t_start(r);
    enum { BODY = 300000 };
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
    int cab = 0;
    char* req = (char*)malloc(BODY + 512);
    cab = snprintf(req, 512, "POST /api/up HTTP/1.1\r\nContent-Length: %d\r\n\r\n", BODY);
    for (int i = 0; i < BODY; i++) req[cab + i] = (char)('a' + (i * 7) % 26);
    int n = cab + BODY;
    n += snprintf(req + n, (size_t)(BODY + 512 - n), "GET /api/depois HTTP/1.1\r\nHost: a\r\n\r\n");
    int pos = 0, k = 0;
    static const int chunks[] = { 3000, 1, 65536, 7, 12345, 100000, 2, 40000 };
    while (pos < n)
    {
        int q = chunks[k++ % 8]; if (q > n - pos) q = n - pos;
        T_ASSERT(r, http_parser_feed(p, (const byte*)req + pos, q), "the parser refused the chunk at %d", pos);
        pos += q;
    }
    T_ASSERT(r, c.N == 2, "expected 2 messages, got %d", c.N);
    Message* m = c.Msg[0];
    T_ASSERT(r, app_body_file(m) == 0, "a body below the limit should not go to disk");
    T_ASSERT(r, m->Content.Length == BODY && !memcmp(m->Content.Content, req + cab, BODY), "body differs from the one sent");
    T_ASSERT(r, m->Content.Content[BODY] == 0, "body without the terminator");
    T_ASSERT(r, c.Msg[1]->Cmd == CMD_GET && route_is(c.Msg[1], 1, "depois"), "the next request arrived wrong");
    free(req);
    collect_free(&c);
    http_parser_destroy(p);
}

void test_pipelining_in_order(TestResult* r)
{
    t_start(r);
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
    char buf[4096]; int n = 0;
    for (int k = 1; k <= 5; k++)
    {
        n += snprintf(buf + n, sizeof(buf) - n, "POST /api/r%d HTTP/1.1\r\nContent-Length: %d\r\n\r\n", k, k);
        memset(buf + n, '0' + k, (size_t)k); n += k;
    }
    n += snprintf(buf + n, sizeof(buf) - n, "GET /api/fim HTTP/1.1\r\n\r\n");
    T_ASSERT(r, http_parser_feed(p, (const byte*)buf, n), "the parser refused the batch");
    T_ASSERT(r, c.N == 6, "expected 6 messages in a single send, got %d", c.N);
    for (int k = 1; k <= 5; k++)
    {
        char name[8]; snprintf(name, sizeof(name), "r%d", k);
        Message* m = c.Msg[k - 1];
        T_ASSERT(r, route_is(m, 1, name), "message %d out of order", k);
        T_ASSERT(r, m->Content.Length == k && m->Content.Content[0] == '0' + k, "body of message %d wrong", k);
    }
    T_ASSERT(r, route_is(c.Msg[5], 1, "fim") && c.Msg[5]->Cmd == CMD_GET, "wrong last message");
    collect_free(&c);
    http_parser_destroy(p);
}

// Corpo acima do limite de memoria: vai para arquivo conforme chega, e o arquivo e apagado
// quando a mensagem e liberada.
void test_large_body_goes_to_disk(TestResult* r)
{
    t_start(r);
    enum { BODY = 300 * 1024, CHUNK = 3001 };
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 64 * 1024);
    char cab[256];
    int nc = snprintf(cab, sizeof(cab), "POST /api/up HTTP/1.1\r\nContent-Length: %d\r\n\r\n", BODY);
    byte* body = (byte*)malloc(BODY);
    for (int i = 0; i < BODY; i++) body[i] = (byte)(i * 7 + 3);

    // cabecalho + comeco do corpo no mesmo pedaco, como costuma chegar
    byte* prim = (byte*)malloc((size_t)nc + 100);
    memcpy(prim, cab, (size_t)nc); memcpy(prim + nc, body, 100);
    T_ASSERT(r, http_parser_feed(p, prim, nc + 100), "refused the first chunk");
    free(prim);
    T_ASSERT(r, http_parser_busy(p), "with half a body the parser should be busy");
    for (int i = 100; i < BODY; i += CHUNK)
    {
        int k = BODY - i < CHUNK ? BODY - i : CHUNK;
        T_ASSERT(r, http_parser_feed(p, body + i, k), "refused the chunk at %d", i);
    }
    T_ASSERT(r, c.N == 1, "expected 1 message, got %d", c.N);
    Message* m = c.Msg[0];
    const char* arq = app_body_file(m);
    T_ASSERT(r, arq != 0, "a %d-byte body should be on disk", BODY);
    T_ASSERT(r, m->Content.Length == 0, "a body on disk should not also be in memory");
    T_ASSERT(r, m->ContentLength == BODY, "wrong ContentLength");
    T_ASSERT(r, size_file(arq) == BODY, "file with %lld bytes, expected %d", size_file(arq), BODY);

    FILE* f = fopen(arq, "rb");
    byte* n_read = (byte*)malloc(BODY);
    size_t nl = f ? fread(n_read, 1, BODY, f) : 0;
    if (f) fclose(f);
    T_ASSERT(r, nl == BODY && memcmp(n_read, body, BODY) == 0, "file content differs from the one sent");
    free(n_read);

    char copy[1024]; snprintf(copy, sizeof(copy), "%s", arq);
    collect_free(&c);
    T_ASSERT(r, size_file(copy) < 0, "a temporary was left behind after releasing the message: %s", copy);
    free(body);
    http_parser_destroy(p);
}

void test_body_save_moves_the_file(TestResult* r)
{
    t_start(r);
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1024);
    char req[8192];
    int n = snprintf(req, sizeof(req), "POST /api/up HTTP/1.1\r\nContent-Length: 5000\r\n\r\n");
    memset(req + n, 'z', 5000); n += 5000;
    T_ASSERT(r, http_parser_feed(p, (const byte*)req, n), "refused");
    T_ASSERT(r, c.N == 1, "no message");
    Message* m = c.Msg[0];
    char tmp[1024]; snprintf(tmp, sizeof(tmp), "%s", app_body_file(m) ? app_body_file(m) : "");
    T_ASSERT(r, tmp[0], "the body should be on disk");

    char destination[1024]; snprintf(destination, sizeof(destination), "%s/appsrv_test_destination.bin", g_temp);
    remove(destination);
    T_ASSERT(r, app_body_save(m, destination), "app_body_save failed");
    T_ASSERT(r, size_file(destination) == 5000, "destination with the wrong size");
    T_ASSERT(r, size_file(tmp) < 0, "the temporary should have been MOVED, not copied");
    T_ASSERT(r, app_body_file(m) == 0, "after saving, the file no longer belongs to the message");
    collect_free(&c);
    T_ASSERT(r, size_file(destination) == 5000, "releasing the message deleted the caller's file");
    remove(destination);

    // corpo em memoria: app_body_save grava
    n = snprintf(req, sizeof(req), "POST /api/up HTTP/1.1\r\nContent-Length: 10\r\n\r\n0123456789");
    T_ASSERT(r, http_parser_feed(p, (const byte*)req, n), "refused the small one");
    T_ASSERT(r, c.N == 1 && app_body_file(c.Msg[0]) == 0, "the small one should stay in memory");
    T_ASSERT(r, app_body_save(c.Msg[0], destination) && size_file(destination) == 10, "saving a body in memory failed");
    remove(destination);
    collect_free(&c);
    http_parser_destroy(p);
}

void test_limits_and_errors(TestResult* r)
{
    t_start(r);
    Collect c; HttpParser* p;

    // cabecalho sem fim e maior que o limite -> 431
    p = new_value(&c, 1024, 1 << 20, 1 << 20);
    char big[4096]; memset(big, 'a', sizeof(big));
    memcpy(big, "GET / HTTP/1.1\r\nX: ", 19);
    T_ASSERT(r, !http_parser_feed(p, (const byte*)big, sizeof(big)), "a large header was accepted");
    T_ASSERT(r, c.NErrors == 1 && c.Error == HTTP_STATUS_HEADERS_TOO_LARGE, "expected 431 (got %d, %d time(s))", (int)c.Error, c.NErrors);
    T_ASSERT(r, !http_parser_feed(p, (const byte*)"GET / HTTP/1.1\r\n\r\n", 18), "after the error everything should be refused");
    T_ASSERT(r, c.NErrors == 1 && c.N == 0, "error reported more than once or message delivered after the error");
    http_parser_destroy(p);

    // corpo acima do maximo -> 413, sem esperar o corpo chegar
    p = new_value(&c, 64 * 1024, 1000, 1 << 20);
    const char* r413 = "POST /x HTTP/1.1\r\nContent-Length: 1001\r\n\r\n";
    T_ASSERT(r, !http_parser_feed(p, (const byte*)r413, (int)strlen(r413)), "a body above the maximum was accepted");
    T_ASSERT(r, c.Error == HTTP_STATUS_PAYLOAD_TOO_LARGE, "expected 413 (got %d)", (int)c.Error);
    http_parser_destroy(p);

    // Content-Length invalido -> 400
    p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
    const char* r400 = "POST /x HTTP/1.1\r\nContent-Length: -5\r\n\r\n";
    T_ASSERT(r, !http_parser_feed(p, (const byte*)r400, (int)strlen(r400)), "a negative Content-Length was accepted");
    T_ASSERT(r, c.Error == HTTP_STATUS_BAD_REQUEST, "expected 400 (got %d)", (int)c.Error);
    http_parser_destroy(p);
}

// Conexao cai no meio de um upload grande: o temporario nao pode ficar para tras.
void test_destroy_midway_deletes_temporary(TestResult* r)
{
    t_start(r);
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1024);
    char req[4096];
    int n = snprintf(req, sizeof(req), "POST /api/up HTTP/1.1\r\nContent-Length: 100000\r\n\r\n");
    memset(req + n, 'q', 2000); n += 2000;
    T_ASSERT(r, http_parser_feed(p, (const byte*)req, n), "refused");
    T_ASSERT(r, c.N == 0 && http_parser_busy(p), "the message could not be complete");

    char tmp[1024];
    const char* a = http_parser_partial_file(p);
    T_ASSERT(r, a != 0, "a half-sent large body should be in a temporary");
    snprintf(tmp, sizeof(tmp), "%s", a);
    T_ASSERT(r, size_file(tmp) >= 0, "temporary does not exist: %s", tmp);
    http_parser_destroy(p);
    T_ASSERT(r, size_file(tmp) < 0, "the connection dropped and the temporary was left behind: %s", tmp);
}

// Cabecalhos padrao sao insensiveis a caixa; os valores crus preservam base64 e parametros.
void test_headers_are_case_insensitive(TestResult* r)
{
    t_start(r);
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
    const char* req = "POST /api/eco HTTP/1.1\r\nhost: exemplo\r\ncontent-length: 7\r\nCoNtEnT-TyPe: Application/JSON; charset=utf-8\r\nconnection: keep-alive, CLOSE\r\nsec-websocket-key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n{\"a\":1}"
                      "GET /api/depois HTTP/1.1\r\n\r\n";
    T_ASSERT(r, http_parser_feed(p, (const byte*)req, (int)strlen(req)), "refused valid headers");
    T_ASSERT(r, c.N == 2 && c.NErrors == 0, "framing lost the next request (%d messages)", c.N);
    Message* m = c.Msg[0];
    T_ASSERT(r, m->ContentLength == 7 && m->Content.Length == 7 && !memcmp(m->Content.Content, "{\"a\":1}", 7), "body lost");
    T_ASSERT(r, m->ContentType == APPLICATION_JSON && string_equals_c(&m->Host, "exemplo"), "type or Host lost");
    T_ASSERT(r, m->ConnectionOption == CONNECTION_CLOSE, "close token not recognized");
    T_ASSERT(r, m->SecWebsocketKey && string_equals_c(m->SecWebsocketKey, "dGhlIHNhbXBsZSBub25jZQ=="), "base64 was altered");
    T_ASSERT(r, route_is(c.Msg[1], 1, "depois"), "next route wrong");
    collect_free(&c); http_parser_destroy(p);
}

void test_query_with_slash(TestResult* r)
{
    t_start(r);
    const char* targets[] = { "/api/eco?path=a/b?c&encoded=a%2Fb&space=ola+mundo&flag", "/api/eco/?path=a/b?c&encoded=a%2Fb&space=ola+mundo&flag" };
    for (int i = 0; i < 2; i++)
    {
        Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
        char req[512]; int n = snprintf(req, sizeof(req), "GET %s HTTP/1.1\r\nHost: test\r\n\r\n", targets[i]);
        T_ASSERT(r, http_parser_feed(p, (const byte*)req, n) && c.N == 1, "query refused");
        Message* m = c.Msg[0];
        T_ASSERT(r, m->Route.Count == 2 && route_is(m, 0, "api") && route_is(m, 1, "eco"), "query became path");
        MessageFieldParam* q = m->Param;
        T_ASSERT(r, q && string_equals_c(&q->Name, "path") && string_equals_c(&q->Value, "a/b?c"), "slash or '?' lost in the value");
        q = q->Next; T_ASSERT(r, q && string_equals_c(&q->Value, "a/b"), "wrong percent-encoding");
        q = q->Next; T_ASSERT(r, q && string_equals_c(&q->Value, "ola mundo"), "'+' not decoded");
        q = q->Next; T_ASSERT(r, q && string_equals_c(&q->Name, "flag") && q->Value.Length == 0 && !q->Next, "parameter without '=' wrong");
        collect_free(&c); http_parser_destroy(p);
    }
}

void test_strict_content_length(TestResult* r)
{
    t_start(r);
    const char* invalid[] = { "", "-1", "+4", "4 garbage", "4;bad=1", "4,4", "4=5", "4\t5", "9223372036854775808" };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++)
    {
        Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
        char req[512]; int n = snprintf(req, sizeof(req), "POST /api/eco HTTP/1.1\r\nContent-Length: %s\r\n\r\ntestGET /api/depois HTTP/1.1\r\n\r\n", invalid[i]);
        T_ASSERT(r, !http_parser_feed(p, (const byte*)req, n), "Content-Length '%s' aceito", invalid[i]);
        T_ASSERT(r, c.N == 0 && c.NErrors == 1 && c.Error == HTTP_STATUS_BAD_REQUEST, "an invalid CL reached the handler");
        T_ASSERT(r, !http_parser_feed(p, (const byte*)"GET / HTTP/1.1\r\n\r\n", 18) && c.NErrors == 1, "the parser resumed after the error");
        http_parser_destroy(p);
    }
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
    const char* ok = "POST /api/eco HTTP/1.1\r\nContent-Length: \t4 \t\r\n\r\ntest";
    T_ASSERT(r, http_parser_feed(p, (const byte*)ok, (int)strlen(ok)) && c.N == 1 && c.Msg[0]->ContentLength == 4, "OWS permitido recusado");
    collect_free(&c); http_parser_destroy(p);
}

void test_duplicate_content_length(TestResult* r)
{
    t_start(r);
    const char* headers[] = {
        "Content-Length: 4\r\ncontent-length: 04\r\n",
        "Content-Length: 4\r\nContent-Length: 5\r\n",
        "content-length: \r\nContent-Length: 4\r\n",
        "Content-Length: 4 garbage\r\nContent-Length: 4\r\n",
        "Content-Length: 4\r\nContent-Length: 5\r\nContent-Length: 4\r\n"
    };
    for (int i = 0; i < 5; i++)
    {
        Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
        char req[512]; int n = snprintf(req, sizeof(req), "POST /api/eco HTTP/1.1\r\n%s\r\ntest", headers[i]);
        bool ok = http_parser_feed(p, (const byte*)req, n);
        if (i == 0) T_ASSERT(r, ok && c.N == 1 && c.Msg[0]->Content.Length == 4, "duplicatas identicas foram recusadas");
        else T_ASSERT(r, !ok && c.N == 0 && c.Error == HTTP_STATUS_BAD_REQUEST, "a conflicting CL was accepted (case %d)", i);
        collect_free(&c); http_parser_destroy(p);
    }
}

void test_refuses_transfer_encoding(TestResult* r)
{
    t_start(r);
    const char* headers[] = {
        "Transfer-Encoding: chunked\r\n", "transfer-encoding: ChUnKeD\r\n",
        "Transfer-Encoding: gzip\r\n", "Transfer-Encoding: identity\r\n",
        "Transfer-Encoding: \r\n", "Transfer-Encoding: chunked\r\nContent-Length: 4\r\n"
    };
    for (int i = 0; i < 6; i++)
    {
        Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
        char req[512]; int n = snprintf(req, sizeof(req), "POST /api/eco HTTP/1.1\r\n%s\r\n4\r\ntest\r\n0\r\n\r\nGET /api/depois HTTP/1.1\r\n\r\n", headers[i]);
        T_ASSERT(r, !http_parser_feed(p, (const byte*)req, n), "unsupported TE accepted (%d)", i);
        T_ASSERT(r, c.N == 0 && c.NErrors == 1 && c.Error == (i == 5 ? HTTP_STATUS_BAD_REQUEST : HTTP_STATUS_NOT_IMPLEMENTED), "TE ran the handler or wrong status (%d)", i);
        http_parser_destroy(p);
    }
}

void test_invalid_start_line_and_headers(TestResult* r)
{
    t_start(r);
    const struct { const char* Req; HttpStatusCode Error; } cases[] = {
        { "GE(T /api/eco HTTP/1.1\r\n\r\n", HTTP_STATUS_BAD_REQUEST },
        { "GET  /api/eco HTTP/1.1\r\n\r\n", HTTP_STATUS_BAD_REQUEST },
        { "GET /api/eco HTTP/1.x\r\n\r\n", HTTP_STATUS_BAD_REQUEST },
        { "GET /api/eco HTTP/1.1 extra\r\n\r\n", HTTP_STATUS_BAD_REQUEST },
        { "GET HTTP/1.1\r\n\r\n", HTTP_STATUS_BAD_REQUEST },
        { "GET /api/eco HTTP/2.0\r\n\r\n", HTTP_STATUS_VERSION_NOT_SUPPORTED },
        { "BREW /api/eco HTTP/1.1\r\n\r\n", HTTP_STATUS_NOT_IMPLEMENTED },
        { "GET /api/eco HTTP/1.1\r\nHeader without colon\r\n\r\n", HTTP_STATUS_BAD_REQUEST },
        { "GET /api/eco HTTP/1.1\r\nContent-Length : 0\r\n\r\n", HTTP_STATUS_BAD_REQUEST }
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
        T_ASSERT(r, !http_parser_feed(p, (const byte*)cases[i].Req, (int)strlen(cases[i].Req)), "invalid input accepted (%d)", (int)i);
        T_ASSERT(r, c.N == 0 && c.NErrors == 1 && c.Error == cases[i].Error, "wrong status for case %d (%d)", (int)i, (int)c.Error);
        http_parser_destroy(p);
    }
    Collect c; HttpParser* p = new_value(&c, 64 * 1024, 1 << 20, 1 << 20);
    const char* valid = "OPTIONS * HTTP/1.1\r\n\r\nHEAD /api/eco HTTP/1.0\r\n\r\n" AOTP_HEADER_SIGN "\r\nCmd: ACTION\r\n\r\n";
    T_ASSERT(r, http_parser_feed(p, (const byte*)valid, (int)strlen(valid)) && c.N == 3, "HTTP/1.0, OPTIONS * or AOTP regressed");
    T_ASSERT(r, c.Msg[0]->Cmd == CMD_OPTIONS && c.Msg[1]->Cmd == CMD_HEAD && c.Msg[2]->Protocol == AOTP && c.Msg[2]->Cmd == CMD_ACTION, "wrong command/protocol");
    collect_free(&c); http_parser_destroy(p);
}
