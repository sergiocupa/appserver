//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): socket TCP nao bloqueante (IPv4 e IPv6), para o canal de controle
//  da sessao direta (fase 6). Sem buffer proprio: quem chama guarda o que nao coube no envio e
//  remonta as mensagens que chegam em pedacos.
//
//  Ligado sempre: TCP_NODELAY (mensagens de controle curtas saem na hora) e keepalive (30 s
//  parado, depois uma sonda a cada 5 s), que acusa um canal morto mesmo sem nada para enviar.

#ifndef WRTC_TCP_H
#define WRTC_TCP_H

#include "base/wrtc_udp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WrtcTcp WrtcTcp;

/* Escuta no endereco local (ip zerado = qualquer; porta 0 = efemera). 'fila' = backlog. */
WrtcTcp* wrtc_tcp_listen(const WrtcAddress* local, int queue, int* error);
/* Aceita uma conexao pendente (nao bloqueia). NULL sem pendente (*erro = WRTC_OK) ou com erro. */
WrtcTcp* wrtc_tcp_accept(WrtcTcp* listener, WrtcAddress* origin, int* error);
/* Comeca a conectar sem bloquear; wrtc_tcp_connected diz quando terminou. */
WrtcTcp* wrtc_tcp_connect_init(const WrtcAddress* destination, int* error);
/* 1 = conectado, 0 = ainda nao (esperou ate espera_ms), negativo = falhou (recusado, sem rota). */
int      wrtc_tcp_connected(WrtcTcp* t, int wait_ms);
/* Conecta esperando ate espera_ms. NULL se falhar ou o prazo vencer. */
WrtcTcp* wrtc_tcp_connect(const WrtcAddress* destination, int wait_ms, int* error);
/* Envia o que couber: devolve os bytes aceitos (0 = buffer do sistema cheio) ou erro
 * (WRTC_ERROR_CLOSED se o outro lado fechou). */
int      wrtc_tcp_send(WrtcTcp* t, const void* data, size_t n);
/* Le o que houver: bytes (>0), 0 = nada agora, WRTC_ERROR_CLOSED = fim do fluxo, ou erro. */
int      wrtc_tcp_receive(WrtcTcp* t, void* buf, size_t cap);
int      wrtc_tcp_local(const WrtcTcp* t, WrtcAddress* local);
int      wrtc_tcp_remote(const WrtcTcp* t, WrtcAddress* remote);
intptr_t wrtc_tcp_descriptor(const WrtcTcp* t);
void     wrtc_tcp_close(WrtcTcp* t);

#ifdef __cplusplus
}
#endif

#endif
