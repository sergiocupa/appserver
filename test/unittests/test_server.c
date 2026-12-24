//  Testes da camada de rede do servidor (Core/appserver/src/net).
//
//  Rodam com sockets de verdade em 127.0.0.1, porta escolhida pelo sistema: nada de rede
//  externa, nada fixo que colida com um servidor ja rodando na maquina.

#include "tests.h"
#include "../../Core/HttpServer/src/net/net_poll.h"
#include "thread_handler.h"
#include <string.h>

#ifdef _WIN32
  #include <windows.h>
  static unsigned long long now_ms(void) { return GetTickCount64(); }
  static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
  #include <time.h>
  static unsigned long long now_ms(void)
  {
      struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
      return (unsigned long long)t.tv_sec * 1000ull + (unsigned long long)(t.tv_nsec / 1000000);
  }
  static void sleep_ms(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, 0); }
#endif

static void network_init(void)
{
#ifdef _WIN32
    WSADATA d; WSAStartup(MAKEWORD(2, 2), &d);
#endif
}

// Par de sockets TCP conectados: *cli e o lado "cliente", *srv o aceito.
static int par_tcp(SOCKET* cli, SOCKET* srv)
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, 0);
    if (l == INVALID_SOCKET) return 0;
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
    socklen_t n = sizeof(a);
    if (bind(l, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(l, 4) != 0 ||
        getsockname(l, (struct sockaddr*)&a, &n) != 0) { closesocket(l); return 0; }
    *cli = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(*cli, (struct sockaddr*)&a, sizeof(a)) != 0) { closesocket(l); closesocket(*cli); return 0; }
    *srv = accept(l, 0, 0);
    closesocket(l);
    return *srv != INVALID_SOCKET;
}


static NetPoll* g_poll_thread;
static xthread_result_t wake_after(void* arg)
{
    (void)arg;
    sleep_ms(100);
    net_poll_wake(g_poll_thread);
    return (xthread_result_t)0;
}

void test_poll_wake(TestResult* r)
{
    t_start(r);
    network_init();
    NetPoll* p = net_poll_create();
    T_ASSERT(r, p != 0, "net_poll_create failed");
    NetPollEvent ev[8];

    // Sem nada registrado e sem acordar: espera o tempo todo e volta 0.
    unsigned long long t0 = now_ms();
    int n = net_poll_wait(p, ev, 8, 80);
    unsigned long long dt = now_ms() - t0;
    T_ASSERT(r, n == 0, "waiting without events returned %d", n);
    T_ASSERT(r, dt >= 60, "wait(80 ms) came back in %llu ms, too early", dt);

    // Acordar ANTES de esperar nao se perde; varios viram um so.
    net_poll_wake(p); net_poll_wake(p); net_poll_wake(p);
    t0 = now_ms();
    n = net_poll_wait(p, ev, 8, 5000);
    dt = now_ms() - t0;
    T_ASSERT(r, n == 0 && dt < 1000, "a pending wake did not make wait return (n=%d, %llu ms)", n, dt);

    // Depois de consumido, o proximo esperar volta a esperar de verdade.
    t0 = now_ms();
    n = net_poll_wait(p, ev, 8, 80);
    dt = now_ms() - t0;
    T_ASSERT(r, n == 0 && dt >= 60, "waking got 'stuck' (%llu ms)", dt);

    // De OUTRA thread, com o reator ja parado em esperar sem limite.
    g_poll_thread = p;
    int st = 0;
    Thread* th = thread_create(wake_after, 0, &st);
    T_ASSERT(r, th != 0, "thread_create failed");
    t0 = now_ms();
    n = net_poll_wait(p, ev, 8, -1);
    dt = now_ms() - t0;
    thread_join(&th);
    T_ASSERT(r, n == 0 && dt >= 50 && dt < 3000, "wake from another thread: n=%d in %llu ms", n, dt);

    net_poll_destroy(p);
}

void test_poll_read_and_disarm(TestResult* r)
{
    t_start(r);
    network_init();
    SOCKET cli, srv;
    T_ASSERT(r, par_tcp(&cli, &srv), "could not build the loopback TCP pair");
    net_set_nonblocking(srv, 1);

    NetPoll* p = net_poll_create();
    T_ASSERT(r, p != 0, "net_poll_create failed");
    int mark = 42;
    NetPollEvent ev[8];

    T_ASSERT(r, net_poll_set(p, srv, NET_POLL_READ, &mark), "set READ failed");
    int n = net_poll_wait(p, ev, 8, 50);
    T_ASSERT(r, n == 0, "READ without any data reported %d event(s)", n);

    send(cli, "abc", 3, 0);
    n = net_poll_wait(p, ev, 8, 2000);
    T_ASSERT(r, n == 1, "data arrived and wait returned %d", n);
    T_ASSERT(r, ev[0].Data == &mark, "the event Data is not the registered one");
    T_ASSERT(r, (ev[0].Events & NET_POLL_READ) != 0, "event without READ (0x%x)", ev[0].Events);

    // Desarmado: o dado continua la, sem ler, e nada e reportado.
    T_ASSERT(r, net_poll_set(p, srv, 0, &mark), "disarm failed");
    n = net_poll_wait(p, ev, 8, 80);
    T_ASSERT(r, n == 0, "disarmed still reported %d event(s)", n);

    // Rearmado: por nivel, o mesmo dado nao lido volta a ser reportado.
    T_ASSERT(r, net_poll_set(p, srv, NET_POLL_READ, &mark), "rearm failed");
    n = net_poll_wait(p, ev, 8, 2000);
    T_ASSERT(r, n == 1 && (ev[0].Events & NET_POLL_READ), "rearmed did not report the pending data (n=%d)", n);

    char b[16];
    int lidos = recv(srv, b, sizeof(b), 0);
    T_ASSERT(r, lidos == 3 && memcmp(b, "abc", 3) == 0, "read %d bytes", lidos);

    // Nada mais para ler: recv nao bloqueia, volta would-block.
    lidos = recv(srv, b, sizeof(b), 0);
    T_ASSERT(r, lidos < 0 && net_last_error_would_block(), "recv without data did not return would-block (%d)", lidos);

    // O outro lado fecha: aparece como evento, e o recv devolve 0.
    closesocket(cli);
    n = net_poll_wait(p, ev, 8, 2000);
    T_ASSERT(r, n == 1 && (ev[0].Events & (NET_POLL_READ | NET_POLL_END)), "the close did not become an event (n=%d)", n);
    lidos = recv(srv, b, sizeof(b), 0);
    T_ASSERT(r, lidos == 0, "after the close recv returned %d", lidos);

    net_poll_remove(p, srv);
    n = net_poll_wait(p, ev, 8, 50);
    T_ASSERT(r, n == 0, "removed still reported %d event(s)", n);

    closesocket(srv);
    net_poll_destroy(p);
}

void test_poll_write_and_many(TestResult* r)
{
    t_start(r);
    network_init();
    enum { N = 20 };
    SOCKET cli[N], srv[N];
    int mark[N];
    NetPoll* p = net_poll_create();
    T_ASSERT(r, p != 0, "net_poll_create failed");

    for (int i = 0; i < N; i++)
    {
        T_ASSERT(r, par_tcp(&cli[i], &srv[i]), "TCP pair %d failed", i);
        net_set_nonblocking(srv[i], 1);
        mark[i] = i;
        T_ASSERT(r, net_poll_set(p, srv[i], NET_POLL_WRITE, &mark[i]), "set %d failed", i);
    }

    // Socket recem-conectado tem espaco no buffer: todos prontos para escrever.
    NetPollEvent ev[64];
    int n = net_poll_wait(p, ev, 64, 2000);
    T_ASSERT(r, n == N, "expected %d ready to write, got %d", N, n);
    int seen[N] = { 0 };
    for (int k = 0; k < n; k++)
    {
        int i = *(int*)ev[k].Data;
        T_ASSERT(r, i >= 0 && i < N && (ev[k].Events & NET_POLL_WRITE), "invalid write event");
        seen[i]++;
    }
    for (int i = 0; i < N; i++) T_ASSERT(r, seen[i] == 1, "socket %d apareceu %d vez(es)", i, seen[i]);

    // So um lendo: so ele aparece, mesmo com os outros registrados (trocados para LER).
    for (int i = 0; i < N; i++) net_poll_set(p, srv[i], NET_POLL_READ, &mark[i]);
    send(cli[7], "x", 1, 0);
    n = net_poll_wait(p, ev, 64, 2000);
    T_ASSERT(r, n == 1 && *(int*)ev[0].Data == 7, "expected only 7 (n=%d)", n);

    // max menor que os prontos: o resto nao se perde, vem na proxima espera.
    for (int i = 0; i < N; i++) send(cli[i], "y", 1, 0);
    sleep_ms(50);
    n = net_poll_wait(p, ev, 5, 2000);
    T_ASSERT(r, n == 5, "with max=5 returned %d", n);
    n = net_poll_wait(p, ev, 64, 2000);
    T_ASSERT(r, n == N, "those that did not fit vanished: the second wait returned %d of %d", n, N);

    for (int i = 0; i < N; i++) { net_poll_remove(p, srv[i]); closesocket(srv[i]); closesocket(cli[i]); }
    net_poll_destroy(p);
}
