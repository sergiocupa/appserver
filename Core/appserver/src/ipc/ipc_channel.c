//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Channel between the server and the media process (see ipc_channel.h).

#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif
#include "ipc_channel.h"
#include "xplatbase.h"
#include "atomics.h"
#include "memory_pool.h"
#include "thread_handler.h"
#include "thread_wait.h"
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#define IPC_MAGIC       0x4D435049u      /* "IPCM" */
#define IPC_PIPE_BYTES  (1 << 20)

typedef struct Node { struct Node* next; uint32_t bytes; } Node;     /* the message follows */

struct IpcChannel
{
    IpcHandle    h[2];
    IpcOnMessage on_message;
    IpcOnClosed  on_closed;
    void*        user;
    Thread*      reader;
    Thread*      writer;
    xatomic_int  stop, dead, reader_done, writer_done;
    xmutex_t     lock;                    /* the queue */
    xcond_t      more;
    Node*        head;
    Node*        tail;
    uint32_t     queued;                  /* bytes, with the one being written */
};

static void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }     /* the same machine on both sides */
static uint32_t get32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

void ipc_header_write(uint8_t out[IPC_HEADER_BYTES], int type, uint32_t session, uint32_t size)
{
    put32(out, IPC_MAGIC);
    put32(out + 4, (uint32_t)type);
    put32(out + 8, session);
    put32(out + 12, size);
}

// ---- system ------------------------------------------------------------------------------------

int ipc_pair(IpcHandle a[2], IpcHandle b[2])
{
    a[0] = a[1] = b[0] = b[1] = IPC_NONE;
#ifdef _WIN32
    HANDLE r1, w1, r2, w2;
    if (!CreatePipe(&r1, &w1, NULL, IPC_PIPE_BYTES)) return 0;
    if (!CreatePipe(&r2, &w2, NULL, IPC_PIPE_BYTES)) { CloseHandle(r1); CloseHandle(w1); return 0; }
    a[0] = (IpcHandle)r1; b[1] = (IpcHandle)w1;
    b[0] = (IpcHandle)r2; a[1] = (IpcHandle)w2;
#else
    int s[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s) != 0) return 0;
    a[0] = a[1] = s[0];
    b[0] = b[1] = s[1];
#endif
    return 1;
}

void ipc_handles_close(IpcHandle h[2])
{
#ifdef _WIN32
    if (h[0] != IPC_NONE) CloseHandle((HANDLE)h[0]);
    if (h[1] != IPC_NONE && h[1] != h[0]) CloseHandle((HANDLE)h[1]);
#else
    if (h[0] != IPC_NONE) close((int)h[0]);
    if (h[1] != IPC_NONE && h[1] != h[0]) close((int)h[1]);
#endif
    h[0] = h[1] = IPC_NONE;
}

static int read_all(IpcChannel* c, uint8_t* p, uint32_t n)
{
    while (n > 0)
    {
        if (atomic_get_inline(&c->stop)) return 0;
#ifdef _WIN32
        DWORD k = 0;
        if (!ReadFile((HANDLE)c->h[0], p, n, &k, NULL)) return 0;
#else
        ssize_t k = recv((int)c->h[0], p, n, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
#endif
        p += k; n -= (uint32_t)k;
    }
    return 1;
}

static int write_all(IpcChannel* c, const uint8_t* p, uint32_t n)
{
    while (n > 0)
    {
        if (atomic_get_inline(&c->stop)) return 0;
#ifdef _WIN32
        DWORD k = 0;
        if (!WriteFile((HANDLE)c->h[1], p, n, &k, NULL)) return 0;
#else
        ssize_t k = send((int)c->h[1], p, n, MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
#endif
        p += k; n -= (uint32_t)k;
    }
    return 1;
}

// ---- threads -----------------------------------------------------------------------------------

static xthread_result_t WINAPI reader_loop(void* arg)
{
    IpcChannel* c = (IpcChannel*)arg;
    uint8_t head[IPC_HEADER_BYTES];
    uint8_t* data = NULL;
    uint32_t cap = 0;
    while (read_all(c, head, sizeof head))
    {
        uint32_t size = get32(head + 12);
        if (get32(head) != IPC_MAGIC || size > IPC_MAX_MESSAGE) break;
        if (size > cap)
        {
            if (data) memop_free_raw(data);
            data = (uint8_t*)memop_alloc_raw(size);
            cap = data ? size : 0;
            if (!data) break;
        }
        if (size && !read_all(c, data, size)) break;
        c->on_message(c->user, (int)get32(head + 4), get32(head + 8), data, size);
    }
    if (data) memop_free_raw(data);
    atomic_set_inline(&c->dead, 1);
    if (!atomic_get_inline(&c->stop) && c->on_closed) c->on_closed(c->user);
    atomic_set_inline(&c->reader_done, 1);
    return 0;
}

static xthread_result_t WINAPI writer_loop(void* arg)
{
    IpcChannel* c = (IpcChannel*)arg;
    for (;;)
    {
        thread_mutex_lock_inline(&c->lock);
        while (!c->head && !atomic_get_inline(&c->stop)) thread_cond_wait_inline(&c->more, &c->lock);
        Node* n = c->head;
        if (n) { c->head = n->next; if (!c->head) c->tail = NULL; }
        thread_mutex_unlock_inline(&c->lock);
        if (atomic_get_inline(&c->stop)) { if (n) memop_free_raw(n); break; }

        uint32_t bytes = n->bytes;
        /* after a failure the queue is only emptied: who sends finds out by 'dead' */
        if (!atomic_get_inline(&c->dead) && !write_all(c, (const uint8_t*)(n + 1), bytes)) atomic_set_inline(&c->dead, 1);
        memop_free_raw(n);
        thread_mutex_lock_inline(&c->lock);
        c->queued -= bytes;
        thread_mutex_unlock_inline(&c->lock);
    }
    atomic_set_inline(&c->writer_done, 1);
    return 0;
}

// ---- API ---------------------------------------------------------------------------------------

IpcChannel* ipc_open(const IpcHandle h[2], IpcOnMessage on_message, IpcOnClosed on_closed, void* user)
{
    IpcHandle own[2] = { h[0], h[1] };
    IpcChannel* c = (IpcChannel*)memop_calloc_raw(1, sizeof *c);
    if (!c) { ipc_handles_close(own); return NULL; }
    c->h[0] = own[0]; c->h[1] = own[1];
    c->on_message = on_message;
    c->on_closed = on_closed;
    c->user = user;
    thread_mutex_init_inline(&c->lock);
    thread_cond_init_inline(&c->more);
    int st = 0;
    c->writer = thread_create(writer_loop, c, &st);
    if (!c->writer) atomic_set_inline(&c->writer_done, 1);
    else c->reader = thread_create(reader_loop, c, &st);
    if (!c->reader)
    {
        atomic_set_inline(&c->reader_done, 1);
        ipc_close(c);
        return NULL;
    }
    return c;
}

int ipc_send(IpcChannel* c, int type, uint32_t session, const void* data, uint32_t size)
{
    return ipc_send_parts(c, type, session, NULL, 0, data, size, 0);
}

int ipc_send_parts(IpcChannel* c, int type, uint32_t session, const void* head, uint32_t head_n,
                   const void* data, uint32_t n_data, uint32_t pending_max)
{
    if (!c || head_n > IPC_MAX_MESSAGE || n_data > IPC_MAX_MESSAGE) return 0;
    uint32_t size = head_n + n_data;
    if (size > IPC_MAX_MESSAGE || atomic_get_inline(&c->dead)) return 0;
    uint32_t bytes = IPC_HEADER_BYTES + size;
    thread_mutex_lock_inline(&c->lock);
    /* a message larger than the queue still goes, when nothing else waits */
    int room = c->queued == 0 || (uint64_t)c->queued + bytes <= IPC_QUEUE_BYTES;
    if (pending_max && c->queued > pending_max) room = 0;
    if (room) c->queued += bytes;                      /* reserved: the copy is made outside the lock */
    thread_mutex_unlock_inline(&c->lock);
    if (!room) return 0;

    Node* n = (Node*)memop_alloc_raw(sizeof(Node) + bytes);
    if (n)
    {
        n->next = NULL;
        n->bytes = bytes;
        ipc_header_write((uint8_t*)(n + 1), type, session, size);
        if (head_n) memcpy((uint8_t*)(n + 1) + IPC_HEADER_BYTES, head, head_n);
        if (n_data) memcpy((uint8_t*)(n + 1) + IPC_HEADER_BYTES + head_n, data, n_data);
    }
    thread_mutex_lock_inline(&c->lock);
    if (!n) c->queued -= bytes;
    else
    {
        if (c->tail) c->tail->next = n; else c->head = n;
        c->tail = n;
        thread_cond_signal_inline(&c->more);
    }
    thread_mutex_unlock_inline(&c->lock);
    return n != NULL;
}

int ipc_flush(IpcChannel* c, int timeout_ms)
{
    if (!c) return 0;
    for (int waited = 0; ; waited += 5)
    {
        if (atomic_get_inline(&c->dead)) return 0;
        thread_mutex_lock_inline(&c->lock);
        int empty = c->queued == 0;
        thread_mutex_unlock_inline(&c->lock);
        if (empty) return 1;
        if (waited >= timeout_ms) return 0;
        xsleep_ms(5);
    }
}

void ipc_close(IpcChannel* c)
{
    if (!c) return;
    thread_mutex_lock_inline(&c->lock);
    atomic_set_inline(&c->stop, 1);
    atomic_set_inline(&c->dead, 1);
    thread_cond_signal_inline(&c->more);
    thread_mutex_unlock_inline(&c->lock);
#ifdef _WIN32
    /* the thread may be about to enter the call: cancel again until it left */
    while (!atomic_get_inline(&c->reader_done) || !atomic_get_inline(&c->writer_done))
    {
        if (c->reader && !atomic_get_inline(&c->reader_done)) CancelSynchronousIo(c->reader->Thr);
        if (c->writer && !atomic_get_inline(&c->writer_done)) CancelSynchronousIo(c->writer->Thr);
        Sleep(1);
    }
#else
    if (c->h[0] != IPC_NONE) shutdown((int)c->h[0], SHUT_RDWR);
#endif
    if (c->reader) thread_join(&c->reader);
    if (c->writer) thread_join(&c->writer);
    ipc_handles_close(c->h);
    while (c->head) { Node* n = c->head; c->head = n->next; memop_free_raw(n); }
    thread_cond_destroy_inline(&c->more);
    thread_mutex_destroy_inline(&c->lock);
    memop_free_raw(c);
}
