//  Testes do reator (Core/appserver/src/net/net_server.c) com um protocolo minimo de eco, sem
//  HTTP: o que se testa aqui e so o transporte -- leitura por tarefa, ordem, pausa, fila de
//  saida, fechamento, ociosidade e o numero de threads nao crescer com as conexoes.

#include "../../Core/HttpServer/src/utils/net_compat.h"   // antes de tudo: winsock2 antes do windows.h
#include "tests.h"
#include "../../Core/HttpServer/src/net/net_server.h"
#include "../../Core/HttpServer/src/utils/lane.h"
#include "atomics.h"
#include "thread_handler.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef _WIN32
  #include <windows.h>
  #include <tlhelp32.h>
  static unsigned long long now_ms(void) { return GetTickCount64(); }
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
  static unsigned long long now_ms(void)
  {
      struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
      return (unsigned long long)t.tv_sec * 1000ull + (unsigned long long)(t.tv_nsec / 1000000);
  }
  static void sleep_ms(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, 0); }
  static int threads_of_process(void)
  {
      FILE* f = fopen("/proc/self/status", "r"); char l[256]; int n = 0;
      while (f && fgets(l, sizeof(l), f)) if (!strncmp(l, "Threads:", 8)) n = atoi(l + 8);
      if (f) fclose(f);
      return n;
  }
#endif

static void network_init(void)
{
#ifdef _WIN32
    WSADATA d; WSAStartup(MAKEWORD(2, 2), &d);
#endif
}

// ---- protocolo de eco: devolve o que recebe; "P" pausa a leitura, "F" fecha ---------------

static char g_file_test[512];   // arquivo que o eco manda ao receber "A"

typedef struct { xatomic_int Opened, Closed, Released; xatomic_int Parallel, MaxParallel; NetConnection* Last; } State;
static State g_e;

static void* echo_open(NetConnection* c, void* ctx) { (void)ctx; atomic_add_inline(&g_e.Opened, 1); g_e.Last = c; return (void*)1; }
static void echo_receive(NetConnection* c, const byte* d, int n)
{
    int p = atomic_add_inline(&g_e.Parallel, 1) + 1;
    int m = atomic_get_inline(&g_e.MaxParallel);
    if (p > m) atomic_set_inline(&g_e.MaxParallel, p);
    if (n > 1 && d[0] == 'S') { sleep_ms(2); net_send(c, d, n); }   // despacho "pesado": 2 ms
    else if (n == 1 && d[0] == 'A') net_send_file(c, g_file_test, 0, -1);
    else if (n == 1 && d[0] == 'P') net_pause_read(c);
    else if (n == 1 && d[0] == 'F') net_close(c, true);
    else net_send(c, d, n);
    atomic_add_inline(&g_e.Parallel, -1);
}
static void echo_close(NetConnection* c) { (void)c; atomic_add_inline(&g_e.Closed, 1); }
static void echo_release(void* ctx) { (void)ctx; atomic_add_inline(&g_e.Released, 1); }
static const NetProtocol g_echo = { echo_open, echo_receive, echo_close, echo_release };

static NetServer* raises_cfg(int idle_ms, int64 max_queue, int sync_return)
{
    memset(&g_e, 0, sizeof(g_e));
    NetConfig c; memset(&c, 0, sizeof(c));
    c.Port = 0; c.MaxConnections = 1000; c.IdleMs = idle_ms; c.MaxOutputQueue = max_queue;
    c.MaxInlinePerTurn = sync_return;
    return net_server_create(&c, &g_echo, 0);
}

static NetServer* raises(int idle_ms, int64 max_queue) { return raises_cfg(idle_ms, max_queue, 0); }

static SOCKET connect_to(int port)
{
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((unsigned short)port);
    if (connect(s, (struct sockaddr*)&a, sizeof(a)) != 0) { closesocket(s); return INVALID_SOCKET; }
    net_set_recv_timeout(s, 3000);
    return s;
}

static int read_all(SOCKET s, char* b, int n)
{
    int t = 0;
    while (t < n) { int k = recv(s, b + t, n - t, 0); if (k <= 0) break; t += k; }
    return t;
}

static int waiting(xatomic_int* v, int target, int ms)
{
    unsigned long long end = now_ms() + (unsigned long long)ms;
    while (now_ms() < end) { if (atomic_get_inline(v) >= target) return 1; sleep_ms(5); }
    return atomic_get_inline(v) >= target;
}

void test_echo_in_order(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(0, 8 << 20);
    T_ASSERT(r, s != 0, "the server did not start");
    SOCKET k = connect_to(net_server_port(s));
    T_ASSERT(r, k != INVALID_SOCKET, "did not connect");

    // 1 MB em pedacos: volta inteiro e na ordem
    enum { N = 1 << 20 };
    char* ida = (char*)malloc(N); char* turn = (char*)malloc(N);
    for (int i = 0; i < N; i++) ida[i] = (char)(i * 13 + 1);
    int sent = 0;
    while (sent < N) { int k2 = send(k, ida + sent, N - sent > 7000 ? 7000 : N - sent, 0); if (k2 <= 0) break; sent += k2; }
    int lidos = read_all(k, turn, N);
    T_ASSERT(r, lidos == N, "echo returned %d of %d bytes", lidos, N);
    T_ASSERT(r, memcmp(ida, turn, N) == 0, "echo out of order or corrupted");
    T_ASSERT(r, atomic_get_inline(&g_e.MaxParallel) == 1, "OnReceive ran in parallel for the same connection (%d)", atomic_get_inline(&g_e.MaxParallel));
    free(ida); free(turn);

    closesocket(k);
    T_ASSERT(r, waiting(&g_e.Released, 1, 3000), "connection closed by the client was not released");
    T_ASSERT(r, atomic_get_inline(&g_e.Closed) == 1, "AoFechar chamado %d vez(es)", atomic_get_inline(&g_e.Closed));
    net_server_stop(s);
}

// 200 conexoes paradas nao podem custar thread nenhuma.
void test_connections_without_thread(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(0, 8 << 20);
    T_ASSERT(r, s != 0, "the server did not start");
    sleep_ms(100);
    int t0 = threads_of_process();
    enum { N = 200 };
    SOCKET k[N];
    for (int i = 0; i < N; i++) { k[i] = connect_to(net_server_port(s)); T_ASSERT(r, k[i] != INVALID_SOCKET, "connection %d failed", i); }
    T_ASSERT(r, waiting(&g_e.Opened, N, 3000), "only %d of %d connections accepted", atomic_get_inline(&g_e.Opened), N);
    // todas conversando uma vez: cada uma passa por uma tarefa do pool e volta ao reator
    for (int i = 0; i < N; i++) send(k[i], "ab", 2, 0);
    for (int i = 0; i < N; i++) { char b[2]; T_ASSERT(r, read_all(k[i], b, 2) == 2, "connection %d did not reply", i); }
    int t1 = threads_of_process();
    // o paralelo usa o pool de tarefas (threads fixas, ja existentes): nenhuma thread por conexao
    T_ASSERT(r, t1 - t0 <= 2, "threads went from %d to %d with %d connections", t0, t1, N);
    T_ASSERT(r, net_server_connections(s) == N, "the server counts %d connections", net_server_connections(s));
    for (int i = 0; i < N; i++) closesocket(k[i]);
    T_ASSERT(r, waiting(&g_e.Released, N, 5000), "released %d of %d", atomic_get_inline(&g_e.Released), N);
    net_server_stop(s);
}

// Pausa: dado que chega depois nao e lido ate retomar.
void test_pause_and_resume(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(0, 8 << 20);
    SOCKET k = connect_to(net_server_port(s));
    T_ASSERT(r, waiting(&g_e.Opened, 1, 2000), "did not open");
    send(k, "P", 1, 0);
    sleep_ms(100);
    send(k, "xyz", 3, 0);
    char b[8];
    net_set_recv_timeout(k, 300);
    int n = recv(k, b, sizeof(b), 0);
    T_ASSERT(r, n <= 0, "read with the connection paused (%d bytes came back)", n);
    net_resume_read(g_e.Last);
    net_set_recv_timeout(k, 3000);
    n = read_all(k, b, 3);
    T_ASSERT(r, n == 3 && !memcmp(b, "xyz", 3), "did not echo after resuming (%d)", n);
    closesocket(k);
    net_server_stop(s);
}

// Cliente que nao le: a fila de saida passa do limite e a conexao cai (sem crescer a memoria).
void test_client_that_does_not_read_is_dropped(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(0, 256 * 1024);
    SOCKET k = socket(AF_INET, SOCK_STREAM, 0);
    int rb = 4096; setsockopt(k, SOL_SOCKET, SO_RCVBUF, (const char*)&rb, sizeof(rb));
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = htons((unsigned short)net_server_port(s));
    T_ASSERT(r, connect(k, (struct sockaddr*)&a, sizeof(a)) == 0, "did not connect");
    T_ASSERT(r, waiting(&g_e.Opened, 1, 2000), "did not open");
    // o servidor ecoa tudo; o cliente manda muito e nao le nada
    char* block = (char*)malloc(64 * 1024); memset(block, 'w', 64 * 1024);
    net_set_nonblocking(k, 1);
    unsigned long long end = now_ms() + 5000;
    while (now_ms() < end && atomic_get_inline(&g_e.Closed) == 0) { send(k, block, 64 * 1024, 0); sleep_ms(2); }
    free(block);
    T_ASSERT(r, atomic_get_inline(&g_e.Closed) == 1, "a client that does not read was not disconnected");
    closesocket(k);
    net_server_stop(s);
}

void test_closes_idle(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(1200, 8 << 20);
    SOCKET k = connect_to(net_server_port(s));
    T_ASSERT(r, waiting(&g_e.Opened, 1, 2000), "did not open");
    unsigned long long t0 = now_ms();
    T_ASSERT(r, waiting(&g_e.Closed, 1, 5000), "an idle connection was not closed");
    unsigned long long dt = now_ms() - t0;
    T_ASSERT(r, dt >= 1000 && dt < 4000, "closed in %llu ms (idle = 1200 ms, 1 s sweep)", dt);
    char b[4];
    T_ASSERT(r, recv(k, b, sizeof(b), 0) <= 0, "the client did not see the close");
    closesocket(k);
    net_server_stop(s);
}


// ---- sincrono x assincrono por demanda -----------------------------------------------------

// Um cliente sequencial deve receber todos os ecos e usar o caminho sincrono.
// O orcamento temporal pode acabar ate sem disputa (preempcao do SO); nesse caso
// despachar uma tarefa e correto. Nao confundir politica temporal com perda de dados.
void test_inline_with_one_client(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(0, 8 << 20);
    T_ASSERT(r, s != 0, "the server did not start");
    SOCKET k = connect_to(net_server_port(s));
    T_ASSERT(r, k != INVALID_SOCKET, "did not connect");
    long long i0, t0; net_server_counters(s, &i0, &t0);
    enum { N = 300 };
    for (int i = 0; i < N; i++)
    {
        char ida[32], turn[32];
        int n = snprintf(ida, sizeof(ida), "msg-%04d", i);
        send(k, ida, n, 0);
        T_ASSERT(r, read_all(k, turn, n) == n && !memcmp(ida, turn, (size_t)n), "echo %d wrong", i);
    }
    long long i1, t1; net_server_counters(s, &i1, &t1);
    T_ASSERT(r, t1 >= t0 && i1 >= i0, "dispatch counters regressed");
    // AoReceber pode drenar mensagens seguintes no mesmo despacho: mensagens != despachos.
    T_ASSERT(r, (i1 - i0) + (t1 - t0) > 0, "no dispatch counted");
    T_ASSERT(r, i1 - i0 > 0, "no synchronous read (%lld)", i1 - i0);   // uma leitura pode atender mais de uma mensagem
    closesocket(k);
    net_server_stop(s);
}

typedef struct { int ListenPort; int Id; int Errors; char Prefix; } ClientEcho;

static xthread_result_t client_echo(void* arg)
{
    ClientEcho* c = (ClientEcho*)arg;
    SOCKET k = connect_to(c->ListenPort);
    if (k == INVALID_SOCKET) { c->Errors = 1000; return (xthread_result_t)0; }
    for (int i = 0; i < 200; i++)
    {
        char ida[48], turn[48];
        int n = snprintf(ida, sizeof(ida), "%cc%02d-m%04d-xxxxxxxx", c->Prefix, c->Id, i);
        send(k, ida, n, 0);
        if (read_all(k, turn, n) != n || memcmp(ida, turn, (size_t)n)) c->Errors++;
    }
    closesocket(k);
    return (xthread_result_t)0;
}

static int run_clients(NetServer* s, int N, char prefix, long long* tasks)
{
    ClientEcho cs[16]; Thread* th[16];
    if (N > 16) N = 16;
    long long i0, t0; net_server_counters(s, &i0, &t0);
    for (int i = 0; i < N; i++)
    {
        int st = 0;
        cs[i].ListenPort = net_server_port(s); cs[i].Id = i; cs[i].Errors = 0; cs[i].Prefix = prefix;
        th[i] = thread_create(client_echo, &cs[i], &st);
    }
    int errors = 0;
    for (int i = 0; i < N; i++) { thread_join(&th[i]); errors += cs[i].Errors; }
    long long i1, t1; net_server_counters(s, &i1, &t1);
    *tasks = t1 - t0;
    return errors;
}

// MaxSincronoVolta = 4 (configuravel): ate 4 clientes simultaneos com despacho LEVE cabem na
// volta do reator -- quase nenhuma leitura vai para as threads de leitura.
void test_light_contention_stays_in_reactor(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises_cfg(0, 8 << 20, 4);
    T_ASSERT(r, s != 0, "the server did not start");
    long long tasks = 0;
    int errors = run_clients(s, 4, 'm', &tasks);
    T_ASSERT(r, errors == 0, "%d wrong or out-of-order echo(es)", errors);
    // 4 x 200 = 800 mensagens; soluco ocasional do sistema pode estourar a volta
    T_ASSERT(r, tasks * 10 < 800, "4 light clients generated %lld tasks for 800 messages", tasks);
    net_server_stop(s);
}

// 16 clientes com despacho PESADO (2 ms cada): a volta estoura o orcamento e o resto vai para
// o pool, em paralelo -- sem trocar a ordem dentro de cada conexao.
void test_parallel_under_contention(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(0, 8 << 20);
    T_ASSERT(r, s != 0, "the server did not start");
    long long tasks = 0;
    int errors = run_clients(s, 16, 'S', &tasks);
    T_ASSERT(r, errors == 0, "%d wrong or out-of-order echo(es)", errors);
    T_ASSERT(r, tasks > 0, "heavy dispatch with 16 clients and no task in the pool");
    T_ASSERT(r, atomic_get_inline(&g_e.MaxParallel) > 1, "no dispatch ran in parallel");
    net_server_stop(s);
}


// ---- pista longa: threads proprias que dormem --------------------------------------------

static xatomic_int g_track_done, g_track_joined, g_track_max;

static void work_track(void* arg)
{
    (void)arg;
    int j = atomic_add_inline(&g_track_joined, 1) + 1;
    int m = atomic_get_inline(&g_track_max);
    if (j > m) atomic_set_inline(&g_track_max, j);
    sleep_ms(30);
    atomic_add_inline(&g_track_joined, -1);
    atomic_add_inline(&g_track_done, 1);
}

void test_lane_on_demand_and_reuse(TestResult* r)
{
    t_start(r);
    atomic_set_inline(&g_track_done, 0); atomic_set_inline(&g_track_joined, 0); atomic_set_inline(&g_track_max, 0);
    // conta so as threads da pista: a contagem do processo inteiro pega threads de outros testes terminando
    Lane* p = lane_create(4);
    T_ASSERT(r, p != 0, "lane_create failed");
    T_ASSERT(r, lane_threads(p) == 0, "the lane created a thread with no work at all");

    for (int i = 0; i < 20; i++) T_ASSERT(r, lane_submit(p, work_track, 0), "submit %d failed", i);
    T_ASSERT(r, waiting(&g_track_done, 20, 5000), "only %d of 20 jobs done", atomic_get_inline(&g_track_done));
    T_ASSERT(r, lane_threads(p) == 4, "with max 4 the lane created %d thread(s)", lane_threads(p));
    T_ASSERT(r, atomic_get_inline(&g_track_max) <= 4, "%d jobs at the same time with max 4", atomic_get_inline(&g_track_max));
    T_ASSERT(r, atomic_get_inline(&g_track_max) >= 2, "jobs did not run in parallel");

    // segunda leva: as mesmas threads, nenhuma nova
    for (int i = 0; i < 8; i++) lane_submit(p, work_track, 0);
    T_ASSERT(r, waiting(&g_track_done, 28, 5000), "second batch incomplete");
    T_ASSERT(r, lane_threads(p) == 4, "second batch created a new thread (%d)", lane_threads(p));
    T_ASSERT(r, lane_queued(p) == 0, "work left in the queue");
}


// ---- reator parado nao acorda ----------------------------------------------------------------

// Com conexoes abertas e paradas, sem nada a vencer no intervalo, o reator dorme direto: nada
// de acordar a cada segundo "para ver". Num aparelho com bateria cada acordada conta.
void test_idle_does_not_wake(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(60000, 8 << 20);   // ociosidade de 60 s: nada vence no teste
    T_ASSERT(r, s != 0, "the server did not start");
    SOCKET k[3];
    for (int i = 0; i < 3; i++) k[i] = connect_to(net_server_port(s));
    T_ASSERT(r, waiting(&g_e.Opened, 3, 2000), "connections did not open");
    sleep_ms(200);
    long long a0 = net_server_wakeups(s);
    sleep_ms(2500);
    long long a1 = net_server_wakeups(s);
    T_ASSERT(r, a1 - a0 == 0, "idle for 2.5 s, the reactor woke %lld time(s)", a1 - a0);

    // e continua atendendo na hora
    send(k[0], "oi", 2, 0);
    char b[2];
    T_ASSERT(r, read_all(k[0], b, 2) == 2 && !memcmp(b, "oi", 2), "did not reply after sleeping");
    for (int i = 0; i < 3; i++) closesocket(k[i]);
    net_server_stop(s);
}


// ---- arquivo pela fila de saida (sendfile no Linux, blocos no Windows) ------------------------

void test_sends_file(TestResult* r)
{
    t_start(r);
    network_init();
#ifdef _WIN32
    char tmp[MAX_PATH]; GetTempPathA(MAX_PATH, tmp);
    snprintf(g_file_test, sizeof(g_file_test), "%sappsrv_test_file.bin", tmp);
#else
    snprintf(g_file_test, sizeof(g_file_test), "/tmp/appsrv_test_file.bin");
#endif
    enum { TAM = 3 * 1024 * 1024 + 123 };
    char* datum = (char*)malloc(TAM);
    for (int i = 0; i < TAM; i++) datum[i] = (char)(i * 31 + 7);
    FILE* f = fopen(g_file_test, "wb");
    T_ASSERT(r, f != 0, "did not create %s", g_file_test);
    fwrite(datum, 1, TAM, f); fclose(f);

    NetServer* s = raises(0, 8 << 20);
    T_ASSERT(r, s != 0, "the server did not start");
    SOCKET k = connect_to(net_server_port(s));
    send(k, "A", 1, 0);
    char* n_read = (char*)malloc(TAM);
    int n = read_all(k, n_read, TAM);
    T_ASSERT(r, n == TAM, "received %d of %d bytes", n, TAM);
    T_ASSERT(r, memcmp(n_read, datum, TAM) == 0, "received content differs from the file");
    // e a conexao segue viva depois do arquivo
    send(k, "ok", 2, 0);
    char b[2];
    T_ASSERT(r, read_all(k, b, 2) == 2 && !memcmp(b, "ok", 2), "after the file the connection did not reply");
    closesocket(k);
    net_server_stop(s);
    free(n_read); free(datum);
    remove(g_file_test);
}


// 4 clientes baixando o MESMO arquivo grande ao mesmo tempo: o envio passa do orcamento do
// reator e vai para tarefas de envio no pool (Windows; no Linux o arquivo sai por sendfile no
// reator). Cada cliente tem de receber o arquivo exato: um so escoa cada conexao, na ordem.
typedef struct { int ListenPort; const char* Expected; int Tam; int Ok; } ClientArq;
static xthread_result_t client_file(void* arg)
{
    ClientArq* a = (ClientArq*)arg;
    SOCKET k = connect_to(a->ListenPort);
    if (k == INVALID_SOCKET) return (xthread_result_t)0;
    send(k, "A", 1, 0);
    char* n_read = (char*)malloc((size_t)a->Tam);
    int n = read_all(k, n_read, a->Tam);
    a->Ok = n == a->Tam && memcmp(n_read, a->Expected, (size_t)a->Tam) == 0;
    free(n_read);
    closesocket(k);
    return (xthread_result_t)0;
}

void test_concurrent_files(TestResult* r)
{
    t_start(r);
    network_init();
#ifdef _WIN32
    char tmp[MAX_PATH]; GetTempPathA(MAX_PATH, tmp);
    snprintf(g_file_test, sizeof(g_file_test), "%sappsrv_test_file3.bin", tmp);
#else
    snprintf(g_file_test, sizeof(g_file_test), "/tmp/appsrv_test_file3.bin");
#endif
    enum { TAM = 3 * 1024 * 1024 + 777, N = 4 };
    char* datum = (char*)malloc(TAM);
    for (int i = 0; i < TAM; i++) datum[i] = (char)(i * 29 + (i >> 11));
    FILE* f = fopen(g_file_test, "wb");
    T_ASSERT(r, f != 0, "did not create %s", g_file_test);
    fwrite(datum, 1, TAM, f); fclose(f);

    NetServer* s = raises(0, 8 << 20);
    T_ASSERT(r, s != 0, "the server did not start");
    long long e0 = net_server_flushes(s);
    for (int turn = 0; turn < 3; turn++)
    {
        ClientArq cs[N]; Thread* th[N];
        for (int i = 0; i < N; i++) { int st = 0; cs[i].ListenPort = net_server_port(s); cs[i].Expected = datum; cs[i].Tam = TAM; cs[i].Ok = 0; th[i] = thread_create(client_file, &cs[i], &st); }
        for (int i = 0; i < N; i++) thread_join(&th[i]);
        for (int i = 0; i < N; i++) T_ASSERT(r, cs[i].Ok, "round %d, client %d: received file differs from the original", turn, i);
    }
    long long drains = net_server_flushes(s) - e0;
    printf("  send tasks: %lld\n", drains);
#ifdef _WIN32
    T_ASSERT(r, drains > 0, "4 large files at the same time and no send task (the reactor sent everything)");
#endif
    net_server_stop(s);
    free(datum);
    remove(g_file_test);
}

// Cliente que PARA de ler no meio do arquivo por mais que NET_ARQ_SOLTA_MS, duas vezes: o
// servidor solta o bloco em memoria e o rele depois (Windows; no Linux e sendfile). O que
// chega tem de ser o arquivo exato, sem buraco nem repeticao.
void test_sends_file_to_stalled_client(TestResult* r)
{
    t_start(r);
    network_init();
#ifdef _WIN32
    char tmp[MAX_PATH]; GetTempPathA(MAX_PATH, tmp);
    snprintf(g_file_test, sizeof(g_file_test), "%sappsrv_test_file2.bin", tmp);
#else
    snprintf(g_file_test, sizeof(g_file_test), "/tmp/appsrv_test_file2.bin");
#endif
    enum { TAM = 3 * 1024 * 1024 + 4567 };
    char* datum = (char*)malloc(TAM);
    for (int i = 0; i < TAM; i++) datum[i] = (char)(i * 13 + (i >> 9));
    FILE* f = fopen(g_file_test, "wb");
    T_ASSERT(r, f != 0, "did not create %s", g_file_test);
    fwrite(datum, 1, TAM, f); fclose(f);

    NetServer* s = raises(0, 8 << 20);
    T_ASSERT(r, s != 0, "the server did not start");
    SOCKET k = connect_to(net_server_port(s));
    send(k, "A", 1, 0);
    char* n_read = (char*)malloc(TAM);
    int chunks[3] = { 100000, 1000000, TAM - 1100000 };
    int pos = 0;
    for (int i = 0; i < 3; i++)
    {
        if (i > 0) sleep_ms(1200);   // parado: o bloco e solto
        int n = read_all(k, n_read + pos, chunks[i]);
        T_ASSERT(r, n == chunks[i], "snippet %d: received %d of %d bytes", i, n, chunks[i]);
        pos += n;
    }
    T_ASSERT(r, memcmp(n_read, datum, TAM) == 0, "received content differs from the file (block released and re-read wrong)");
    send(k, "ok", 2, 0);
    char b[2];
    T_ASSERT(r, read_all(k, b, 2) == 2 && !memcmp(b, "ok", 2), "after the file the connection did not reply");
    closesocket(k);
    net_server_stop(s);
    free(n_read); free(datum);
    remove(g_file_test);
}


// Muitos clientes LEVES (16, acima de MaxSincronoVolta): o excedente de cada volta vai para o
// pool -- o servidor usa os outros nucleos em vez de virar um nucleo so.
void test_many_clients_use_the_pool(TestResult* r)
{
    t_start(r);
    network_init();
    NetServer* s = raises(0, 8 << 20);
    T_ASSERT(r, s != 0, "the server did not start");
    long long tasks = 0;
    int errors = run_clients(s, 16, 'm', &tasks);
    T_ASSERT(r, errors == 0, "%d wrong or out-of-order echo(es)", errors);
    T_ASSERT(r, tasks > 0, "16 concurrent clients and no task in the pool");
    net_server_stop(s);
}
