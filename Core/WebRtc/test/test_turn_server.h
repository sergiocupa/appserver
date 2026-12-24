//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Servidor TURN minimo, so para os testes do cliente (etapa 2.3). Uma alocacao (um cliente),
//  credencial de longo prazo com desafio 401 e nonce que vence (438), Refresh/LIFETIME,
//  CreatePermission, ChannelBind, Send/Data indication e ChannelData nos dois sentidos, com
//  vencimento de alocacao, permissao e canal pelo relogio que o teste passa.
//
//  Sem I/O: o teste entrega o que o cliente mandou (do_cliente) e o que um par mandou ao
//  endereco de relay (do_par), e retira os datagramas que o servidor quer enviar (saida).
//  O teste com UDP real so liga sockets nestas tres funcoes.
//
//  Nao e um servidor de producao: e o outro lado conhecido e controlavel do teste. A
//  interoperabilidade com um servidor de referencia (coturn) e um passo separado.

#ifndef WRTC_TEST_SERVER_TURN_H
#define WRTC_TEST_SERVER_TURN_H

#include "base/wrtc_udp.h"

typedef struct ServTurn ServTurn;

typedef struct ServTurnCounters
{
    int requests;                  /* pedidos recebidos (com retransmissoes) */
    int challenges_401;             /* pedido sem credencial: 401 com REALM/NONCE */
    int refusals_401;              /* credencial errada */
    int nonce_438;
    int errors_others;             /* 400, 420, 437, 442 */
    int allocations, resends_allocation, refreshes, releases, permissions, channels;
    int send_ind, channeldata_of_client, to_par;
    int to_client_data, to_client_channel;
    int dropped_without_permission, dropped_without_channel, dropped_muted, malformed;
    int expired_allocation, expired_permission, expired_channel;
} ServTurnCounters;

ServTurn* serv_turn_create(const WrtcAddress* address, const WrtcAddress* relay,
                         const char* realm, const char* user, const char* password);
void      serv_turn_destroy(ServTurn* s);

/* Controles do teste. */
void      serv_turn_life(ServTurn* s, uint32_t seconds);          /* LIFETIME oferecido (600) */
void      serv_turn_nonce_life(ServTurn* s, uint32_t seconds);    /* 0 = nonce nao vence sozinho */
void      serv_turn_expires_nonce(ServTurn* s);                      /* troca o nonce agora */
void      serv_turn_muted(ServTurn* s, int muted);                   /* descarta tudo do cliente */
void      serv_turn_without_integrity(ServTurn* s, int silence);         /* sucesso sai sem MESSAGE-INTEGRITY */

const ServTurnCounters* serv_turn_counters(const ServTurn* s);
int       serv_turn_allocated(ServTurn* s, uint64_t now_us);
int       serv_turn_allowed(ServTurn* s, const WrtcAddress* par, uint64_t now_us);
uint16_t  serv_turn_channel_of(ServTurn* s, const WrtcAddress* par, uint64_t now_us);   /* 0 = sem canal */

void      serv_turn_of_client(ServTurn* s, const WrtcAddress* origin, const uint8_t* d, size_t n, uint64_t now_us);
void      serv_turn_of_par(ServTurn* s, const WrtcAddress* origin, const uint8_t* d, size_t n, uint64_t now_us);
/* Proximo datagrama a enviar: para o cliente (pelo endereco do servidor) ou para um par (pelo
 * endereco de relay). Devolve o tamanho ou 0 se nao ha. */
int       serv_turn_output(ServTurn* s, WrtcAddress* destination, int* to_client, uint8_t* buf, size_t cap);

#endif
