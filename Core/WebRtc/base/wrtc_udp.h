//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): enderecos IP e socket UDP nao bloqueante (IPv4 e IPv6).
//  Um socket por familia (IPv6 com V6ONLY): o ICE trata cada endereco como um candidato.

#ifndef WRTC_UDP_H
#define WRTC_UDP_H

#include "base/wrtc_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcAddress
{
    uint8_t  family;    /* 4, 6, ou 0 = vazio */
    uint16_t port;
    uint8_t  ip[16];     /* IPv4 nos 4 primeiros bytes */
} WrtcAddress;

#define WRTC_ADDRESS_TEXT_MAX 64   /* "[ffff:...:ffff]:65535" cabe com folga */

/* "192.168.0.10" ou "::1" (sem colchetes) + porta. */
int  wrtc_address_from_text(WrtcAddress* e, const char* ip, uint16_t port);
/* "1.2.3.4:5000" ou "[::1]:5000". */
int  wrtc_address_text(const WrtcAddress* e, char* buf, size_t cap);
/* So o IP: "1.2.3.4" ou "::1". */
int  wrtc_address_ip_text(const WrtcAddress* e, char* buf, size_t cap);
int  wrtc_address_equal(const WrtcAddress* a, const WrtcAddress* b);   /* familia, ip e porta */
int  wrtc_address_same_ip(const WrtcAddress* a, const WrtcAddress* b);
void wrtc_address_loopback(WrtcAddress* e, int family, uint16_t port);

typedef struct WrtcUdp WrtcUdp;

/* Inicializa a rede do sistema (WSAStartup no Windows). Pode chamar varias vezes. */
int      wrtc_network_init(void);

/* Abre e associa ao endereco local (familia obrigatoria; ip zerado = qualquer; porta 0 = efemera). */
WrtcUdp* wrtc_udp_open(const WrtcAddress* local, int* error);
void     wrtc_udp_close(WrtcUdp* u);
int      wrtc_udp_local(const WrtcUdp* u, WrtcAddress* local);
/* Devolve bytes enviados ou erro negativo. */
int      wrtc_udp_send(WrtcUdp* u, const void* data, size_t n, const WrtcAddress* destination);
/* Espera ate espera_ms (0 = nao espera, -1 = para sempre). Devolve bytes, 0 se nada chegou, ou erro. */
int      wrtc_udp_receive(WrtcUdp* u, void* buf, size_t cap, WrtcAddress* origin, int wait_ms);
/* Descritor do sistema, para o laco de eventos da conexao esperar varios sockets juntos. */
intptr_t wrtc_udp_descriptor(const WrtcUdp* u);
/* Espera ate espera_ms (0 = nao espera, -1 = para sempre) algum dos n sockets ter datagrama
 * (poll/WSAPoll). prontos[i] = 1 nos que tem. Devolve quantos, 0 se o prazo venceu, ou erro.
 * Sem sockets (n = 0) so dorme espera_ms; com -1 e WRTC_ERROR_ARGUMENT (dormiria para sempre). */
int      wrtc_udp_wait(WrtcUdp* const* v, int n, int wait_ms, uint8_t* ready);
/* O mesmo para descritores quaisquer (UDP e TCP juntos): pronto = tem o que ler, conexao para
 * aceitar, fim ou erro. Sem descritores, so dorme espera_ms (com -1 e argumento invalido). */
int      wrtc_network_wait(const intptr_t* descriptors, int n, int wait_ms, uint8_t* ready);
/* Enderecos IP das interfaces ativas (candidatos host): IPv4 e IPv6 global, sem o link-local
 * IPv6; com 'loopback' tambem 127.0.0.1 e ::1. Devolve quantos (no maximo 'max') ou erro.
 * Com mais enderecos que 'max', a escolha e wrtc_network_choose (nao a ordem do sistema). */
int      wrtc_network_addresses(WrtcAddress* v, int max, int loopback);

/* Uma interface vista pelo sistema, com o que pesa na escolha. */
typedef struct WrtcNetworkInterface
{
    WrtcAddress e;
    int          loopback;   /* 127.0.0.1, ::1 */
    int          gateway;    /* a interface tem rota padrao (a rede de verdade) */
    int          virtual_;   /* adaptador de maquina virtual ou conteiner (vEthernet, docker, veth...) */
} WrtcNetworkInterface;

/* Escolhe ate 'max' enderecos de 'todas' (11/11: com WSL, Docker e VPN a maquina passa de 8
 * enderecos, e pegar os primeiros da lista do sistema deixava de fora a rede de verdade e o
 * 127.0.0.1). Ordem: com gateway, depois os outros, os virtuais por ultimo; IPv4 antes do IPv6;
 * dentro disso a ordem do sistema. Com 'loopback', 127.0.0.1 e ::1 entram sempre (no fim). */
int      wrtc_network_choose(const WrtcNetworkInterface* all, int n, WrtcAddress* v, int max, int loopback);

#ifdef __cplusplus
}
#endif

#endif
