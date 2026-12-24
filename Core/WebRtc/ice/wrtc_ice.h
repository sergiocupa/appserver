//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 4 (ice): agente ICE completo (RFC 8445), com trickle (RFC 8838) e
//  consentimento (RFC 7675). Um componente so (rtcp-mux + BUNDLE: tudo numa porta).
//
//  Sem I/O proprio, como o cliente TURN: quem chama registra as bases (enderecos locais dos
//  sockets que abriu), passa o relogio e os datagramas que chegam, e recebe de volta os
//  datagramas a enviar (base + destino), a rota dos dados da aplicacao e os eventos.
//
//  Coleta: host (cada base), srflx (Binding a servidores STUN) e relay (cliente TURN por base
//  e servidor). Candidato srflx nao forma par (o RFC o troca pela base, e seria redundante).
//  Verificacoes no ritmo Ta (50 ms), com retransmissao (RTO >= 500 ms, 7 envios), estados
//  Frozen/Waiting/In-Progress/Succeeded/Failed por fundacao, verificacoes disparadas,
//  prflx remoto aprendido da verificacao que chega, conflito de papel (487), nomeacao regular
//  (quem controla nomeia com USE-CANDIDATE; quem e controlado escolhe o de maior prioridade).
//
//  Candidatos mDNS do Chrome ("xxxx.local") nao sao resolvidos: ficam de fora e o caminho
//  aparece como prflx quando a verificacao do Chrome chega (o agente responde e verifica de volta).
//
//  Consentimento: a cada ~5 s (0,8 a 1,2 x) uma verificacao no par escolhido. Sem resposta
//  por 10 s: DESCONECTADO (volta a CONECTADO se responder); por 30 s: FALHOU e para de enviar.
//
//  Laco de quem usa (uma thread):
//      wrtc_ice_tick(ag, agora);
//      while ((n = wrtc_ice_next_send(ag, &base, &destino, buf, cap)) > 0) enviar pela base;
//      while (wrtc_ice_next_event(ag, &ev)) tratar (candidato local -> sinalizacao, estado...);
//      datagrama que chegou na base: wrtc_ice_receive(ag, base, &origem, d, n, agora, &ev)
//          -> ev.tipo == WRTC_ICE_EV_DATA: dado da aplicacao (DTLS/RTP), ja sem o envelope TURN;
//      dado para enviar: wrtc_ice_send(ag, d, n, tmp, cap, &rota) e enviar rota.dados pela base;
//      esperar ate wrtc_ice_deadline(ag) ou chegar datagrama.

#ifndef WRTC_ICE_H
#define WRTC_ICE_H

#include "base/wrtc_base.h"
#include "base/wrtc_udp.h"
#include "sdp/wrtc_sdp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WRTC_ICE_MAX_BASES    8
#define WRTC_ICE_MAX_STUN     2
#define WRTC_ICE_MAX_TURN     2
#define WRTC_ICE_MAX_LOCAIS   32
/* Remotos: um cliente com VPN, Hyper-V ou Docker tem dezenas de enderecos, e o Chrome que oferece
 * coleta para cada secao de midia antes de o BUNDLE ser confirmado (09/11: 20 enderecos x 2
 * secoes = 40 candidatos; com 32 vagas, os 8 ultimos eram recusados e, com a tabela cheia, nem o
 * peer-reflexivo aprendido pela verificacao do outro lado entrava). Pares acompanham. */
#define WRTC_ICE_MAX_REMOTES  64
#define WRTC_ICE_MAX_PAIRS    256
#define WRTC_ICE_TA_MS        50

typedef enum WrtcIceState
{
    WRTC_ICE_NEW = 0,
    WRTC_ICE_CHECKING,
    WRTC_ICE_CONNECTED,
    WRTC_ICE_DISCONNECTED,
    WRTC_ICE_FAILED,
    WRTC_ICE_CLOSED
} WrtcIceState;

typedef enum WrtcIceType
{
    WRTC_ICE_HOST = 0,
    WRTC_ICE_SRFLX,
    WRTC_ICE_PRFLX,
    WRTC_ICE_RELAY
} WrtcIceType;

typedef struct WrtcIceConfig
{
    int      controlando;            /* 1 = controlling (quem faz a oferta) */
    int      so_relay;               /* 1 = so candidatos TURN (iceTransportPolicy "relay") */
    uint64_t tiebreaker;              /* 0 = aleatorio (fixar so em teste) */
    uint32_t consent_ms;       /* 0 = 5000 */
    uint32_t disconnected_ms;        /* 0 = 10000 */
    uint32_t failure_ms;               /* 0 = 30000 (RFC 7675) */
    uint32_t wait_nomination_ms;     /* 0 = 500: espera por par melhor antes de nomear */
    uint32_t wait_candidates_ms;   /* 0 = 30000: sem par vivo e sem novidade -> FALHOU mesmo sem fim-de-candidatos */
} WrtcIceConfig;

typedef enum WrtcIceEventType
{
    WRTC_ICE_EV_NONE = 0,
    WRTC_ICE_EV_CANDIDATE,           /* candidato local novo: ev.indice (wrtc_ice_local_candidate) */
    WRTC_ICE_EV_END_OF_CANDIDATES,      /* coleta local terminou */
    WRTC_ICE_EV_STATE,              /* ev.estado */
    WRTC_ICE_EV_SELECTED,         /* par escolhido mudou (wrtc_ice_selected_pair) */
    WRTC_ICE_EV_ROLE,               /* papel trocado por conflito: ev.controlando */
    WRTC_ICE_EV_DATA                /* so em wrtc_ice_receive: dado da aplicacao */
} WrtcIceEventType;

typedef struct WrtcIceEvent
{
    WrtcIceEventType type;
    int               idx;
    WrtcIceState     state;
    int               controlando;
    const uint8_t*    data;         /* aponta para dentro do datagrama recebido */
    size_t            n;
    WrtcAddress      origin;        /* de quem veio o dado (o par, mesmo vindo pelo relay) */
} WrtcIceEvent;

typedef struct WrtcIceRoute
{
    int            base;
    WrtcAddress   destination;
    const uint8_t* data;            /* o proprio buffer de quem chamou (direto) ou 'tmp' (pelo relay) */
    size_t         n;
} WrtcIceRoute;

typedef struct WrtcIceParInfo
{
    WrtcIceType  local_type, type_remote;
    WrtcAddress local, remote;
    int          base;
    int          via_relay;
    uint64_t     priority;
} WrtcIceParInfo;

typedef struct WrtcIceCounters
{
    int checks_sent, retransmissions, checks_received, respostas_ok, respostas_error;
    int refusals_401, refusals_400, refusals_420, conflicts_487_sent, conflicts_487_received, swaps_de_role;
    int prflx_remotes, mdns_ignored, remotes_ignored, pairs, pairs_failed, pairs_refused;
    int consents_sent, consents_ok, restarts, nominations;
} WrtcIceCounters;

typedef struct WrtcIceAgent WrtcIceAgent;

WrtcIceAgent* wrtc_ice_create(const WrtcIceConfig* cfg);     /* NULL = padroes, controlled */
void           wrtc_ice_destroy(WrtcIceAgent* ag);

/* Coleta: bases e servidores antes de wrtc_ice_gather. Devolve o indice (base) ou erro. */
int  wrtc_ice_add_base(WrtcIceAgent* ag, const WrtcAddress* local);
int  wrtc_ice_server_stun(WrtcIceAgent* ag, const WrtcAddress* server);
int  wrtc_ice_server_turn(WrtcIceAgent* ag, const WrtcAddress* server, const char* user, const char* password);
int  wrtc_ice_gather(WrtcIceAgent* ag, uint64_t now_us);
int  wrtc_ice_gathering_done(const WrtcIceAgent* ag);
int  wrtc_ice_n_locais(const WrtcIceAgent* ag);
int  wrtc_ice_local_candidate(const WrtcIceAgent* ag, int i, WrtcSdpCandidate* c);

/* Credenciais (RFC 8445 5.3): locais geradas na criacao e em cada reinicio. */
const char* wrtc_ice_ufrag(const WrtcIceAgent* ag);
const char* wrtc_ice_pwd(const WrtcIceAgent* ag);
int  wrtc_ice_remote_credentials(WrtcIceAgent* ag, const char* ufrag, const char* pwd, uint64_t now_us);
/* Papel antes de conhecer o outro lado (quem oferece controla; a conexao so sabe na negociacao). */
int  wrtc_ice_role(WrtcIceAgent* ag, int controlando);

/* Candidatos remotos, no SDP ou um a um (trickle). mDNS ".local" e aceito e ignorado. */
int  wrtc_ice_add_remote(WrtcIceAgent* ag, const WrtcSdpCandidate* c, uint64_t now_us);
/* Candidatos que o SDP ou a negociacao descartaram por limite: entram em remotos_ignorados. */
void wrtc_ice_count_ignored(WrtcIceAgent* ag, int n);
void wrtc_ice_end_of_remote_candidates(WrtcIceAgent* ag);

int      wrtc_ice_tick(WrtcIceAgent* ag, uint64_t now_us);
uint64_t wrtc_ice_deadline(const WrtcIceAgent* ag);
/* Proximo datagrama: tamanho (e base/destino), 0 se nao ha, ou erro. */
int      wrtc_ice_next_send(WrtcIceAgent* ag, int* base, WrtcAddress* destination, uint8_t* buf, size_t cap);
/* Datagrama que chegou na base. WRTC_OK (ver ev; DADOS = da aplicacao) ou erro se nao era nosso. */
int      wrtc_ice_receive(WrtcIceAgent* ag, int base, const WrtcAddress* origin, const uint8_t* data, size_t n,
                         uint64_t now_us, WrtcIceEvent* ev);
/* Eventos pendentes (candidatos, estado, selecao, papel). Devolve 1 se havia. */
int      wrtc_ice_next_event(WrtcIceAgent* ag, WrtcIceEvent* ev);

/* Rota de um dado da aplicacao pelo par escolhido (ou pelo anterior, durante um reinicio).
 * Direto: rota.dados = dados, sem copia. Pelo relay: envelope TURN montado em 'tmp'. */
int  wrtc_ice_send(WrtcIceAgent* ag, const void* data, size_t n, uint8_t* tmp, size_t cap, WrtcIceRoute* route);

/* Reinicio (RFC 8445 9): credenciais novas, candidatos remotos e pares refeitos; o par antigo
 * segue levando dados ate o novo ser escolhido (ou FALHOU depois de falha_ms). */
int  wrtc_ice_restart(WrtcIceAgent* ag, uint64_t now_us);
/* Troca de rede: substitui os sockets locais (bases), reinicia o ICE e recoleta do zero. */
int  wrtc_ice_change_bases(WrtcIceAgent* ag, const WrtcAddress* bases, int n_bases, uint64_t now_us);
/* Pede liberacao (LIFETIME 0) das alocacoes TURN ativas antes de fechar sockets antigos. */
void wrtc_ice_release_relays(WrtcIceAgent* ag, uint64_t now_us);
int  wrtc_ice_close(WrtcIceAgent* ag, uint64_t now_us);

WrtcIceState wrtc_ice_state(const WrtcIceAgent* ag);
int  wrtc_ice_controlando(const WrtcIceAgent* ag);
int  wrtc_ice_selected_pair(const WrtcIceAgent* ag, WrtcIceParInfo* info);
const WrtcIceCounters* wrtc_ice_counters(const WrtcIceAgent* ag);

/* Formulas do RFC 8445 (5.1.2.1 e 6.1.2.3), expostas para teste. */
uint32_t wrtc_ice_priority(WrtcIceType type, uint16_t local_preference, uint8_t component);
uint64_t wrtc_ice_pair_priority(uint32_t do_controller, uint32_t do_controlled);
const char* wrtc_ice_type_text(WrtcIceType type);

#ifdef __cplusplus
}
#endif

#endif
