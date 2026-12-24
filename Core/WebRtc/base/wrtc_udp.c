//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): enderecos IP e socket UDP (ver wrtc_udp.h).

#include "base/wrtc_net_os.h"
#include <stdio.h>

#ifdef _WIN32
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)     /* valor documentado; alguns SDKs so expoem no mstcpip.h com _WIN32_WINNT alto */
#endif
#endif

struct WrtcUdp
{
    sock_t  s;
    uint8_t family;
};

/* ---- enderecos ---- */

int wrtc_address_from_text(WrtcAddress* e, const char* ip, uint16_t port)
{
    if (!e || !ip) return WRTC_ERROR_ARGUMENT;
    memset(e, 0, sizeof(*e));
    wrtc_network_init();
    if (inet_pton(AF_INET, ip, e->ip) == 1) { e->family = 4; e->port = port; return WRTC_OK; }
    if (inet_pton(AF_INET6, ip, e->ip) == 1) { e->family = 6; e->port = port; return WRTC_OK; }
    memset(e, 0, sizeof(*e));
    return WRTC_ERROR_FORMAT;
}

int wrtc_address_ip_text(const WrtcAddress* e, char* buf, size_t cap)
{
    if (!e || !buf || cap == 0) return WRTC_ERROR_ARGUMENT;
    wrtc_network_init();
    const char* r = NULL;
    if (e->family == 4) r = inet_ntop(AF_INET, (void*)e->ip, buf, (socklen_t)cap);
    else if (e->family == 6) r = inet_ntop(AF_INET6, (void*)e->ip, buf, (socklen_t)cap);
    if (!r) { buf[0] = '\0'; return WRTC_ERROR_FORMAT; }
    return WRTC_OK;
}

int wrtc_address_text(const WrtcAddress* e, char* buf, size_t cap)
{
    char ip[48];
    if (wrtc_address_ip_text(e, ip, sizeof ip) != WRTC_OK) { if (buf && cap) buf[0] = '\0'; return WRTC_ERROR_FORMAT; }
    int n = e->family == 6 ? snprintf(buf, cap, "[%s]:%u", ip, e->port) : snprintf(buf, cap, "%s:%u", ip, e->port);
    return (n > 0 && (size_t)n < cap) ? WRTC_OK : WRTC_ERROR_SHORT;
}

int wrtc_address_same_ip(const WrtcAddress* a, const WrtcAddress* b)
{
    if (!a || !b || a->family != b->family) return 0;
    return memcmp(a->ip, b->ip, a->family == 4 ? 4 : 16) == 0;
}

int wrtc_address_equal(const WrtcAddress* a, const WrtcAddress* b)
{
    return wrtc_address_same_ip(a, b) && a->port == b->port;
}

void wrtc_address_loopback(WrtcAddress* e, int family, uint16_t port)
{
    memset(e, 0, sizeof(*e));
    e->port = port;
    if (family == 6) { e->family = 6; e->ip[15] = 1; }
    else { e->family = 4; e->ip[0] = 127; e->ip[3] = 1; }
}

/* ---- rede ---- */

int wrtc_network_init(void)
{
#ifdef _WIN32
    static volatile LONG is_started = 0;
    if (InterlockedCompareExchange(&is_started, 1, 0) == 0)
    {
        WSADATA w;
        if (WSAStartup(MAKEWORD(2, 2), &w) != 0) { is_started = 0; return WRTC_ERROR; }
    }
#endif
    return WRTC_OK;
}

static WrtcCounter g_alive = WRTC_COUNTER("WrtcUdp");

WrtcUdp* wrtc_udp_open(const WrtcAddress* local, int* error)
{
    struct sockaddr_storage ss;
    int um = 1, buf = 2 * 1024 * 1024;
    if (error) *error = WRTC_OK;
    if (!local || (local->family != 4 && local->family != 6)) { if (error) *error = WRTC_ERROR_ARGUMENT; return NULL; }
    if (wrtc_network_init() != WRTC_OK) { if (error) *error = WRTC_ERROR; return NULL; }

    sock_t s = socket(local->family == 4 ? AF_INET : AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s == SOCK_INVALID) { if (error) *error = WRTC_ERROR; return NULL; }
    if (local->family == 6) setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&um, sizeof um);
    /* Rajada de video (um quadro-chave sao dezenas de pacotes de uma vez): buffers de 2 MB. */
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&buf, sizeof buf);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char*)&buf, sizeof buf);
    wrtc_os_set_nonblocking(s);
#ifdef _WIN32
    {
        /* No Windows, um ICMP "porta inalcancavel" de um envio anterior faz o PROXIMO recvfrom
         * deste socket falhar com WSAECONNRESET. Em UDP isso nao e erro do socket: desliga. */
        BOOL off = FALSE; DWORD n = 0;
        WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &n, NULL, NULL);
    }
#endif
    socklen_t len = wrtc_os_from_address(local, &ss);
    if (bind(s, (struct sockaddr*)&ss, len) != 0)
    {
        close_sock(s);
        if (error) *error = WRTC_ERROR;
        return NULL;
    }
    WrtcUdp* u = (WrtcUdp*)wrtc_alloc_zero(sizeof(*u));
    if (!u) { close_sock(s); if (error) *error = WRTC_ERROR_MEMORY; return NULL; }
    u->s = s;
    u->family = local->family;
    wrtc_counter_add(&g_alive);
    return u;
}

void wrtc_udp_close(WrtcUdp* u)
{
    if (!u) return;
    close_sock(u->s);
    wrtc_free(u);
    wrtc_counter_remove(&g_alive);
}

int wrtc_udp_local(const WrtcUdp* u, WrtcAddress* local)
{
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof ss;
    if (!u || !local) return WRTC_ERROR_ARGUMENT;
    if (getsockname(u->s, (struct sockaddr*)&ss, &len) != 0) return WRTC_ERROR;
    wrtc_os_to_address(&ss, local);
    return WRTC_OK;
}

int wrtc_udp_send(WrtcUdp* u, const void* data, size_t n, const WrtcAddress* destination)
{
    struct sockaddr_storage ss;
    if (!u || !data || !destination || destination->family != u->family) return WRTC_ERROR_ARGUMENT;
    socklen_t len = wrtc_os_from_address(destination, &ss);
    for (;;)
    {
        int r = (int)sendto(u->s, (const char*)data, (int)n, 0, (struct sockaddr*)&ss, len);
        if (r >= 0) return r;
#ifndef _WIN32
        if (errno == EINTR) continue;
#endif
        return wrtc_os_would_block() ? 0 : WRTC_ERROR;     /* buffer cheio: descarta, como a rede faria */
    }
}

int wrtc_udp_receive(WrtcUdp* u, void* buf, size_t cap, WrtcAddress* origin, int wait_ms)
{
    struct sockaddr_storage ss;
    if (!u || !buf) return WRTC_ERROR_ARGUMENT;
    if (wait_ms != 0)
    {
#ifdef _WIN32
        WSAPOLLFD p; p.fd = u->s; p.events = POLLRDNORM; p.revents = 0;
        int r = WSAPoll(&p, 1, wait_ms);
#else
        struct pollfd p; p.fd = u->s; p.events = POLLIN; p.revents = 0;
        int r;
        do { r = poll(&p, 1, wait_ms); } while (r < 0 && errno == EINTR);
#endif
        if (r == 0) return 0;
        if (r < 0) return WRTC_ERROR;
    }
    for (;;)
    {
        socklen_t len = (socklen_t)sizeof ss;
#ifdef _WIN32
        int r = (int)recvfrom(u->s, (char*)buf, (int)cap, 0, (struct sockaddr*)&ss, &len);
#else
        /* MSG_TRUNC: devolve o tamanho REAL; se passou do buffer, o datagrama foi cortado */
        int r = (int)recvfrom(u->s, buf, cap, MSG_TRUNC, (struct sockaddr*)&ss, &len);
        if (r > (int)cap) return WRTC_ERROR_SHORT;
#endif
        if (r >= 0)
        {
            if (origin) wrtc_os_to_address(&ss, origin);
            return r;
        }
#ifdef _WIN32
        if (WSAGetLastError() == WSAEMSGSIZE) return WRTC_ERROR_SHORT;   /* datagrama maior que o buffer */
#else
        if (errno == EINTR) continue;
#endif
        return wrtc_os_would_block() ? 0 : WRTC_ERROR;
    }
}

intptr_t wrtc_udp_descriptor(const WrtcUdp* u)
{
    return u ? (intptr_t)u->s : -1;
}

int wrtc_network_wait(const intptr_t* v, int n, int wait_ms, uint8_t* ready)
{
    if (n < 0 || (n && (!v || !ready))) return WRTC_ERROR_ARGUMENT;
    if (n == 0 && wait_ms < 0) return WRTC_ERROR_ARGUMENT;   /* nada a esperar e sem prazo: dormiria para sempre */
#ifdef _WIN32
    WSAPOLLFD stack[64], *p = n <= 64 ? stack : (WSAPOLLFD*)wrtc_alloc(sizeof(WSAPOLLFD) * (size_t)n);
    if (!p) return WRTC_ERROR_MEMORY;
    for (int i = 0; i < n; i++) { p[i].fd = (SOCKET)v[i]; p[i].events = POLLRDNORM; p[i].revents = 0; }
    int r = n ? WSAPoll(p, (ULONG)n, wait_ms) : (Sleep((DWORD)wait_ms), 0);
#else
    struct pollfd stack[64], *p = n <= 64 ? stack : (struct pollfd*)wrtc_alloc(sizeof(struct pollfd) * (size_t)n);
    if (!p) return WRTC_ERROR_MEMORY;
    for (int i = 0; i < n; i++) { p[i].fd = (int)v[i]; p[i].events = POLLIN; p[i].revents = 0; }
    int r;
    do { r = poll(p, (nfds_t)n, wait_ms); } while (r < 0 && errno == EINTR);
#endif
    if (r > 0)
    {
        r = 0;
        for (int i = 0; i < n; i++) { ready[i] = p[i].revents != 0; r += ready[i]; }   /* erro no socket tambem acorda: a leitura diz */
    }
    else if (r < 0) r = WRTC_ERROR;
    else for (int i = 0; i < n; i++) ready[i] = 0;
    if (p != stack) wrtc_free(p);
    return r;
}

int wrtc_udp_wait(WrtcUdp* const* v, int n, int wait_ms, uint8_t* ready)
{
    if (n < 0 || (n && (!v || !ready))) return WRTC_ERROR_ARGUMENT;
    intptr_t stack[64] = { 0 }, *d = n <= 64 ? stack : (intptr_t*)wrtc_alloc(sizeof(intptr_t) * (size_t)n);
    if (!d) return WRTC_ERROR_MEMORY;
    for (int i = 0; i < n; i++) d[i] = (intptr_t)v[i]->s;
    int r = wrtc_network_wait(d, n, wait_ms, ready);
    if (d != stack) wrtc_free(d);
    return r;
}

/* fe80::/10 (link-local): precisaria do indice da interface, e o ICE nao ganha nada com ele */
static int link_local6(const uint8_t* ip) { return ip[0] == 0xFE && (ip[1] & 0xC0) == 0x80; }

/* 127.0.0.1 e ::1: os que um cliente na mesma maquina usa. A interface de loopback pode ter outros
 * enderecos (no Windows desta maquina, 10.99.4.1 e 10.99.5.1 na Loopback Pseudo-Interface); com
 * poucas vagas, eles vinham na ordem do sistema e cortavam o 127.0.0.1 (pendencia 8.4) */
static int loopback_canonical(const WrtcAddress* e)
{
    if (e->family == 4) return e->ip[0] == 127 && e->ip[1] == 0 && e->ip[2] == 0 && e->ip[3] == 1;
    if (e->family == 6) { for (int i = 0; i < 15; i++) if (e->ip[i]) return 0; return e->ip[15] == 1; }
    return 0;
}

/* Ordem da escolha: menor e melhor. */
static int interface_class(const WrtcNetworkInterface* x)
{
    return (x->gateway ? 0 : x->virtual_ ? 4 : 2) + (x->e.family == 6 ? 1 : 0);
}

int wrtc_network_choose(const WrtcNetworkInterface* all, int n, WrtcAddress* v, int max, int loopback)
{
    if (!all || !v || max <= 0 || n < 0) return WRTC_ERROR_ARGUMENT;
    int reserve = 0;
    if (loopback)
        for (int i = 0; i < n; i++) if (all[i].loopback) reserve++;
    if (reserve > max) reserve = max;
    int k = 0;
    /* os de fora do loopback por classe (ordem estavel: dentro da classe, a do sistema) */
    for (int cls = 0; cls <= 5 && k < max - reserve; cls++)
        for (int i = 0; i < n && k < max - reserve; i++)
            if (!all[i].loopback && interface_class(&all[i]) == cls) v[k++] = all[i].e;
    if (loopback)
    {
        /* primeiro 127.0.0.1 e ::1, depois os outros do loopback */
        for (int i = 0; i < n && k < max; i++) if (all[i].loopback && loopback_canonical(&all[i].e)) v[k++] = all[i].e;
        for (int i = 0; i < n && k < max; i++) if (all[i].loopback && !loopback_canonical(&all[i].e)) v[k++] = all[i].e;
    }
    return k;
}

#ifndef _WIN32
/* nomes de interface de maquina virtual ou conteiner */
static int name_virtual(const char* name)
{
    static const char* const PREFIXES[] = { "docker", "veth", "br-", "virbr", "vmnet", "vboxnet", "lxc", "cni", "flannel", "podman", 0 };
    for (int i = 0; name && PREFIXES[i]; i++)
        if (strncmp(name, PREFIXES[i], strlen(PREFIXES[i])) == 0) return 1;
    return 0;
}
#endif

#define WRTC_NETWORK_MAX_INTERFACES 64

int wrtc_network_addresses(WrtcAddress* v, int max, int loopback)
{
    if (!v || max <= 0) return WRTC_ERROR_ARGUMENT;
    if (wrtc_network_init() != WRTC_OK) return WRTC_ERROR;
    WrtcNetworkInterface* all = (WrtcNetworkInterface*)wrtc_alloc(sizeof(WrtcNetworkInterface) * WRTC_NETWORK_MAX_INTERFACES);
    if (!all) return WRTC_ERROR_MEMORY;
    int n = 0;
#ifdef _WIN32
    ULONG tam = 16 * 1024;
    IP_ADAPTER_ADDRESSES* list = NULL;
    ULONG r = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && r == ERROR_BUFFER_OVERFLOW; attempt++)
    {
        if (list) wrtc_free(list);
        list = (IP_ADAPTER_ADDRESSES*)wrtc_alloc(tam);
        if (!list) { wrtc_free(all); return WRTC_ERROR_MEMORY; }
        r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS,
                                 NULL, list, &tam);
    }
    if (r != NO_ERROR) { if (list) wrtc_free(list); wrtc_free(all); return WRTC_ERROR; }
    for (IP_ADAPTER_ADDRESSES* a = list; a && n < WRTC_NETWORK_MAX_INTERFACES; a = a->Next)
    {
        if (a->OperStatus != IfOperStatusUp) continue;
        int e_loop = a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
        if (e_loop && !loopback) continue;
        int virt = a->IfType == IF_TYPE_TUNNEL ||
                   (a->FriendlyName && wcsncmp(a->FriendlyName, L"vEthernet", 9) == 0) ||
                   (a->Description && (wcsstr(a->Description, L"Hyper-V") || wcsstr(a->Description, L"Virtual")));
        for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u && n < WRTC_NETWORK_MAX_INTERFACES; u = u->Next)
        {
            struct sockaddr_storage ss;
            memset(&ss, 0, sizeof ss);
            memcpy(&ss, u->Address.lpSockaddr, (size_t)u->Address.iSockaddrLength < sizeof ss ? (size_t)u->Address.iSockaddrLength : sizeof ss);
            WrtcAddress e;
            wrtc_os_to_address(&ss, &e);
            if (!e.family || (e.family == 6 && link_local6(e.ip))) continue;
            e.port = 0;
            all[n].e = e;
            all[n].loopback = e_loop;
            all[n].gateway = !e_loop && a->FirstGatewayAddress != NULL;
            all[n].virtual_ = virt;
            n++;
        }
    }
    wrtc_free(list);
#else
    struct ifaddrs* list = NULL;
    if (getifaddrs(&list) != 0) { wrtc_free(all); return WRTC_ERROR; }
    for (struct ifaddrs* a = list; a && n < WRTC_NETWORK_MAX_INTERFACES; a = a->ifa_next)
    {
        if (!a->ifa_addr || !(a->ifa_flags & IFF_UP)) continue;
        int e_loop = (a->ifa_flags & IFF_LOOPBACK) != 0;
        if (e_loop && !loopback) continue;
        int f = a->ifa_addr->sa_family;
        if (f != AF_INET && f != AF_INET6) continue;
        struct sockaddr_storage ss;
        memset(&ss, 0, sizeof ss);
        memcpy(&ss, a->ifa_addr, f == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6));
        WrtcAddress e;
        wrtc_os_to_address(&ss, &e);
        if (!e.family || (e.family == 6 && link_local6(e.ip))) continue;
        e.port = 0;
        all[n].e = e;
        all[n].loopback = e_loop;
        all[n].gateway = 0;                                 /* getifaddrs nao diz a rota; os virtuais vao por ultimo pelo nome */
        all[n].virtual_ = name_virtual(a->ifa_name);
        n++;
    }
    freeifaddrs(list);
#endif
    int k = wrtc_network_choose(all, n, v, max, loopback);
    wrtc_free(all);
    return k;
}
