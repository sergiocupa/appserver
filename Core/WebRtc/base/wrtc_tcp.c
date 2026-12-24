//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): socket TCP nao bloqueante (ver wrtc_tcp.h).

#include "base/wrtc_net_os.h"
#include "base/wrtc_tcp.h"

#ifndef _WIN32
#include <sys/select.h>
#endif

struct WrtcTcp
{
    sock_t  s;
    uint8_t family;
    uint8_t listener;
};

static WrtcCounter g_alive = WRTC_COUNTER("WrtcTcp");

#define KEEPALIVE_IDLE_S   30
#define KEEPALIVE_INTERVAL_S 5

static void options(sock_t s)
{
    int um = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&um, sizeof um);
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char*)&um, sizeof um);
#ifdef _WIN32
    struct tcp_keepalive k;
    DWORD n = 0;
    k.onoff = 1;
    k.keepalivetime = KEEPALIVE_IDLE_S * 1000;
    k.keepaliveinterval = KEEPALIVE_INTERVAL_S * 1000;
    WSAIoctl(s, SIO_KEEPALIVE_VALS, &k, sizeof k, NULL, 0, &n, NULL, NULL);
#else
    int idle = KEEPALIVE_IDLE_S, interval = KEEPALIVE_INTERVAL_S;
#ifdef TCP_KEEPIDLE
    setsockopt(s, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
#endif
#ifdef TCP_KEEPINTVL
    setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof interval);
#endif
    (void)idle; (void)interval;
#endif
    wrtc_os_set_nonblocking(s);
}

static WrtcTcp* wrap(sock_t s, uint8_t family, uint8_t listener, int* error)
{
    WrtcTcp* t = (WrtcTcp*)wrtc_alloc_zero(sizeof(*t));
    if (!t) { close_sock(s); if (error) *error = WRTC_ERROR_MEMORY; return NULL; }
    t->s = s;
    t->family = family;
    t->listener = listener;
    wrtc_counter_add(&g_alive);
    return t;
}

WrtcTcp* wrtc_tcp_listen(const WrtcAddress* local, int queue, int* error)
{
    struct sockaddr_storage ss;
    int um = 1;
    if (error) *error = WRTC_OK;
    if (!local || (local->family != 4 && local->family != 6)) { if (error) *error = WRTC_ERROR_ARGUMENT; return NULL; }
    if (wrtc_network_init() != WRTC_OK) { if (error) *error = WRTC_ERROR; return NULL; }
    sock_t s = socket(local->family == 4 ? AF_INET : AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (s == SOCK_INVALID) { if (error) *error = WRTC_ERROR; return NULL; }
    if (local->family == 6) setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&um, sizeof um);
#ifdef _WIN32
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&um, sizeof um);
#else
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &um, sizeof um);   /* reabrir a porta logo depois de fechar */
#endif
    socklen_t len = wrtc_os_from_address(local, &ss);
    if (bind(s, (struct sockaddr*)&ss, len) != 0 || listen(s, queue > 0 ? queue : 16) != 0)
    {
        close_sock(s);
        if (error) *error = WRTC_ERROR;
        return NULL;
    }
    wrtc_os_set_nonblocking(s);
    return wrap(s, local->family, 1, error);
}

WrtcTcp* wrtc_tcp_accept(WrtcTcp* listener, WrtcAddress* origin, int* error)
{
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof ss;
    if (error) *error = WRTC_OK;
    if (!listener || !listener->listener) { if (error) *error = WRTC_ERROR_ARGUMENT; return NULL; }
    for (;;)
    {
        sock_t s = accept(listener->s, (struct sockaddr*)&ss, &len);
        if (s == SOCK_INVALID)
        {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            if (!wrtc_os_would_block() && error) *error = WRTC_ERROR;
            return NULL;
        }
        options(s);
        if (origin) wrtc_os_to_address(&ss, origin);
        return wrap(s, listener->family, 0, error);
    }
}

WrtcTcp* wrtc_tcp_connect_init(const WrtcAddress* destination, int* error)
{
    struct sockaddr_storage ss;
    if (error) *error = WRTC_OK;
    if (!destination || (destination->family != 4 && destination->family != 6)) { if (error) *error = WRTC_ERROR_ARGUMENT; return NULL; }
    if (wrtc_network_init() != WRTC_OK) { if (error) *error = WRTC_ERROR; return NULL; }
    sock_t s = socket(destination->family == 4 ? AF_INET : AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (s == SOCK_INVALID) { if (error) *error = WRTC_ERROR; return NULL; }
    options(s);
    socklen_t len = wrtc_os_from_address(destination, &ss);
    if (connect(s, (struct sockaddr*)&ss, len) != 0)
    {
#ifdef _WIN32
        int running = WSAGetLastError() == WSAEWOULDBLOCK;
#else
        int running = errno == EINPROGRESS || errno == EINTR;
#endif
        if (!running) { close_sock(s); if (error) *error = WRTC_ERROR; return NULL; }
    }
    return wrap(s, destination->family, 0, error);
}

int wrtc_tcp_connected(WrtcTcp* t, int wait_ms)
{
    if (!t || t->listener) return WRTC_ERROR_ARGUMENT;
    /* select (e nao poll): o WSAPoll de varias versoes do Windows nao acusa a conexao recusada */
    fd_set writer, exception;
    FD_ZERO(&writer);
    FD_ZERO(&exception);
    FD_SET(t->s, &writer);
    FD_SET(t->s, &exception);
    struct timeval tv;
    tv.tv_sec = wait_ms > 0 ? wait_ms / 1000 : 0;
    tv.tv_usec = wait_ms > 0 ? (wait_ms % 1000) * 1000 : 0;
#ifdef _WIN32
    int r = select(0, NULL, &writer, &exception, &tv);
#else
    int r;
    do { r = select(t->s + 1, NULL, &writer, &exception, &tv); } while (r < 0 && errno == EINTR);
#endif
    if (r < 0) return WRTC_ERROR;
    if (r == 0) return 0;
    int so = 0;
    socklen_t n = (socklen_t)sizeof so;
    if (getsockopt(t->s, SOL_SOCKET, SO_ERROR, (char*)&so, &n) != 0 || so != 0 || FD_ISSET(t->s, &exception)) return WRTC_ERROR;
    return 1;
}

WrtcTcp* wrtc_tcp_connect(const WrtcAddress* destination, int wait_ms, int* error)
{
    WrtcTcp* t = wrtc_tcp_connect_init(destination, error);
    if (!t) return NULL;
    int r = wrtc_tcp_connected(t, wait_ms);
    if (r == 1) return t;
    wrtc_tcp_close(t);
    if (error) *error = WRTC_ERROR;
    return NULL;
}

int wrtc_tcp_send(WrtcTcp* t, const void* data, size_t n)
{
    if (!t || t->listener || (!data && n)) return WRTC_ERROR_ARGUMENT;
    if (!n) return 0;
    if (n > 0x7FFFFFFF) n = 0x7FFFFFFF;
    for (;;)
    {
#ifdef _WIN32
        int r = send(t->s, (const char*)data, (int)n, 0);
#else
        int r = (int)send(t->s, data, n, MSG_NOSIGNAL);   /* sem SIGPIPE: o fechamento vira erro */
#endif
        if (r >= 0) return r;
#ifdef _WIN32
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) return 0;
        return (e == WSAECONNRESET || e == WSAECONNABORTED || e == WSAESHUTDOWN) ? WRTC_ERROR_CLOSED : WRTC_ERROR;
#else
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return (errno == EPIPE || errno == ECONNRESET) ? WRTC_ERROR_CLOSED : WRTC_ERROR;
#endif
    }
}

int wrtc_tcp_receive(WrtcTcp* t, void* buf, size_t cap)
{
    if (!t || t->listener || !buf || !cap) return WRTC_ERROR_ARGUMENT;
    if (cap > 0x7FFFFFFF) cap = 0x7FFFFFFF;
    for (;;)
    {
#ifdef _WIN32
        int r = recv(t->s, (char*)buf, (int)cap, 0);
#else
        int r = (int)recv(t->s, buf, cap, 0);
#endif
        if (r > 0) return r;
        if (r == 0) return WRTC_ERROR_CLOSED;
#ifdef _WIN32
        int e = WSAGetLastError();
        if (e == WSAEWOULDBLOCK) return 0;
        return (e == WSAECONNRESET || e == WSAECONNABORTED) ? WRTC_ERROR_CLOSED : WRTC_ERROR;
#else
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return errno == ECONNRESET ? WRTC_ERROR_CLOSED : WRTC_ERROR;
#endif
    }
}

int wrtc_tcp_local(const WrtcTcp* t, WrtcAddress* local)
{
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof ss;
    if (!t || !local) return WRTC_ERROR_ARGUMENT;
    if (getsockname(t->s, (struct sockaddr*)&ss, &len) != 0) return WRTC_ERROR;
    wrtc_os_to_address(&ss, local);
    return WRTC_OK;
}

int wrtc_tcp_remote(const WrtcTcp* t, WrtcAddress* remote)
{
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof ss;
    if (!t || !remote) return WRTC_ERROR_ARGUMENT;
    if (getpeername(t->s, (struct sockaddr*)&ss, &len) != 0) return WRTC_ERROR;
    wrtc_os_to_address(&ss, remote);
    return WRTC_OK;
}

intptr_t wrtc_tcp_descriptor(const WrtcTcp* t)
{
    return t ? (intptr_t)t->s : -1;
}

void wrtc_tcp_close(WrtcTcp* t)
{
    if (!t) return;
    close_sock(t->s);
    wrtc_free(t);
    wrtc_counter_remove(&g_alive);
}
