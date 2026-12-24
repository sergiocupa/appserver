//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (turn): cliente TURN sobre UDP (RFC 8656).
//
//  Sem I/O proprio: o cliente gera os datagramas que vao para o servidor TURN e consome os que
//  chegam dele; quem chama cuida do socket e do relogio. Assim o mesmo codigo serve ao agente
//  ICE (que multiplexa o socket) e aos testes em memoria.
//
//  Ciclo: wrtc_turn_alloc -> (401 com REALM/NONCE -> repete com credencial de longo prazo) ->
//  ALOCADO (endereco de relay + endereco mapeado, que tambem serve de candidato srflx).
//  Permissoes (5 min) e canais (10 min) sao renovados sozinhos antes de vencer; a alocacao
//  tambem (Refresh). Nonce vencido (438) e refeito sem intervencao.
//
//  Laco de quem usa:
//      wrtc_turn_tick(c, agora);                    -- retransmissoes e renovacoes
//      while ((n = wrtc_turn_next_send(c, buf, cap)) > 0) enviar(buf, n) ao servidor;
//      ao receber do servidor: wrtc_turn_receive(c, dados, n, agora, &ev) e tratar o evento;
//      esperar ate wrtc_turn_deadline(c) ou chegar dado.

#ifndef WRTC_TURN_H
#define WRTC_TURN_H

#include "base/wrtc_base.h"
#include "base/wrtc_udp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_TURN_MAX_PAIRS   16
#define WRTC_TURN_CHANNEL_MIN   0x4000
#define WRTC_TURN_CHANNEL_MAX   0x7FFF
#define WRTC_TURN_PERMISSION_S 300      /* vida de uma permissao (RFC 8656 9) */
#define WRTC_TURN_CHANNEL_S     600      /* vida de um canal (RFC 8656 12) */

typedef enum WrtcTurnState
{
    WRTC_TURN_INITIAL = 0,
    WRTC_TURN_ALLOCATING,
    WRTC_TURN_ALLOCATED,
    WRTC_TURN_RELEASING,
    WRTC_TURN_RELEASED,
    WRTC_TURN_FAILED
} WrtcTurnState;

typedef enum WrtcTurnEventType
{
    WRTC_TURN_EV_NONE = 0,
    WRTC_TURN_EV_DATA,          /* dados de um par chegaram pelo relay */
    WRTC_TURN_EV_ALLOCATED,
    WRTC_TURN_EV_PERMISSION,      /* permissao instalada para ev.par */
    WRTC_TURN_EV_CHANNEL,          /* canal ativo para ev.par */
    WRTC_TURN_EV_RELEASED,
    WRTC_TURN_EV_FAILURE           /* ev.codigo: codigo STUN ou 0 (sem resposta) */
} WrtcTurnEventType;

typedef struct WrtcTurnEvent
{
    WrtcTurnEventType type;
    WrtcAddress       par;
    const uint8_t*     data;     /* aponta para dentro do datagrama recebido */
    size_t             n;
    int                code;
} WrtcTurnEvent;

typedef struct WrtcTurnClient WrtcTurnClient;

WrtcTurnClient* wrtc_turn_create(const WrtcAddress* server, const char* user, const char* password);
void           wrtc_turn_destroy(WrtcTurnClient* c);

int            wrtc_turn_alloc(WrtcTurnClient* c, uint64_t now_us);
int            wrtc_turn_allow(WrtcTurnClient* c, const WrtcAddress* par, uint64_t now_us);
int            wrtc_turn_channel(WrtcTurnClient* c, const WrtcAddress* par, uint64_t now_us);
int            wrtc_turn_free(WrtcTurnClient* c, uint64_t now_us);

int            wrtc_turn_tick(WrtcTurnClient* c, uint64_t now_us);
uint64_t       wrtc_turn_deadline(const WrtcTurnClient* c);
/* Proximo datagrama para o servidor (tamanho), 0 se nao ha, ou erro. */
int            wrtc_turn_next_send(WrtcTurnClient* c, uint8_t* buf, size_t cap);
/* Datagrama vindo do servidor. Devolve WRTC_OK (ver ev) ou erro se nao era nosso/malformado. */
int            wrtc_turn_receive(WrtcTurnClient* c, const uint8_t* data, size_t n, uint64_t now_us, WrtcTurnEvent* ev);
/* Monta em 'saida' o datagrama que leva 'dados' ao par pelo relay: ChannelData se ha canal,
 * senao Send indication. Devolve o tamanho para enviar ao servidor. */
int            wrtc_turn_send(WrtcTurnClient* c, const WrtcAddress* par, const void* data, size_t n, uint8_t* output, size_t cap);

WrtcTurnState wrtc_turn_state(const WrtcTurnClient* c);
int            wrtc_turn_error_code(const WrtcTurnClient* c);
int            wrtc_turn_relayed_address(const WrtcTurnClient* c, WrtcAddress* e);
int            wrtc_turn_mapped_address(const WrtcTurnClient* c, WrtcAddress* e);
const WrtcAddress* wrtc_turn_server(const WrtcTurnClient* c);
int            wrtc_turn_has_permission(const WrtcTurnClient* c, const WrtcAddress* par);
int            wrtc_turn_has_channel(const WrtcTurnClient* c, const WrtcAddress* par);

/* ChannelData (RFC 8656 12.4): 2 bytes de canal, 2 de tamanho, dados, preenchimento a 4. */
int            wrtc_turn_is_channeldata(const uint8_t* d, size_t n);
int            wrtc_turn_channeldata_write(uint16_t channel, const void* data, size_t n, uint8_t* output, size_t cap);
int            wrtc_turn_channeldata_read(const uint8_t* d, size_t n, uint16_t* channel, const uint8_t** data, size_t* n_data);

#ifdef __cplusplus
}
#endif

#endif
