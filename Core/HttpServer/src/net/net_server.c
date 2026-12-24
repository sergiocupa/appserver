//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Reator + tarefas no pool. Ver net_server.h.
//
//  Estados de leitura de uma conexao (so o reator muda):
//
//      ARMADO  --bytes chegaram-->  TAREFA  --tarefa terminou-->  ARMADO
//                                     |
//                                     +--protocolo pediu pausa--> PAUSADO --retomar--> ARMADO
//
//  Em TAREFA e PAUSADO a leitura esta fora do poll. A conexao so e encerrada (socket
//  fechado, OnClose) fora de TAREFA: assim OnClose nunca corre junto com OnReceive, e o
//  socket nunca e fechado debaixo de um recv.
//
//  Vida da memoria: Refs conta o reator (1, ate encerrar), cada tarefa na fila/rodando,
//  cada comando pendente e cada net_hold. Quem leva a zero chama OnRelease e libera.

// fopen/snprintf padrao C: o SDL do MSVC os trata como erro (C4996); o codigo e portavel.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "net_server.h"
#include "appserver_log.h"
#include "net_poll.h"
#include "atomics.h"
#include "memory_pool.h"
#include "thread_wait.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
  #define NET_TLS __declspec(thread)
  static long long now_ms(void) { return (long long)GetTickCount64(); }
  static long long now_us(void)
  {
      static LARGE_INTEGER f; LARGE_INTEGER c;
      if (!f.QuadPart) QueryPerformanceFrequency(&f);
      QueryPerformanceCounter(&c);
      return (long long)(c.QuadPart / f.QuadPart) * 1000000LL + (long long)((c.QuadPart % f.QuadPart) * 1000000LL / f.QuadPart);
  }
#else
  #include <time.h>
  #include <signal.h>
  #if defined(__linux__)
    #include <sys/sendfile.h>
  #endif
  #define NET_TLS __thread
  static long long now_ms(void)
  {
      struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
      return (long long)t.tv_sec * 1000LL + t.tv_nsec / 1000000;
  }
  static long long now_us(void)
  {
      struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
      return (long long)t.tv_sec * 1000000LL + t.tv_nsec / 1000;
  }
#endif

#define NET_READ_BLOCK        (64 * 1024)
#define NET_READ_MAX_TASK   (256 * 1024)          // por tarefa: as outras conexoes tambem tem vez
#define NET_FILE_BLOCK        (256 * 1024)
// Envio de arquivo PARADO (o cliente nao le) ha este tempo: o bloco em memoria e solto e
// relido do arquivo quando o socket voltar a aceitar. Medido no Windows: o bloco por conexao
// parada era ~0,35 MB cada; bloco menor resolveria a memoria mas custava -39% de vazao no
// arquivo de 4 MB (e maior nao ganhava nada). So o Windows usa bloco: o Linux usa sendfile.
#define NET_FILE_RELEASE_MS     500
#define NET_DRAIN_MS         2000
#define NET_DRAIN_MAX        (16LL * 1024 * 1024)
#define NET_DEBUG_MS         1000     // so com APPSERVER_DEBUG_REACTOR=1: imprime contadores
#define NET_NO_DEADLINE        0x7fffffffffffffffLL

// Modo sincrono (o reator le e despacha ali mesmo): orcamento de bytes por vez. Passou disto
// (upload grande), o resto vai para uma tarefa. Nao ha orcamento de TEMPO: um despacho lento
// so atrapalha se houver outra conexao esperando -- e isso o reator ve na volta seguinte (mais
// de uma pronta -> paralelo). Medido: com janela de tempo, soluco de 0,5-0,9 ms do Windows
// (15 em 3000) mandava 73% das leituras para o pool sem ninguem mais esperando.
// Rota curta que e lenta de verdade, sempre, a camada HTTP aprende e manda direto ao pool.
#define NET_INLINE_BYTES     (64 * 1024)
#define NET_INLINE_US        500      // so diagnostico: conta despachos acima disto

// Balanco CPU x paralelismo de uma volta do reator: ele mesmo atende ate MaxInlinePerTurn
// conexoes prontas (padrao 1) dentro de NET_TURN_US; as outras vao, em paralelo, para o
// POOL DE TAREFAS do xplatbase. O custo de energia do pool (giro dos workers antes de dormir)
// e ajustado pelo PERFIL do pool (pool_perfil: performance x economia), nao aqui -- o
// servidor nao tem mecanismo de paralelismo proprio para isso. Medido antes de chegar aqui:
//   - tudo em serie no reator: CPU baixa, mas um nucleo so -- com 32 clientes a vazao caia
//     37-83% e a latencia dobrava com 4 clientes;
//   - threads proprias que dormem (sem giro): CPU baixa, mas acordar uma thread por tarefa
//     derrubava a vazao com 32 clientes no Linux (105 mil -> 19 mil req/s).
#define NET_TURN_US         1000
#define NET_INLINE_PER_TURN   1

// SAIDA com o mesmo balanco da leitura: o reator escoa a fila de uma conexao ate NET_TURN_US;
// passou disso e o socket ainda aceita (arquivo, resposta grande), o resto vai para uma TAREFA
// DE ENVIO no pool. Medido no Windows, 4 downloads de 4 MB ao mesmo tempo: o reator ficava
// 91-100% ocupado lendo o arquivo e copiando para o socket, um cliente atras do outro (p99
// +22-32% sobre o servidor antigo, que tinha uma thread por cliente). Uma conexao e escoada
// por um so de cada vez (Escoando): os bytes saem na ordem. No Linux o arquivo sai por
// sendfile, que fica no reator (barato, e so ele bloqueia o SIGPIPE).
#define NET_FLUSH_TASK_US  5000     // por tarefa de envio: as outras conexoes tambem tem vez
enum { FLUSH_OK, FLUSH_ERROR, FLUSH_BUDGET, FLUSH_GIVE_BACK };

enum { STATE_ARMED, STATE_TASK, STATE_PAUSED };
enum { CMD_TASK_END, CMD_READ_END, CMD_REEVALUATE, CMD_RESUME, CMD_TICK };

typedef struct OutputNode
{
    struct OutputNode* Next;
    int     IsFile;          // 0 = bytes em Dados; 1 = trecho de arquivo
    int     Size, Off;         // bytes (ou bloco lido do arquivo) e quanto ja saiu
    FILE*   File;
    int64   Pos;              // posicao no arquivo (sendfile)
    int64   Remaining;         // do arquivo, ainda nao lido
    char*   Block;            // bloco do arquivo em envio
    char    Data[1];
}
OutputNode;

struct NetConnection
{
    NetServer*   Srv;
    SOCKET         S;
    int            Id;
    void*          Ctx;
    char           Remote[64], Local[64];
    xatomic_int    Refs;
    xatomic_int    Busy;
    volatile int   PauseRequested;

    // reator
    int            State;
    unsigned       Interest;
    bool           Ended;
    bool           ReadEnded;     // o outro lado fechou o envio (recv devolveu 0)
    bool           Draining;       // envio fechado, descartando o que ainda chega
    long long      DrainEnd;
    int64          Drained;
    volatile long long LastActivity;  // ms da ultima leitura
    struct NetConnection *Next, *Prev;
    struct NetConnection *NextDead;

    // saida (Lock)
    xmutex_t       Lock;
    OutputNode       *Head, *Tail;
    int64          Pending;
    long long      LastSend;    // ms do ultimo byte que o socket aceitou (bloco parado: NET_FILE_RELEASE_MS)
    bool           Flushing;       // tarefa de envio rodando: so ela escoa a fila (o reator nao arma escrita)
    bool           Closed;        // socket fechado: nada mais sai
    bool           CloseRequested;    // fechar ja (erro, fila estourada, net_close)
    bool           CloseAfterSend;    // fechar depois de escoar e de terminar o que esta em andamento
};

typedef struct { NetConnection* C; int Type; } Cmd;

struct NetServer
{
    NetConfig     Cfg;
    char          Refusal[512];
    int           RefusalLen;
    NetProtocol  Proto;
    void*         Ctx;
    SOCKET        Listener;
    int           Port;
    NetPoll*      Poll;
    Thread*       Reactor;
    volatile int  Stop;
    ThreadPool*   Pool;

    xmutex_t      CmdLock;
    bool          Finished;       // under CmdLock; no more reactor commands accepted
    xmutex_t      LifeLock;
    xcond_t       LifeCond;
    int           LiveConnections;       // includes closed connections retained by protocol/tasks
    Cmd*          Cmds;  int NCmd, CapCmd;
    Cmd*          Proc;  int CapProc;       // lote em processamento (so o reator)

    NetConnection*   List;
    int           ConnectionCount;
    NetConnection*   Dead;

    // sincrono x assincrono (so o reator mexe)
    char*         BufInline;      // buffer de leitura do modo sincrono
    int           LiveTasks;   // leituras no pool ainda nao devolvidas
    xatomic_int   InlineCount, TaskCount;   // diagnostico: leituras de cada modo
    xatomic_int   FlushCount;                 // diagnostico: tarefas de envio
    // diagnostico: POR QUE foi para o pool (APPSERVER_DEBUG_REACTOR=1 imprime a cada 1 s)
    long long     ReasonCount, ReasonTime, ReasonBytes, SlowInline;
    bool          Debug;
    long long     MaxInlineUs;

    // prazos (ms; NET_NO_DEADLINE = nenhum). O reator dorme ate o menor deles, ou para sempre.
    long long     SweepDeadline;     // conexao ociosa mais antiga / fim de dreno (pode ser cedo: e so revisto)
    long long     TickDeadline;      // pedido pelo protocolo (OnTick)
    bool          TickRequested;     // net_request_tick
    xatomic_int   Wakeups;
};

static void set_sweep_deadline(NetServer* s, long long t) { if (t < s->SweepDeadline) s->SweepDeadline = t; }

static xatomic_int g_total;
static char g_listener_tag;   // Dado do socket de escuta no poll

int net_connections_total(void) { return atomic_get_inline(&g_total); }

// ---- referencias -------------------------------------------------------------------------

void net_hold(NetConnection* c) { atomic_add_inline(&c->Refs, 1); }

static void queue_free(NetConnection* c)
{
    OutputNode* n = c->Head;
    while (n)
    {
        OutputNode* p = n->Next;
        if (n->File) fclose(n->File);
        memop_free_raw(n->Block);
        memop_free_raw(n);
        n = p;
    }
    c->Head = c->Tail = 0;
    c->Pending = 0;
}

void net_release(NetConnection* c)
{
    if (atomic_add_inline(&c->Refs, -1) != 1) return;   // devolve o valor ANTERIOR
    NetServer* s = c->Srv;
    if (c->Ctx && s->Proto.OnRelease) s->Proto.OnRelease(c->Ctx);
    queue_free(c);
    thread_mutex_destroy_inline(&c->Lock);
    memop_free_raw(c);
    thread_mutex_lock_inline(&s->LifeLock);
    s->LiveConnections--;
    thread_cond_signal_inline(&s->LifeCond);
    thread_mutex_unlock_inline(&s->LifeLock);
}

// ---- comandos para o reator --------------------------------------------------------------

static void post_command(NetServer* s, NetConnection* c, int type)
{
    net_hold(c);   // o comando segura a conexao ate ser processado
    thread_mutex_lock_inline(&s->CmdLock);
    if (s->Finished) { thread_mutex_unlock_inline(&s->CmdLock); net_release(c); return; }
    if (s->NCmd == s->CapCmd)
    {
        int cap = s->CapCmd ? s->CapCmd * 2 : 256;
        Cmd* n = (Cmd*)memop_realloc_raw(s->Cmds, (size_t)cap * sizeof(Cmd));
        if (!n) { thread_mutex_unlock_inline(&s->CmdLock); net_release(c); return; }
        s->Cmds = n; s->CapCmd = cap;
    }
    s->Cmds[s->NCmd].C = c;
    s->Cmds[s->NCmd].Type = type;
    s->NCmd++;
    // Wake under the lock: destruction cannot free Poll between enqueue and wake.
    net_poll_wake(s->Poll);
    thread_mutex_unlock_inline(&s->CmdLock);
}

// ---- acessores ---------------------------------------------------------------------------

void*       net_context(NetConnection* c) { return c->Ctx; }
const char* net_remote(NetConnection* c)   { return c->Remote; }
const char* net_local(NetConnection* c)    { return c->Local; }
int         net_id(NetConnection* c)       { return c->Id; }
int         net_server_port(NetServer* s) { return s->Port; }
int         net_server_connections(NetServer* s) { return s->ConnectionCount; }

void net_add_busy(NetConnection* c, int delta)
{
    int before = atomic_add_inline(&c->Busy, delta);
    if (delta < 0 && before + delta == 0) post_command(c->Srv, c, CMD_REEVALUATE);   // pode estar esperando para fechar
}

void net_pause_read(NetConnection* c)  { c->PauseRequested = 1; }

void net_resume_read(NetConnection* c)
{
    c->PauseRequested = 0;
    post_command(c->Srv, c, CMD_RESUME);
}

// ---- saida -------------------------------------------------------------------------------

// Tenta escoar a fila. Chamar com Lock. deadline_us > 0: para ao passar dele (FLUSH_BUDGET) com
// o socket ainda aceitando. tarefa: chamada de uma tarefa de envio (no Linux, arquivo volta
// ao reator: FLUSH_GIVE_BACK). FLUSH_OK = fila vazia ou socket cheio; FLUSH_ERROR = socket deu erro.
static int flush_locked(NetConnection* c, long long deadline_us, bool in_task)
{
    (void)in_task;
    while (c->Head)
    {
        if (deadline_us > 0 && now_us() > deadline_us) return FLUSH_BUDGET;
        OutputNode* n = c->Head;
        const char* p; int missing;
#if defined(__linux__)
        if (n->IsFile)
        {
            // sendfile: o kernel manda do cache de paginas direto para o socket -- sem bloco em
            // memoria, sem copia, sem o reator ler o disco. So o reator chama isto, e o SIGPIPE
            // esta bloqueado nele: sendfile nao aceita MSG_NOSIGNAL. Tarefa devolve ao reator.
            if (in_task) return FLUSH_GIVE_BACK;
            while (n->Remaining > 0)
            {
                off_t off = (off_t)n->Pos;
                size_t wanted = n->Remaining > (1 << 20) ? (size_t)(1 << 20) : (size_t)n->Remaining;
                ssize_t k = sendfile(c->S, fileno(n->File), &off, wanted);
                if (k > 0) { n->Pos += k; n->Remaining -= k; continue; }
                if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return FLUSH_OK;   // socket cheio
                if (k < 0 && errno == EINTR) continue;
                return FLUSH_ERROR;   // erro, ou o arquivo encurtou (k == 0): resposta truncada, fecha
            }
            goto next_node;
        }
#endif
        if (n->IsFile)
        {
            if (n->Off == n->Size)
            {
                if (n->Remaining == 0) goto next_node;
                if (!n->Block) { n->Block = (char*)memop_alloc_raw(NET_FILE_BLOCK); if (!n->Block) return FLUSH_ERROR; }
                int wanted = n->Remaining > NET_FILE_BLOCK ? NET_FILE_BLOCK : (int)n->Remaining;
                size_t n_read = fread(n->Block, 1, (size_t)wanted, n->File);
                // arquivo encurtou no meio do envio: o Content-Length ja foi, a resposta
                // ficaria truncada -- so resta fechar a conexao
                if (n_read == 0) return FLUSH_ERROR;
                n->Size = (int)n_read; n->Off = 0; n->Remaining -= (int64)n_read;
            }
            p = n->Block + n->Off; missing = n->Size - n->Off;
        }
        else
        {
            p = n->Data + n->Off; missing = n->Size - n->Off;
        }
        while (missing > 0)
        {
            int k = send(c->S, p, missing, NET_SEND_FLAGS);
            if (k > 0)
            {
                p += k; missing -= k; n->Off += k; if (!n->IsFile) c->Pending -= k; c->LastSend = now_ms();
                if (missing > 0 && deadline_us > 0 && now_us() > deadline_us) return FLUSH_BUDGET;
                continue;
            }
            if (k < 0 && net_last_error_would_block()) return FLUSH_OK;   // socket cheio: o reator avisa
            if (k < 0 && WSAGetLastError() == WSAEINTR) continue;
            return FLUSH_ERROR;
        }
        if (n->IsFile && n->Remaining > 0) continue;   // proximo bloco do mesmo arquivo
    next_node:
        c->Head = n->Next;
        if (!c->Head) c->Tail = 0;
        if (n->File) fclose(n->File);
        memop_free_raw(n->Block);
        memop_free_raw(n);
    }
    return FLUSH_OK;
}

// Solta o bloco de um envio de arquivo parado: volta no arquivo o que nao saiu, para reler
// quando o socket aceitar de novo. Chamar com Lock. Sem conseguir voltar, mantem o bloco.
static void release_block_locked(OutputNode* n)
{
    int missing = n->Size - n->Off;
    if (missing > 0 && fseek(n->File, -(long)missing, SEEK_CUR) != 0) return;
    n->Remaining += missing;
    n->Size = n->Off = 0;
    memop_free_raw(n->Block);
    n->Block = 0;
}

static void enqueue_locked(NetConnection* c, OutputNode* n)
{
    n->Next = 0;
    if (c->Tail) c->Tail->Next = n; else c->Head = n;
    c->Tail = n;
}

bool net_send(NetConnection* c, const void* data, int n)
{
    if (n <= 0) return true;
    const char* p = (const char*)data;
    bool wake = false, ok = true;

    thread_mutex_lock_inline(&c->Lock);
    if (c->Closed || c->CloseRequested) { thread_mutex_unlock_inline(&c->Lock); return false; }

    // Fila vazia: tenta mandar direto, sem copiar. O comum (resposta pequena, socket com
    // espaco) termina aqui, sem passar pelo reator.
    if (!c->Head)
    {
        while (n > 0)
        {
            int k = send(c->S, p, n, NET_SEND_FLAGS);
            if (k > 0) { p += k; n -= k; continue; }
            if (k < 0 && net_last_error_would_block()) break;
            if (k < 0 && WSAGetLastError() == WSAEINTR) continue;
            c->CloseRequested = true; ok = false; wake = true;
            break;
        }
    }

    if (ok && n > 0)
    {
        if (c->Pending + n > c->Srv->Cfg.MaxOutputQueue)
        {
            // Cliente que nao le (ou le muito devagar): segurar tudo em memoria derruba o
            // servidor. A conexao cai; ele reconecta se quiser.
            c->CloseRequested = true; ok = false; wake = true;
        }
        else
        {
            OutputNode* no = (OutputNode*)memop_alloc_raw(sizeof(OutputNode) + (size_t)n);
            if (!no) { c->CloseRequested = true; ok = false; wake = true; }
            else
            {
                memset(no, 0, sizeof(OutputNode));
                memcpy(no->Data, p, (size_t)n);
                no->Size = n;
                bool was_empty = c->Head == 0;
                enqueue_locked(c, no);
                c->Pending += n;
                wake = was_empty;   // o reator precisa armar a escrita
            }
        }
    }
    thread_mutex_unlock_inline(&c->Lock);
    if (wake) post_command(c->Srv, c, CMD_REEVALUATE);
    return ok;
}

bool net_send_file(NetConnection* c, const char* path_text, int64 start_pos, int64 length)
{
    FILE* f = fopen(path_text, "rb");
    if (!f) return false;
#ifdef _WIN32
    _fseeki64(f, 0, SEEK_END); int64 total = _ftelli64(f);
    _fseeki64(f, start_pos, SEEK_SET);
#else
    fseeko(f, 0, SEEK_END); int64 total = (int64)ftello(f);
    fseeko(f, (off_t)start_pos, SEEK_SET);
#endif
    if (start_pos < 0 || start_pos > total) { fclose(f); return false; }
    if (length < 0 || start_pos + length > total) length = total - start_pos;

    OutputNode* no = (OutputNode*)memop_calloc_raw(1, sizeof(OutputNode));
    if (!no) { fclose(f); return false; }
    no->IsFile = 1; no->File = f; no->Pos = start_pos; no->Remaining = length;

    bool ok = true, wake = false;
    thread_mutex_lock_inline(&c->Lock);
    if (c->Closed || c->CloseRequested) ok = false;
    else
    {
        enqueue_locked(c, no);
        wake = true;   // arquivo sai pela fila, em blocos: reator, ou tarefa de envio se for grande
    }
    thread_mutex_unlock_inline(&c->Lock);
    if (!ok) { fclose(f); memop_free_raw(no); return false; }
    if (wake) post_command(c->Srv, c, CMD_REEVALUATE);
    return true;
}

void net_close(NetConnection* c, bool after_send)
{
    thread_mutex_lock_inline(&c->Lock);
    if (after_send) c->CloseAfterSend = true; else c->CloseRequested = true;
    thread_mutex_unlock_inline(&c->Lock);
    post_command(c->Srv, c, CMD_REEVALUATE);
}

// ---- tarefa de envio (pool) --------------------------------------------------------------

// Escoa a fila fora do reator, ate o socket encher, a fila acabar ou NET_FLUSH_TASK_US; e
// devolve a conexao ao reator (que rearma a escrita, continua ou fecha). Enquanto ela roda,
// Escoando impede o reator de escoar a mesma conexao: os bytes saem na ordem.
static void flush_task(void* arg)
{
    NetConnection* c = (NetConnection*)arg;
    thread_mutex_lock_inline(&c->Lock);
    int r = c->Closed ? FLUSH_OK : flush_locked(c, now_us() + NET_FLUSH_TASK_US, true);
    if (r == FLUSH_ERROR) c->CloseRequested = true;
    c->Flushing = false;
    thread_mutex_unlock_inline(&c->Lock);
    post_command(c->Srv, c, CMD_REEVALUATE);
    net_release(c);   // a referencia da tarefa
}

static void submit_flush(NetServer* s, NetConnection* c)
{
    net_hold(c);
    atomic_add_inline(&s->FlushCount, 1);
    bool ok = s->Pool ? pool_submit_relative(s->Pool, flush_task, c) : pool_submit(flush_task, c);
    if (!ok) flush_task(c);   // pool recusou: escoa aqui mesmo (degradado, mas nao perde)
}

long long net_server_flushes(NetServer* s) { return atomic_get_inline(&s->FlushCount); }

// ---- reator: interesse, encerramento -----------------------------------------------------

static void update_interest(NetServer* s, NetConnection* c)
{
    if (c->Ended) return;
    unsigned in = 0;
    if (c->State == STATE_ARMED && !c->ReadEnded) in |= NET_POLL_READ;
    thread_mutex_lock_inline(&c->Lock);
    if (c->Head && !c->Closed && !c->Flushing) in |= NET_POLL_WRITE;
    thread_mutex_unlock_inline(&c->Lock);
    if (in != c->Interest)
    {
        net_poll_set(s->Poll, c->S, in, c);
        c->Interest = in;
    }
}

static void end_connection(NetServer* s, NetConnection* c)
{
    if (c->Ended) return;
    c->Ended = true;
    net_poll_remove(s->Poll, c->S);

    thread_mutex_lock_inline(&c->Lock);
    c->Closed = true;
    queue_free(c);
    closesocket(c->S);
    thread_mutex_unlock_inline(&c->Lock);

    if (c->Prev) c->Prev->Next = c->Next; else s->List = c->Next;
    if (c->Next) c->Next->Prev = c->Prev;
    c->Next = c->Prev = 0;
    s->ConnectionCount--;
    atomic_add_inline(&g_total, -1);

    if (c->Ctx && s->Proto.OnClose) s->Proto.OnClose(c);

    // A referencia do reator so e solta no fim do lote de eventos: um evento posterior do
    // mesmo lote ainda pode apontar para esta conexao.
    c->NextDead = s->Dead;
    s->Dead = c;
}

// Decide o que fazer com a conexao depois de qualquer mudanca. So no reator.
static void reevaluate(NetServer* s, NetConnection* c)
{
    if (c->Ended) return;
    thread_mutex_lock_inline(&c->Lock);
    int r = FLUSH_OK;
    if (c->Closed || c->CloseRequested) r = FLUSH_ERROR;
    else if (!c->Flushing) r = flush_locked(c, now_us() + NET_TURN_US, false);   // tarefa de envio rodando: ela escoa
    if (r == FLUSH_ERROR) c->CloseRequested = true;
    bool send_outside = r == FLUSH_BUDGET;   // muito a mandar: o resto vai para uma tarefa
    if (send_outside) c->Flushing = true;
    bool flushing = c->Flushing;
    bool is_empty   = c->Head == 0;
    bool ja      = c->CloseRequested || c->Closed;
    bool close_after  = c->CloseAfterSend;
    bool has_block   = !flushing && c->Head && c->Head->IsFile && c->Head->Block;   // arquivo com bloco esperando o socket
    long long ult = c->LastSend;
    thread_mutex_unlock_inline(&c->Lock);
    if (has_block) set_sweep_deadline(s, ult + NET_FILE_RELEASE_MS);
    if (send_outside) submit_flush(s, c);

    if (ja)
    {
        if (c->State != STATE_TASK && !flushing) { end_connection(s, c); return; }
        // tarefa (de leitura ou de envio) rodando: sai do poll e espera ela devolver, ai encerra
        if (c->Interest) { net_poll_set(s->Poll, c->S, 0, c); c->Interest = 0; }
        return;
    }
    if (close_after && is_empty && !flushing && atomic_get_inline(&c->Busy) == 0 && c->State != STATE_TASK)
    {
        if (c->ReadEnded) { end_connection(s, c); return; }
        if (!c->Draining)
        {
            shutdown(c->S, SD_SEND);
            c->Draining = true;
            c->DrainEnd = now_ms() + NET_DRAIN_MS;
            set_sweep_deadline(s, c->DrainEnd);
            c->State = STATE_ARMED;   // le (e descarta) ate o cliente fechar
        }
    }
    update_interest(s, c);
}

// ---- tarefa de leitura (pool) ------------------------------------------------------------

// ---- leitura -----------------------------------------------------------------------------
//
// O reator decide a cada volta, pelo TEMPO:
//
//   SINCRONO (o normal): as conexoes prontas sao lidas e despachadas (OnReceive) pelo proprio
//     reator, uma depois da outra, enquanto a volta couber em NET_TURN_US. Sem tarefa, sem
//     acordar outra thread: com requisicoes curtas, mesmo varios clientes cabem aqui.
//   ASSINCRONO (por demanda): o que nao couber no orcamento da volta -- muito trabalho de uma
//     vez -- vai para tarefas do pool, em paralelo.
//
// O pool so trabalha quando o volume justifica. Nos dois modos continua valendo: uma conexao
// e lida por um so de cada vez, e os bytes chegam ao protocolo na ordem.

enum { READ_EMPTY, READ_END, READ_BUDGET };

// Le o que houver (sem bloquear) e entrega ao protocolo, ate esvaziar, o outro lado fechar,
// ou acabar o orcamento (bytes; tempo, se deadline_us > 0).
static int read_connection(NetServer* s, NetConnection* c, char* buf, int64 max_bytes, long long deadline_us)
{
    int64 total = 0;
    for (;;)
    {
        int k = recv(c->S, buf, NET_READ_BLOCK, 0);
        if (k > 0)
        {
            c->LastActivity = now_ms();
            if (c->Draining)
            {
                c->Drained += k;
                if (c->Drained > NET_DRAIN_MAX) return READ_END;
                continue;
            }
            s->Proto.OnReceive(c, (const byte*)buf, k);
            total += k;
            if (c->PauseRequested || c->CloseRequested) return READ_EMPTY;
            if (total >= max_bytes) return READ_BUDGET;          // ainda pode haver dado
            if (deadline_us > 0 && now_us() > deadline_us) return READ_BUDGET;
            continue;
        }
        if (k == 0) return READ_END;
        if (net_last_error_would_block()) return READ_EMPTY;
        if (WSAGetLastError() == WSAEINTR) continue;
        return READ_END;   // erro de conexao
    }
}

static NET_TLS char* t_buf;
static NET_TLS int   t_reactor;   // 1 na thread do reator

bool net_in_reactor(void) { return t_reactor != 0; }

static void read_task(void* arg)
{
    NetConnection* c = (NetConnection*)arg;
    NetServer* s = c->Srv;
    if (!t_buf) t_buf = (char*)memop_alloc_raw(NET_READ_BLOCK);
    int r = t_buf ? read_connection(s, c, t_buf, NET_READ_MAX_TASK, 0) : READ_END;
    // READ_BUDGET: ainda ha dado; o reator rearma e, por nivel, a conexao volta ja
    post_command(s, c, r == READ_END ? CMD_READ_END : CMD_TASK_END);
    net_release(c);   // a referencia da tarefa
}

static void submit_read(NetServer* s, NetConnection* c)
{
    c->State = STATE_TASK;
    update_interest(s, c);   // tira a leitura do poll enquanto a tarefa roda
    net_hold(c);
    s->LiveTasks++;
    atomic_add_inline(&s->TaskCount, 1);
    bool ok = s->Pool ? pool_submit_relative(s->Pool, read_task, c) : pool_submit(read_task, c);
    if (!ok) read_task(c);   // pool recusou: le aqui mesmo (degradado, mas nao perde)
}

static void finish_read(NetServer* s, NetConnection* c, bool read_ended);

// Modo sincrono: o proprio reator le e despacha.
static void read_inline(NetServer* s, NetConnection* c)
{
    atomic_add_inline(&s->InlineCount, 1);
    c->State = STATE_TASK;   // durante o despacho nada encerra a conexao
    long long t0 = now_us();
    // Limite de BYTES e de TEMPO. So bytes nao bastava: pedidos tem dezenas de bytes, e um
    // cliente rapido (manda o proximo assim que recebe a resposta) prendia o reator nesta
    // conexao por dezenas de ms enquanto as outras esperavam -- medido: p99 de ~30 ms no
    // arquivo de 64 KB, atendimento no reator de ate 68 ms.
    int r = read_connection(s, c, s->BufInline, NET_INLINE_BYTES, t0 + NET_TURN_US);
    long long dur = now_us() - t0;
    if (dur > s->MaxInlineUs) s->MaxInlineUs = dur;
    if (dur > NET_INLINE_US) s->SlowInline++;
    if (r == READ_BUDGET)
    {
        // Muito dado de uma vez (upload) ou a conexao segue mandando (cliente rapido): o resto
        // vai para uma tarefa -- o reator nao pode ficar preso numa conexao so.
        if (dur > NET_TURN_US) s->ReasonTime++; else s->ReasonBytes++;
        c->State = STATE_ARMED;
        submit_read(s, c);
        return;
    }
    finish_read(s, c, r == READ_END);
}

void net_request_tick(NetConnection* c) { post_command(c->Srv, c, CMD_TICK); }

bool net_submit(NetConnection* c, void (*fn)(void*), void* arg)
{
    NetServer* s = c->Srv;
    return s->Pool ? pool_submit_relative(s->Pool, fn, arg) : pool_submit(fn, arg);
}

long long net_server_wakeups(NetServer* s) { return atomic_get_inline(&s->Wakeups); }

void net_server_counters(NetServer* s, long long* inline_, long long* task_count)
{
    if (inline_) *inline_ = atomic_get_inline(&s->InlineCount);
    if (task_count) *task_count = atomic_get_inline(&s->TaskCount);
}

// ---- reator ------------------------------------------------------------------------------

static void format_address(struct sockaddr_in* a, char* out, int cap)
{
    char ip[INET_ADDRSTRLEN] = "?";
    InetNtop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    snprintf(out, (size_t)cap, "%s:%d", ip, ntohs(a->sin_port));
}

static void accept_connections(NetServer* s)
{
    for (;;)
    {
        struct sockaddr_in a; socklen_t al = sizeof(a);
        SOCKET k = accept(s->Listener, (struct sockaddr*)&a, &al);
        if (k == INVALID_SOCKET) return;   // would-block (fila de accept vazia) ou erro passageiro

        net_set_nonblocking(k, 1);
        net_set_nodelay(k);

        if (s->ConnectionCount >= s->Cfg.MaxConnections)
        {
            if (s->RefusalLen > 0) send(k, s->Refusal, s->RefusalLen, NET_SEND_FLAGS);
            closesocket(k);
            continue;
        }

        NetConnection* c = (NetConnection*)memop_calloc_raw(1, sizeof(NetConnection));
        if (!c) { closesocket(k); continue; }
        c->Srv = s; c->S = k; c->Id = (int)k;
        thread_mutex_lock_inline(&s->LifeLock);
        s->LiveConnections++;
        thread_mutex_unlock_inline(&s->LifeLock);
        thread_mutex_init_inline(&c->Lock);
        atomic_set_inline(&c->Refs, 1);   // a do reator
        format_address(&a, c->Remote, sizeof(c->Remote));
        struct sockaddr_in l; socklen_t ll = sizeof(l);
        if (getsockname(k, (struct sockaddr*)&l, &ll) == 0) format_address(&l, c->Local, sizeof(c->Local));
        c->State = STATE_ARMED;
        c->LastActivity = now_ms();
        c->LastSend = c->LastActivity;
        if (s->Cfg.IdleMs > 0) set_sweep_deadline(s, c->LastActivity + s->Cfg.IdleMs);

        c->Next = s->List; if (s->List) s->List->Prev = c; s->List = c;
        s->ConnectionCount++;
        atomic_add_inline(&g_total, 1);

        c->Ctx = s->Proto.OnOpen ? s->Proto.OnOpen(c, s->Ctx) : 0;
        if (!c->Ctx) { end_connection(s, c); continue; }
        update_interest(s, c);
    }
}

static void process_commands(NetServer* s)
{
    // Troca os dois vetores: quem posta passa a escrever no outro enquanto este e processado
    // sem lock. Nenhum dos dois e liberado; so crescem.
    thread_mutex_lock_inline(&s->CmdLock);
    Cmd* batch = s->Cmds; int n = s->NCmd; int cap = s->CapCmd;
    s->Cmds = s->Proc; s->CapCmd = s->CapProc; s->NCmd = 0;
    s->Proc = batch; s->CapProc = cap;
    thread_mutex_unlock_inline(&s->CmdLock);

    for (int i = 0; i < n; i++)
    {
        NetConnection* c = batch[i].C;
        switch (batch[i].Type)
        {
        case CMD_TASK_END:
        case CMD_READ_END:
            s->LiveTasks--;   // so tarefas postam FIM_*; o modo sincrono conclui direto
            finish_read(s, c, batch[i].Type == CMD_READ_END);
            break;
        case CMD_TICK:
            s->TickRequested = true;
            break;
        case CMD_RESUME:
            if (!c->Ended && c->State == STATE_PAUSED && !c->ReadEnded && !c->PauseRequested) c->State = STATE_ARMED;
            reevaluate(s, c);
            break;
        default:
            reevaluate(s, c);
            break;
        }
        net_release(c);   // a referencia do comando
    }
}

// A leitura (tarefa ou sincrona) terminou. fim = o outro lado fechou ou deu erro: nao ha
// mais o que ler; termina o que estiver em andamento e o que estiver na fila, depois fecha.
static void finish_read(NetServer* s, NetConnection* c, bool read_ended)
{
    if (!c->Ended)
    {
        if (!read_ended) c->State = c->PauseRequested ? STATE_PAUSED : STATE_ARMED;
        else
        {
            c->State = STATE_PAUSED;
            c->ReadEnded = true;
            thread_mutex_lock_inline(&c->Lock); c->CloseAfterSend = true; thread_mutex_unlock_inline(&c->Lock);
            if (c->Ctx && s->Proto.OnReadEnd) s->Proto.OnReadEnd(c);
        }
    }
    reevaluate(s, c);
}

// Encerra o que venceu (dreno, ociosidade) e recalcula o proximo prazo. A atividade de uma
// conexao so EMPURRA o prazo dela para frente: o prazo guardado pode estar cedo (o reator
// acorda, nada venceu, recalcula) mas nunca tarde.
static void sweep(NetServer* s)
{
    long long now = now_ms();
    long long next_due = NET_NO_DEADLINE;
    NetConnection* c = s->List;
    while (c)
    {
        NetConnection* proxc = c->Next;
        bool flushing;
        {   // envio de arquivo parado (cliente que nao le): solta o bloco
            thread_mutex_lock_inline(&c->Lock);
            flushing = c->Flushing;   // tarefa de envio rodando: o bloco e dela
            OutputNode* n = c->Head;
            if (!flushing && n && n->IsFile && n->Block)
            {
                long long release_at = c->LastSend + NET_FILE_RELEASE_MS;
                if (now >= release_at) release_block_locked(n);
                else if (release_at < next_due) next_due = release_at;
            }
            thread_mutex_unlock_inline(&c->Lock);
        }
        if (c->Draining)
        {
            if (now > c->DrainEnd)
            {
                // com tarefa rodando o socket nao pode fechar debaixo do recv/send dela: pede, e o
                // fim da tarefa (CMD_FIM_* ou o reavalia da tarefa de envio) encerra
                if (c->State != STATE_TASK && !flushing) end_connection(s, c);
                else { thread_mutex_lock_inline(&c->Lock); c->CloseRequested = true; thread_mutex_unlock_inline(&c->Lock); }
            }
            else if (c->DrainEnd < next_due) next_due = c->DrainEnd;
        }
        else if (c->State == STATE_ARMED && atomic_get_inline(&c->Busy) == 0 && s->Cfg.IdleMs > 0)
        {
            long long release_at = c->LastActivity + s->Cfg.IdleMs;
            if (now > release_at)
            {
                thread_mutex_lock_inline(&c->Lock);
                bool is_empty = c->Head == 0 && !c->Flushing;
                thread_mutex_unlock_inline(&c->Lock);
                if (is_empty) { end_connection(s, c); c = proxc; continue; }
            }
            if (release_at < next_due) next_due = release_at;
        }
        else if (s->Cfg.IdleMs > 0)
        {
            // ocupada, em tarefa ou pausada: volta a ser candidata quando liberar; revisita
            // no prazo de ociosidade a partir de agora
            long long release_at = now + s->Cfg.IdleMs;
            if (release_at < next_due) next_due = release_at;
        }
        c = proxc;
    }
    s->SweepDeadline = next_due;
}

static void free_dead(NetServer* s)
{
    while (s->Dead)
    {
        NetConnection* c = s->Dead;
        s->Dead = c->NextDead;
        net_release(c);   // a referencia do reator
    }
}

static xthread_result_t reactor_main(void* arg)
{
    NetServer* s = (NetServer*)arg;
    t_reactor = 1;
#ifndef _WIN32
    {
        // sendfile (escoa) pode escrever num socket que o cliente fechou: sem isto, SIGPIPE
        // mataria o processo. Bloqueado so nesta thread.
        sigset_t ss; sigemptyset(&ss); sigaddset(&ss, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &ss, 0);
    }
#endif
    NetPollEvent ev[256];
    NetConnection* ready_list[256];
    long long next_debug = now_ms() + NET_DEBUG_MS;
    s->SweepDeadline = NET_NO_DEADLINE;
    s->TickRequested = true;   // pergunta ao protocolo se ele precisa de relogio

    while (!s->Stop)
    {
        // Dorme ate o menor prazo pendente -- ou para sempre, se nao ha nenhum. Parado e sem
        // conexao ociosa a vencer, o reator nao acorda (bateria).
        long long target = s->SweepDeadline < s->TickDeadline ? s->SweepDeadline : s->TickDeadline;
        if (s->Debug && next_debug < target) target = next_debug;
        if (s->TickRequested) target = 0;
        int wait_ms;
        if (target == NET_NO_DEADLINE) wait_ms = -1;
        else
        {
            long long d = target - now_ms();
            wait_ms = d <= 0 ? 0 : (d > 0x7fffffff ? 0x7fffffff : (int)d);
        }
        int n = net_poll_wait(s->Poll, ev, 256, wait_ms);
        atomic_add_inline(&s->Wakeups, 1);
        process_commands(s);
        int np = 0;
        for (int i = 0; i < n; i++)
        {
            if (ev[i].Data == &g_listener_tag) { accept_connections(s); continue; }
            NetConnection* c = (NetConnection*)ev[i].Data;
            if (c->Ended) continue;
            if (ev[i].Events & NET_POLL_WRITE) reevaluate(s, c);   // escoa a fila
            if (c->Ended) continue;
            if ((ev[i].Events & (NET_POLL_READ | NET_POLL_END)) && c->State == STATE_ARMED) ready_list[np++] = c;
            else if ((ev[i].Events & NET_POLL_END) && c->State != STATE_TASK) end_connection(s, c);
        }
        // O EXCEDENTE vai primeiro para o pool (comeca a trabalhar em paralelo ja); depois o
        // reator atende as suas, ate MaxInlinePerTurn e dentro do orcamento de tempo. Tarefas
        // ja rodando nao impedem: sao outras conexoes.
        if (np > 0)
        {
            int inline_n = np < s->Cfg.MaxInlinePerTurn ? np : s->Cfg.MaxInlinePerTurn;
            for (int i = inline_n; i < np; i++)
            {
                NetConnection* c = ready_list[i];
                if (c->Ended || c->State != STATE_ARMED) continue;
                s->ReasonCount++;
                submit_read(s, c);
            }
            long long start_us = now_us();
            for (int i = 0; i < inline_n; i++)
            {
                NetConnection* c = ready_list[i];
                if (c->Ended || c->State != STATE_ARMED) continue;
                if (now_us() - start_us < NET_TURN_US) read_inline(s, c);
                else { s->ReasonTime++; submit_read(s, c); }
            }
        }
        long long now = now_ms();
        if (now >= s->SweepDeadline) sweep(s);
        if (s->TickRequested || now >= s->TickDeadline)
        {
            s->TickRequested = false;
            int r = s->Proto.OnTick ? s->Proto.OnTick(s->Ctx) : -1;
            s->TickDeadline = r < 0 ? NET_NO_DEADLINE : now + r;
        }
        if (s->Debug && now >= next_debug)
        {
            fprintf(stderr, "[reactor] wakeups=%d inline=%d tasks=%d | to the pool: excess=%lld time=%lld bytes=%lld | inline >%d us: %lld, max %lld us\n",
                    atomic_get_inline(&s->Wakeups), atomic_get_inline(&s->InlineCount), atomic_get_inline(&s->TaskCount),
                    s->ReasonCount, s->ReasonTime, s->ReasonBytes, NET_INLINE_US, s->SlowInline, s->MaxInlineUs);
            next_debug = now + NET_DEBUG_MS;
        }
        free_dead(s);
    }

    // Stop accepts first. A protocol callback must never race OnClose: wait for each
    // read/send task before closing its socket. Long handlers retain the closed connection.
    closesocket(s->Listener); s->Listener = INVALID_SOCKET;
    while (s->List)
    {
        process_commands(s);
        for (NetConnection* c = s->List; c; )
        {
            NetConnection* next_due = c->Next;
            thread_mutex_lock_inline(&c->Lock);
            c->CloseRequested = true;
            bool busy = c->State == STATE_TASK || c->Flushing;
            thread_mutex_unlock_inline(&c->Lock);
            if (!busy) end_connection(s, c);
            else if (c->Interest) { net_poll_set(s->Poll, c->S, 0, c); c->Interest = 0; }
            c = next_due;
        }
        free_dead(s);
        if (s->List) net_poll_wait(s->Poll, ev, 256, 20);
    }
    // A late continuation can still own a connection. It no longer needs a reactor;
    // commands after this point are discarded while its own reference keeps Srv alive.
    thread_mutex_lock_inline(&s->CmdLock);
    s->Finished = true;
    int n_pending = s->NCmd; s->NCmd = 0;
    thread_mutex_unlock_inline(&s->CmdLock);
    for (int i = 0; i < n_pending; i++) net_release(s->Cmds[i].C);
    free_dead(s);
    return (xthread_result_t)0;
}

NetServer* net_server_create(const NetConfig* cfg, const NetProtocol* proto, void* ctx)
{
    NetServer* s = (NetServer*)memop_calloc_raw(1, sizeof(NetServer));
    if (!s) return 0;
    s->Cfg = *cfg;
    if (s->Cfg.MaxConnections <= 0) s->Cfg.MaxConnections = 512;
    if (s->Cfg.MaxOutputQueue <= 0) s->Cfg.MaxOutputQueue = 8LL * 1024 * 1024;
    if (s->Cfg.MaxInlinePerTurn <= 0) s->Cfg.MaxInlinePerTurn = NET_INLINE_PER_TURN;
    if (cfg->FullRefusal)
    {
        snprintf(s->Refusal, sizeof(s->Refusal), "%s", cfg->FullRefusal);
        s->RefusalLen = (int)strlen(s->Refusal);
    }
    s->Cfg.FullRefusal = s->Refusal;
    s->Proto = *proto;
    s->Ctx = ctx;
    s->Pool = cfg->Pool;
    s->SweepDeadline = NET_NO_DEADLINE;
    s->TickDeadline  = NET_NO_DEADLINE;
    thread_mutex_init_inline(&s->CmdLock);
    thread_mutex_init_inline(&s->LifeLock);
    thread_cond_init_inline(&s->LifeCond);
    s->Listener = INVALID_SOCKET;
    s->BufInline = (char*)memop_alloc_raw(NET_READ_BLOCK);
    {
        const char* d = getenv("APPSERVER_DEBUG_REACTOR");
        s->Debug = d && d[0] == '1';
    }
    if (!s->BufInline) goto failed;

    s->Listener = socket(AF_INET, SOCK_STREAM, 0);
    if (s->Listener == INVALID_SOCKET) { app_log(APPLOG_WARN, "server", NULL, NULL, "Failed to create the socket. Code: %d\n", WSAGetLastError()); goto failed; }
    net_set_listen_reuse(s->Listener);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_addr.s_addr = INADDR_ANY; a.sin_port = htons((unsigned short)cfg->Port);
    if (bind(s->Listener, (struct sockaddr*)&a, sizeof(a)) == SOCKET_ERROR)
    {
        app_log(APPLOG_WARN, "server", NULL, NULL, "Failed to bind the server port. Port: %d. Code: %d\n", cfg->Port, WSAGetLastError());
        goto failed;
    }
    if (listen(s->Listener, SOMAXCONN) == SOCKET_ERROR)
    {
        app_log(APPLOG_WARN, "server", NULL, NULL, "Failed to start listening. Code: %d\n", WSAGetLastError());
        goto failed;
    }
    socklen_t al = sizeof(a);
    getsockname(s->Listener, (struct sockaddr*)&a, &al);
    s->Port = ntohs(a.sin_port);
    net_set_nonblocking(s->Listener, 1);

    s->Poll = net_poll_create();
    if (!s->Poll) { goto failed; }
    net_poll_set(s->Poll, s->Listener, NET_POLL_READ, &g_listener_tag);

    int st = 0;
    s->Reactor = thread_create(reactor_main, s, &st);
    if (!s->Reactor) goto failed;
    return s;
failed:
    if (s->Poll) net_poll_destroy(s->Poll);
    if (s->Listener != INVALID_SOCKET) closesocket(s->Listener);
    memop_free_raw(s->BufInline);
    thread_cond_destroy_inline(&s->LifeCond);
    thread_mutex_destroy_inline(&s->LifeLock);
    thread_mutex_destroy_inline(&s->CmdLock);
    memop_free_raw(s);
    return 0;
}

void net_server_stop(NetServer* s)
{
    if (!s || s->Stop) return;
    s->Stop = 1;
    net_poll_wake(s->Poll);
    thread_join(&s->Reactor);
    // Protocol-held references can outlive the reactor; destroy after releasing them.
}

void net_server_destroy(NetServer* s)
{
    if (!s) return;
    net_server_stop(s);
    thread_mutex_lock_inline(&s->LifeLock);
    while (s->LiveConnections != 0) thread_cond_wait_inline(&s->LifeCond, &s->LifeLock);
    thread_mutex_unlock_inline(&s->LifeLock);
    net_poll_destroy(s->Poll);
    memop_free_raw(s->Cmds); memop_free_raw(s->Proc); memop_free_raw(s->BufInline);
    thread_cond_destroy_inline(&s->LifeCond);
    thread_mutex_destroy_inline(&s->LifeLock);
    thread_mutex_destroy_inline(&s->CmdLock);
    memop_free_raw(s);
}
