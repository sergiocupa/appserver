//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): o que os sockets UDP e TCP dividem do sistema (uso interno da base:
//  cabecalhos do sistema, tipo do socket e conversao de endereco). Nao e API publica.

#ifndef WRTC_NETWORK_OS_H
#define WRTC_NETWORK_OS_H

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "base/wrtc_udp.h"
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <iphlpapi.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
typedef SOCKET sock_t;
#define SOCK_INVALID INVALID_SOCKET
#define close_sock closesocket
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
typedef int sock_t;
#define SOCK_INVALID (-1)
#define close_sock close
#endif

static inline socklen_t wrtc_os_from_address(const WrtcAddress* e, struct sockaddr_storage* ss)
{
    memset(ss, 0, sizeof(*ss));
    if (e->family == 4)
    {
        struct sockaddr_in* a = (struct sockaddr_in*)ss;
        a->sin_family = AF_INET;
        a->sin_port = htons(e->port);
        memcpy(&a->sin_addr, e->ip, 4);
        return (socklen_t)sizeof(*a);
    }
    if (e->family == 6)
    {
        struct sockaddr_in6* a = (struct sockaddr_in6*)ss;
        a->sin6_family = AF_INET6;
        a->sin6_port = htons(e->port);
        memcpy(&a->sin6_addr, e->ip, 16);
        return (socklen_t)sizeof(*a);
    }
    return 0;
}

static inline void wrtc_os_to_address(const struct sockaddr_storage* ss, WrtcAddress* e)
{
    memset(e, 0, sizeof(*e));
    if (ss->ss_family == AF_INET)
    {
        const struct sockaddr_in* a = (const struct sockaddr_in*)ss;
        e->family = 4;
        e->port = ntohs(a->sin_port);
        memcpy(e->ip, &a->sin_addr, 4);
    }
    else if (ss->ss_family == AF_INET6)
    {
        const struct sockaddr_in6* a = (const struct sockaddr_in6*)ss;
        e->family = 6;
        e->port = ntohs(a->sin6_port);
        memcpy(e->ip, &a->sin6_addr, 16);
    }
}

/* A operacao nao bloqueante teria de esperar (EAGAIN/EWOULDBLOCK; EINTR no Linux). */
static inline int wrtc_os_would_block(void)
{
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

static inline void wrtc_os_set_nonblocking(sock_t s)
{
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}

#endif
