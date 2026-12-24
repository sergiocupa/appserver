//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 4 (ice): agente ICE completo (ver wrtc_ice.h).

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "ice/wrtc_ice.h"
#include "stun/wrtc_stun.h"
#include "turn/wrtc_turn.h"
#include "crypto/wrtc_crypto.h"
#include "base/wrtc_crc.h"
#include <stdio.h>
#include <string.h>

#define MS            1000ULL
#define RC            7                /* envios por transacao (RFC 8489) */
#define MAX_GATHERINGS   (WRTC_ICE_MAX_BASES * WRTC_ICE_MAX_STUN)
#define MAX_RELAYS    (WRTC_ICE_MAX_BASES * WRTC_ICE_MAX_TURN)
#define MAX_RESP      16
#define MAX_EVENTS   64
#define MAX_TRIGGER   32
#define MAX_QUEUE      (WRTC_ICE_MAX_PAIRS + MAX_GATHERINGS + 1)
#define UFRAG_MAX     64
#define PWD_MAX       128
#define MSG_MAX       320              /* verificacao: USERNAME ate 129 + o resto, com folga */

typedef enum { P_FROZEN = 0, P_WAITING, P_PROGRESS, P_SUCCESS, P_FAILED } StatePar;
typedef enum { Q_PAR = 0, Q_COLLECT, Q_CONSENT } TypeItem;

typedef struct Local
{
    WrtcIceType  type;
    WrtcAddress end, rel;
    uint32_t     priority;
    char         foundation_str[33];
    int          base;
    int          relay;            /* indice em relays (candidato relay), senao -1 */
} Local;

typedef struct Remote
{
    WrtcIceType  type;
    WrtcAddress end;
    uint32_t     priority;
    char         foundation_str[33];
} Remote;

typedef struct Par
{
    int               local, remote;
    uint64_t          priority;
    StatePar         state;
    int               nominated;
    int               nominating;        /* a transacao em curso leva USE-CANDIDATE */
    int               requested_nomination;  /* chegou USE-CANDIDATE do controlador */
    int               em_transaction;
    int               role;           /* papel com que a transacao comecou (as retransmissoes repetem) */
    WrtcStunTransaction t;
    /* transacao cancelada por uma verificacao disparada (7.3.1.4): nao retransmite mais, mas a
     * resposta dela ainda vale */
    int               has_old, role_old;
    uint8_t           tid_old[12];
} Par;

typedef struct Collect
{
    int               base, server, activated;
    WrtcStunTransaction t;
} Collect;

typedef struct Relay
{
    int              base, server, done;
    WrtcTurnClient* c;
} Relay;

typedef struct Resp
{
    int          base, relay;
    WrtcAddress destination;
    int          n;
    uint8_t      d[192];
} Resp;

typedef struct TurnCfg
{
    WrtcAddress end;
    char         user[129], password[129];
} TurnCfg;

typedef struct Item { uint8_t type; int idx; } Item;

struct WrtcIceAgent
{
    WrtcIceConfig  cfg;
    int            controlando;
    uint64_t       tiebreaker;
    char           ufrag[UFRAG_MAX + 1], pwd[PWD_MAX + 1];
    char           rufrag[UFRAG_MAX + 1], rpwd[PWD_MAX + 1];
    int            has_remote;
    WrtcIceState  state;

    WrtcAddress   bases[WRTC_ICE_MAX_BASES];
    int            n_bases;
    WrtcAddress   stun[WRTC_ICE_MAX_STUN];
    int            n_stun;
    TurnCfg        turn[WRTC_ICE_MAX_TURN];
    int            n_turn;
    int            gathered, gathering_end_notified;

    Local          locais[WRTC_ICE_MAX_LOCAIS];
    int            n_locais;
    Remote         remotes[WRTC_ICE_MAX_REMOTES];
    int            n_remotes, end_of_remotes;
    unsigned       seq_prflx;
    Par            pairs[WRTC_ICE_MAX_PAIRS];
    int            n_pairs;
    Collect         gatherings[MAX_GATHERINGS];
    int            n_gatherings;
    Relay          relays[MAX_RELAYS];
    int            n_relays;

    int            trigger_queue[MAX_TRIGGER];
    int            n_trigger;
    Item           queue[MAX_QUEUE];
    int            queue_ini, queue_n;
    Resp           resp[MAX_RESP];
    int            resp_ini, resp_n;
    WrtcIceEvent  events[MAX_EVENTS];
    int            ev_ini, ev_n;

    uint64_t       next_ta, ult_news, first_valid;
    int            completed, selected;

    WrtcStunTransaction consent;
    int            consent_active;
    uint64_t       next_consent, ult_consent_ok;

    int            restarting;
    int            redetermined;   /* ja aceitou o papel do outro lado neste reinicio (A3, 4.4) */
    uint64_t       restart_limit;
    struct
    {
        int active, base, relay, controlando;
        uint32_t priority;
        WrtcAddress destination;
        WrtcIceParInfo info;
        char ufrag[UFRAG_MAX + 1], pwd[PWD_MAX + 1];
        char rufrag[UFRAG_MAX + 1], rpwd[PWD_MAX + 1];
    } previous;

    WrtcIceCounters ct;
};

/* ================================================================== formulas */

static uint8_t pref_type(WrtcIceType t)
{
    switch (t)
    {
        case WRTC_ICE_HOST:  return 126;
        case WRTC_ICE_PRFLX: return 110;
        case WRTC_ICE_SRFLX: return 100;
        default:             return 0;
    }
}

uint32_t wrtc_ice_priority(WrtcIceType type, uint16_t local_preference, uint8_t component)
{
    return ((uint32_t)pref_type(type) << 24) | ((uint32_t)local_preference << 8) | (uint32_t)(256 - component);
}

uint64_t wrtc_ice_pair_priority(uint32_t g, uint32_t d)
{
    uint64_t smallest = g < d ? g : d, largest = g > d ? g : d;
    return (smallest << 32) + 2 * largest + (g > d ? 1 : 0);
}

const char* wrtc_ice_type_text(WrtcIceType type)
{
    switch (type)
    {
        case WRTC_ICE_HOST:  return "host";
        case WRTC_ICE_SRFLX: return "srflx";
        case WRTC_ICE_PRFLX: return "prflx";
        case WRTC_ICE_RELAY: return "relay";
        default:             return "?";
    }
}

static int type_de_text(const char* s, WrtcIceType* t)
{
    if (strcmp(s, "host") == 0) *t = WRTC_ICE_HOST;
    else if (strcmp(s, "srflx") == 0) *t = WRTC_ICE_SRFLX;
    else if (strcmp(s, "prflx") == 0) *t = WRTC_ICE_PRFLX;
    else if (strcmp(s, "relay") == 0) *t = WRTC_ICE_RELAY;
    else return 0;
    return 1;
}

static void credential(char* dst, int n)
{
    static const char ice_char[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t r[PWD_MAX];
    wrtc_random(r, (size_t)n);
    for (int i = 0; i < n; i++) dst[i] = ice_char[r[i] & 63];
    dst[n] = '\0';
}

/* Fundacao (RFC 8445 5.1.1.3): igual para mesmo tipo, mesmo IP de base e mesmo servidor. */
static void foundation_str(char* dst, WrtcIceType type, const WrtcAddress* base, int server)
{
    uint8_t k[24];
    k[0] = (uint8_t)type;
    k[1] = base->family;
    memcpy(k + 2, base->ip, 16);
    k[18] = (uint8_t)(server + 1);
    k[19] = 17;                                        /* UDP */
    snprintf(dst, 33, "%u", (unsigned)wrtc_crc32(0, k, 20));
}

/* ================================================================== eventos e estado */

static void event(WrtcIceAgent* ag, const WrtcIceEvent* e)
{
    if (ag->ev_n == MAX_EVENTS) { ag->ev_ini = (ag->ev_ini + 1) % MAX_EVENTS; ag->ev_n--; }
    ag->events[(ag->ev_ini + ag->ev_n) % MAX_EVENTS] = *e;
    ag->ev_n++;
}

static void change_state(WrtcIceAgent* ag, WrtcIceState fresh)
{
    if (ag->state == fresh) return;
    ag->state = fresh;
    WrtcIceEvent e;
    memset(&e, 0, sizeof e);
    e.type = WRTC_ICE_EV_STATE;
    e.state = fresh;
    event(ag, &e);
}

/* ================================================================== filas */

static void enqueue(WrtcIceAgent* ag, TypeItem type, int idx)
{
    for (int k = 0; k < ag->queue_n; k++)
    {
        const Item* it = &ag->queue[(ag->queue_ini + k) % MAX_QUEUE];
        if (it->type == type && it->idx == idx) return;
    }
    if (ag->queue_n == MAX_QUEUE) return;
    Item* it = &ag->queue[(ag->queue_ini + ag->queue_n) % MAX_QUEUE];
    it->type = (uint8_t)type;
    it->idx = idx;
    ag->queue_n++;
}

static void fire(WrtcIceAgent* ag, int p)
{
    for (int k = 0; k < ag->n_trigger; k++) if (ag->trigger_queue[k] == p) return;
    if (ag->n_trigger < MAX_TRIGGER) ag->trigger_queue[ag->n_trigger++] = p;
}

static Resp* new_response(WrtcIceAgent* ag, int base, int relay, const WrtcAddress* destination)
{
    if (ag->resp_n == MAX_RESP) return NULL;          /* rajada maior que a fila: o outro lado retransmite */
    Resp* r = &ag->resp[(ag->resp_ini + ag->resp_n) % MAX_RESP];
    r->base = base;
    r->relay = relay;
    r->destination = *destination;
    r->n = 0;
    return r;
}

/* ================================================================== candidatos e pares */

static int find_remote(const WrtcIceAgent* ag, const WrtcAddress* e)
{
    for (int i = 0; i < ag->n_remotes; i++) if (wrtc_address_equal(&ag->remotes[i].end, e)) return i;
    return -1;
}

static int find_par(const WrtcIceAgent* ag, int l, int r)
{
    for (int i = 0; i < ag->n_pairs; i++) if (ag->pairs[i].local == l && ag->pairs[i].remote == r) return i;
    return -1;
}

static int local_host(const WrtcIceAgent* ag, int base)
{
    for (int i = 0; i < ag->n_locais; i++) if (ag->locais[i].type == WRTC_ICE_HOST && ag->locais[i].base == base) return i;
    return -1;
}

static int local_relay(const WrtcIceAgent* ag, int relay)
{
    for (int i = 0; i < ag->n_locais; i++) if (ag->locais[i].type == WRTC_ICE_RELAY && ag->locais[i].relay == relay) return i;
    return -1;
}

static uint64_t priority_par(const WrtcIceAgent* ag, const Par* p)
{
    uint32_t l = ag->locais[p->local].priority, r = ag->remotes[p->remote].priority;
    return ag->controlando ? wrtc_ice_pair_priority(l, r) : wrtc_ice_pair_priority(r, l);
}

static int same_foundation(const WrtcIceAgent* ag, const Par* a, const Par* b)
{
    return strcmp(ag->locais[a->local].foundation_str, ag->locais[b->local].foundation_str) == 0 &&
           strcmp(ag->remotes[a->remote].foundation_str, ag->remotes[b->remote].foundation_str) == 0;
}

static int create_par(WrtcIceAgent* ag, int l, int r, uint64_t now)
{
    const Local* lc = &ag->locais[l];
    const Remote* rc = &ag->remotes[r];
    if (lc->end.family != rc->end.family) return -1;
    int i = find_par(ag, l, r);
    if (i >= 0) return i;
    if (ag->n_pairs == WRTC_ICE_MAX_PAIRS) { ag->ct.pairs_refused++; return -1; }
    if (lc->type == WRTC_ICE_RELAY)
    {
        /* o relay so encaminha do IP com permissao: pede ja, a verificacao espera por ela */
        if (wrtc_turn_allow(ag->relays[lc->relay].c, &rc->end, now) != WRTC_OK) { ag->ct.pairs_refused++; return -1; }
    }
    Par* p = &ag->pairs[ag->n_pairs];
    memset(p, 0, sizeof *p);
    p->local = l;
    p->remote = r;
    p->priority = priority_par(ag, p);
    /* estado inicial por fundacao (RFC 8445 6.1.2.6, RFC 8838 10) */
    p->state = P_WAITING;
    for (int k = 0; k < ag->n_pairs; k++)
    {
        const Par* q = &ag->pairs[k];
        if (!same_foundation(ag, p, q)) continue;
        if (q->state == P_SUCCESS) { p->state = P_WAITING; break; }
        if (q->state == P_WAITING || q->state == P_PROGRESS || q->state == P_FROZEN) p->state = P_FROZEN;
    }
    ag->n_pairs++;
    ag->ct.pairs++;
    ag->ult_news = now;
    return ag->n_pairs - 1;
}

static void pair_local(WrtcIceAgent* ag, int l, uint64_t now)
{
    if (ag->locais[l].type != WRTC_ICE_HOST && ag->locais[l].type != WRTC_ICE_RELAY) return;
    for (int r = 0; r < ag->n_remotes; r++) create_par(ag, l, r, now);
}

static void pair_remote(WrtcIceAgent* ag, int r, uint64_t now)
{
    for (int l = 0; l < ag->n_locais; l++)
        if (ag->locais[l].type == WRTC_ICE_HOST || ag->locais[l].type == WRTC_ICE_RELAY) create_par(ag, l, r, now);
}

static void end_gathering(WrtcIceAgent* ag)
{
    if (!ag->gathered || ag->gathering_end_notified) return;
    for (int i = 0; i < ag->n_gatherings; i++) if (ag->gatherings[i].activated) return;
    for (int i = 0; i < ag->n_relays; i++) if (!ag->relays[i].done) return;
    ag->gathering_end_notified = 1;
    WrtcIceEvent e;
    memset(&e, 0, sizeof e);
    e.type = WRTC_ICE_EV_END_OF_CANDIDATES;
    event(ag, &e);
}

static int add_local(WrtcIceAgent* ag, WrtcIceType type, const WrtcAddress* end, const WrtcAddress* rel,
                          int base, int relay, int server, uint64_t now)
{
    for (int i = 0; i < ag->n_locais; i++)
    {
        const Local* q = &ag->locais[i];
        if (wrtc_address_equal(&q->end, end) && (q->type == type || type == WRTC_ICE_SRFLX)) return -1;   /* redundante */
    }
    if (ag->n_locais == WRTC_ICE_MAX_LOCAIS) return -1;
    Local* l = &ag->locais[ag->n_locais];
    memset(l, 0, sizeof *l);
    l->type = type;
    l->end = *end;
    if (rel) l->rel = *rel;
    l->base = base;
    l->relay = relay;
    l->priority = wrtc_ice_priority(type, (uint16_t)(65535 - base), 1);
    foundation_str(l->foundation_str, type, &ag->bases[base], server);
    int i = ag->n_locais++;
    WrtcIceEvent e;
    memset(&e, 0, sizeof e);
    e.type = WRTC_ICE_EV_CANDIDATE;
    e.idx = i;
    event(ag, &e);
    pair_local(ag, i, now);
    return i;
}

/* ================================================================== API: criacao e coleta */

static WrtcCounter g_alive = WRTC_COUNTER("WrtcIceAgent");

WrtcIceAgent* wrtc_ice_create(const WrtcIceConfig* cfg)
{
    WrtcIceAgent* ag = (WrtcIceAgent*)wrtc_alloc_zero(sizeof(*ag));
    if (!ag) return NULL;
    if (cfg) ag->cfg = *cfg;
    if (!ag->cfg.consent_ms) ag->cfg.consent_ms = 5000;
    if (!ag->cfg.disconnected_ms) ag->cfg.disconnected_ms = 10000;
    if (!ag->cfg.failure_ms) ag->cfg.failure_ms = 30000;
    if (!ag->cfg.wait_nomination_ms) ag->cfg.wait_nomination_ms = 500;
    if (!ag->cfg.wait_candidates_ms) ag->cfg.wait_candidates_ms = 30000;
    ag->controlando = ag->cfg.controlando ? 1 : 0;
    ag->tiebreaker = ag->cfg.tiebreaker;
    while (!ag->tiebreaker) wrtc_random(&ag->tiebreaker, sizeof ag->tiebreaker);
    credential(ag->ufrag, 8);
    credential(ag->pwd, 24);
    ag->selected = -1;
    ag->state = WRTC_ICE_NEW;
    wrtc_counter_add(&g_alive);
    return ag;
}

void wrtc_ice_destroy(WrtcIceAgent* ag)
{
    if (!ag) return;
    for (int i = 0; i < ag->n_relays; i++) wrtc_turn_destroy(ag->relays[i].c);
    memset(ag->pwd, 0, sizeof ag->pwd);
    memset(ag->rpwd, 0, sizeof ag->rpwd);
    wrtc_free(ag);
    wrtc_counter_remove(&g_alive);
}

int wrtc_ice_add_base(WrtcIceAgent* ag, const WrtcAddress* local)
{
    if (!ag || !local || (local->family != 4 && local->family != 6)) return WRTC_ERROR_ARGUMENT;
    if (ag->gathered) return WRTC_ERROR_STATE;
    if (ag->n_bases == WRTC_ICE_MAX_BASES) return WRTC_ERROR_SUPPORT;
    ag->bases[ag->n_bases] = *local;
    return ag->n_bases++;
}

int wrtc_ice_server_stun(WrtcIceAgent* ag, const WrtcAddress* server)
{
    if (!ag || !server) return WRTC_ERROR_ARGUMENT;
    if (ag->gathered) return WRTC_ERROR_STATE;
    if (ag->n_stun == WRTC_ICE_MAX_STUN) return WRTC_ERROR_SUPPORT;
    ag->stun[ag->n_stun] = *server;
    return ag->n_stun++;
}

int wrtc_ice_server_turn(WrtcIceAgent* ag, const WrtcAddress* server, const char* user, const char* password)
{
    if (!ag || !server || !user || !password) return WRTC_ERROR_ARGUMENT;
    if (ag->gathered) return WRTC_ERROR_STATE;
    if (ag->n_turn == WRTC_ICE_MAX_TURN) return WRTC_ERROR_SUPPORT;
    if (strlen(user) >= sizeof ag->turn[0].user || strlen(password) >= sizeof ag->turn[0].password) return WRTC_ERROR_SUPPORT;
    TurnCfg* t = &ag->turn[ag->n_turn];
    t->end = *server;
    strcpy(t->user, user);
    strcpy(t->password, password);
    return ag->n_turn++;
}

int wrtc_ice_gather(WrtcIceAgent* ag, uint64_t now)
{
    if (!ag) return WRTC_ERROR_ARGUMENT;
    if (ag->gathered || ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;
    if (!ag->n_bases) return WRTC_ERROR_STATE;
    ag->gathered = 1;
    if (!ag->cfg.so_relay)
    {
        for (int b = 0; b < ag->n_bases; b++)
            add_local(ag, WRTC_ICE_HOST, &ag->bases[b], NULL, b, -1, -1, now);
    }
    for (int b = 0; b < ag->n_bases; b++)
    {
        for (int s = 0; !ag->cfg.so_relay && s < ag->n_stun; s++)
        {
            if (ag->stun[s].family != ag->bases[b].family) continue;
            Collect* c = &ag->gatherings[ag->n_gatherings++];
            c->base = b;
            c->server = s;
            c->activated = 1;
            wrtc_stun_transaction_init(&c->t, now, 500, RC);
            if (wrtc_stun_transaction_step(&c->t, now) == WRTC_STUN_DO_SEND) enqueue(ag, Q_COLLECT, ag->n_gatherings - 1);
        }
        for (int s = 0; s < ag->n_turn; s++)
        {
            if (ag->turn[s].end.family != ag->bases[b].family) continue;
            Relay* r = &ag->relays[ag->n_relays];
            memset(r, 0, sizeof *r);
            r->base = b;
            r->server = s;
            r->c = wrtc_turn_create(&ag->turn[s].end, ag->turn[s].user, ag->turn[s].password);
            if (!r->c || wrtc_turn_alloc(r->c, now) != WRTC_OK) r->done = 1;
            ag->n_relays++;
        }
    }
    end_gathering(ag);
    return WRTC_OK;
}

int wrtc_ice_gathering_done(const WrtcIceAgent* ag) { return ag && ag->gathering_end_notified; }
int wrtc_ice_n_locais(const WrtcIceAgent* ag) { return ag ? ag->n_locais : 0; }

int wrtc_ice_local_candidate(const WrtcIceAgent* ag, int i, WrtcSdpCandidate* c)
{
    if (!ag || !c || i < 0 || i >= ag->n_locais) return WRTC_ERROR_ARGUMENT;
    const Local* l = &ag->locais[i];
    memset(c, 0, sizeof *c);
    strcpy(c->foundation, l->foundation_str);
    c->component = 1;
    strcpy(c->transport, "udp");
    c->priority = l->priority;
    wrtc_address_ip_text(&l->end, c->address, sizeof c->address);
    c->port = l->end.port;
    strcpy(c->type, wrtc_ice_type_text(l->type));
    if (l->type != WRTC_ICE_HOST && l->rel.family)
    {
        wrtc_address_ip_text(&l->rel, c->raddr, sizeof c->raddr);
        c->rport = l->rel.port;
    }
    c->generation = -1;
    return WRTC_OK;
}

/* ================================================================== credenciais e remotos */

const char* wrtc_ice_ufrag(const WrtcIceAgent* ag) { return ag ? ag->ufrag : ""; }
const char* wrtc_ice_pwd(const WrtcIceAgent* ag) { return ag ? ag->pwd : ""; }

int wrtc_ice_role(WrtcIceAgent* ag, int controlando)
{
    if (!ag) return WRTC_ERROR_ARGUMENT;
    /* as prioridades dos pares dependem do papel: so antes de haver o outro lado */
    if (ag->has_remote || ag->n_remotes || ag->n_pairs) return WRTC_ERROR_STATE;
    ag->controlando = controlando ? 1 : 0;
    ag->cfg.controlando = ag->controlando;
    return WRTC_OK;
}

int wrtc_ice_remote_credentials(WrtcIceAgent* ag, const char* ufrag, const char* pwd, uint64_t now)
{
    if (!ag || !ufrag || !pwd) return WRTC_ERROR_ARGUMENT;
    size_t nu = strlen(ufrag), np = strlen(pwd);
    if (nu < 4 || np < 22) return WRTC_ERROR_FORMAT;              /* RFC 8839 5.4 */
    if (nu > UFRAG_MAX || np > PWD_MAX) return WRTC_ERROR_SUPPORT;
    if (ag->has_remote) return WRTC_ERROR_STATE;                 /* trocar credenciais = reinicio */
    if (ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;
    memcpy(ag->rufrag, ufrag, nu + 1);
    memcpy(ag->rpwd, pwd, np + 1);
    ag->has_remote = 1;
    ag->ult_news = now;
    if (ag->state == WRTC_ICE_NEW || ag->state == WRTC_ICE_FAILED) change_state(ag, WRTC_ICE_CHECKING);
    return WRTC_OK;
}

void wrtc_ice_count_ignored(WrtcIceAgent* ag, int n)
{
    if (ag && n > 0) ag->ct.remotes_ignored += n;
}

int wrtc_ice_add_remote(WrtcIceAgent* ag, const WrtcSdpCandidate* c, uint64_t now)
{
    WrtcIceType type;
    WrtcAddress e;
    if (!ag || !c) return WRTC_ERROR_ARGUMENT;
    if (ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;
    if (c->component != 1 || (strcmp(c->transport, "udp") != 0 && strcmp(c->transport, "UDP") != 0))
    {
        ag->ct.remotes_ignored++;
        return WRTC_ERROR_SUPPORT;
    }
    if (!type_de_text(c->type, &type)) return WRTC_ERROR_FORMAT;
    size_t n = strlen(c->address);
    if (n > 6 && strcmp(c->address + n - 6, ".local") == 0) { ag->ct.mdns_ignored++; return WRTC_OK; }
    if (wrtc_address_from_text(&e, c->address, c->port) != WRTC_OK || !e.port) return WRTC_ERROR_FORMAT;
    int i = find_remote(ag, &e);
    if (i >= 0)
    {
        /* prflx aprendido antes e agora sinalizado: vale o sinalizado (RFC 8838 11.4) */
        if (ag->remotes[i].type == WRTC_ICE_PRFLX)
        {
            ag->remotes[i].type = type;
            ag->remotes[i].priority = c->priority;
            snprintf(ag->remotes[i].foundation_str, sizeof ag->remotes[i].foundation_str, "%s", c->foundation);
            for (int k = 0; k < ag->n_pairs; k++)
                if (ag->pairs[k].remote == i) ag->pairs[k].priority = priority_par(ag, &ag->pairs[k]);
        }
        return WRTC_OK;
    }
    if (ag->n_remotes == WRTC_ICE_MAX_REMOTES) { ag->ct.remotes_ignored++; return WRTC_ERROR_SUPPORT; }
    Remote* r = &ag->remotes[ag->n_remotes];
    r->type = type;
    r->end = e;
    r->priority = c->priority;
    snprintf(r->foundation_str, sizeof r->foundation_str, "%s", c->foundation);
    ag->ult_news = now;
    pair_remote(ag, ag->n_remotes++, now);
    return WRTC_OK;
}

void wrtc_ice_end_of_remote_candidates(WrtcIceAgent* ag) { if (ag) ag->end_of_remotes = 1; }

/* ================================================================== verificacoes */

static uint32_t rto_ms(const WrtcIceAgent* ag)
{
    uint32_t n = 0;
    for (int i = 0; i < ag->n_pairs; i++)
        if (ag->pairs[i].state == P_WAITING || ag->pairs[i].state == P_PROGRESS) n++;
    uint32_t rto = WRTC_ICE_TA_MS * n;
    return rto > 500 ? rto : 500;
}

static void init_transaction(WrtcIceAgent* ag, int i, int nominate, uint64_t now)
{
    Par* p = &ag->pairs[i];
    p->nominating = nominate;
    p->em_transaction = 1;
    p->role = ag->controlando;
    if (p->state != P_SUCCESS) p->state = P_PROGRESS;
    wrtc_stun_transaction_init(&p->t, now, rto_ms(ag), RC);
    if (wrtc_stun_transaction_step(&p->t, now) == WRTC_STUN_DO_SEND) enqueue(ag, Q_PAR, i);
    if (nominate) ag->ct.nominations++;
}

static void shutdown_transaction(Par* p)
{
    if (p->em_transaction) wrtc_stun_transaction_end(&p->t);
    p->em_transaction = 0;
    p->nominating = 0;
}

static void failure_par(WrtcIceAgent* ag, Par* p)
{
    shutdown_transaction(p);
    p->has_old = 0;
    p->state = P_FAILED;
    ag->ct.pairs_failed++;
}

static int eligible(const WrtcIceAgent* ag, const Par* p)
{
    const Local* l = &ag->locais[p->local];
    if (l->type != WRTC_ICE_RELAY) return 1;
    return wrtc_turn_has_permission(ag->relays[l->relay].c, &ag->remotes[p->remote].end);
}

/* Proxima verificacao no ritmo Ta (RFC 8445 6.1.4.2): disparadas primeiro, depois a Waiting
 * de maior prioridade, depois a Frozen de maior prioridade. */
static int choose(WrtcIceAgent* ag, int so_triggered)
{
    for (int k = 0; k < ag->n_trigger; k++)
    {
        int i = ag->trigger_queue[k];
        Par* p = &ag->pairs[i];
        if (p->state != P_WAITING || p->em_transaction)
        {
            memmove(&ag->trigger_queue[k], &ag->trigger_queue[k + 1], (size_t)(ag->n_trigger - k - 1) * sizeof(int));
            ag->n_trigger--;
            k--;
            continue;
        }
        if (!eligible(ag, p)) continue;
        memmove(&ag->trigger_queue[k], &ag->trigger_queue[k + 1], (size_t)(ag->n_trigger - k - 1) * sizeof(int));
        ag->n_trigger--;
        return i;
    }
    if (so_triggered) return -1;
    int best = -1;
    for (int state = P_WAITING; state >= P_FROZEN && best < 0; state--)
        for (int i = 0; i < ag->n_pairs; i++)
        {
            const Par* p = &ag->pairs[i];
            if ((int)p->state != state || p->em_transaction || !eligible(ag, p)) continue;
            if (best < 0 || p->priority > ag->pairs[best].priority) best = i;
        }
    if (best >= 0) ag->pairs[best].state = P_WAITING;
    return best;
}

static void unfreeze(WrtcIceAgent* ag, const Par* base)
{
    for (int i = 0; i < ag->n_pairs; i++)
    {
        Par* q = &ag->pairs[i];
        if (q->state == P_FROZEN && same_foundation(ag, q, base)) q->state = P_WAITING;
    }
}

static void switch_role(WrtcIceAgent* ag, int controlando)
{
    if (ag->controlando == controlando) return;
    ag->controlando = controlando;
    if (ag->restarting) ag->redetermined = 1;
    for (int i = 0; i < ag->n_pairs; i++) ag->pairs[i].priority = priority_par(ag, &ag->pairs[i]);
    ag->ct.swaps_de_role++;
    WrtcIceEvent e;
    memset(&e, 0, sizeof e);
    e.type = WRTC_ICE_EV_ROLE;
    e.controlando = controlando;
    event(ag, &e);
}

static uint64_t interval_consent(const WrtcIceAgent* ag)
{
    uint64_t base = (uint64_t)ag->cfg.consent_ms * MS;
    return base * (800 + wrtc_random_u32() % 401) / 1000;            /* 0,8 a 1,2 (RFC 7675 5.1) */
}

static void select_pair(WrtcIceAgent* ag, int i, uint64_t now)
{
    Par* p = &ag->pairs[i];
    p->nominated = 1;
    /* mais de um nomeado: fica o de maior prioridade (RFC 8445 8.1.1), a nao ser que o atual
     * tenha perdido o consentimento -- ai a nomeacao nova (mudanca de rede) assume */
    if (ag->selected >= 0 && ag->selected != i && ag->pairs[ag->selected].priority > p->priority &&
        ag->state != WRTC_ICE_DISCONNECTED) return;
    int changed = ag->selected != i;
    ag->selected = i;
    ag->completed = 1;
    ag->restarting = 0;
    ag->previous.active = 0;
    if (ag->consent_active) wrtc_stun_transaction_end(&ag->consent);
    ag->consent_active = 0;          /* a transacao do caminho anterior nao vale no novo */
    /* lista concluida: as outras verificacoes em curso param (RFC 8445 8.1.2) */
    for (int k = 0; k < ag->n_pairs; k++)
    {
        Par* q = &ag->pairs[k];
        if (k == i || !q->em_transaction) continue;
        shutdown_transaction(q);
        if (q->state == P_PROGRESS) q->state = P_WAITING;
    }
    ag->n_trigger = 0;
    ag->ult_consent_ok = now;
    ag->next_consent = now + interval_consent(ag);
    const Local* l = &ag->locais[p->local];
    if (l->type == WRTC_ICE_RELAY) wrtc_turn_channel(ag->relays[l->relay].c, &ag->remotes[p->remote].end, now);
    if (changed)
    {
        WrtcIceEvent e;
        memset(&e, 0, sizeof e);
        e.type = WRTC_ICE_EV_SELECTED;
        e.idx = i;
        event(ag, &e);
    }
    change_state(ag, WRTC_ICE_CONNECTED);
}

/* Quem controla nomeia o melhor par valido, depois de dar uma chance aos melhores ainda em verificacao. */
static void maybe_nominate(WrtcIceAgent* ag, uint64_t now)
{
    if (!ag->controlando || ag->completed || !ag->has_remote) return;
    int best = -1;
    for (int i = 0; i < ag->n_pairs; i++)
    {
        const Par* p = &ag->pairs[i];
        if (p->nominating) return;
        if (p->state == P_SUCCESS && (best < 0 || p->priority > ag->pairs[best].priority)) best = i;
    }
    if (best < 0) return;
    if (now < ag->first_valid + (uint64_t)ag->cfg.wait_nomination_ms * MS)
        for (int i = 0; i < ag->n_pairs; i++)
        {
            const Par* p = &ag->pairs[i];
            if (p->priority > ag->pairs[best].priority &&
                (p->state == P_FROZEN || p->state == P_WAITING || p->state == P_PROGRESS)) return;
        }
    init_transaction(ag, best, 1, now);
}

/* ================================================================== montagem de mensagens */

static int build_check(const WrtcIceAgent* ag, const Par* p, const uint8_t tid[12], int controlando, int nominate,
                             uint8_t* buf, size_t cap)
{
    WrtcStunWriter w;
    char user[UFRAG_MAX * 2 + 2];
    snprintf(user, sizeof user, "%s:%s", ag->rufrag, ag->ufrag);
    const Local* l = &ag->locais[p->local];
    wrtc_stun_begin(&w, buf, cap, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, tid);
    wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, user);
    /* PRIORITY: a que o candidato teria como prflx (RFC 8445 7.1.1) */
    wrtc_stun_put_u32(&w, WRTC_STUN_A_PRIORITY, wrtc_ice_priority(WRTC_ICE_PRFLX, (uint16_t)((l->priority >> 8) & 0xFFFF), 1));
    if (controlando)
    {
        wrtc_stun_put_u64(&w, WRTC_STUN_A_ICE_CONTROLLING, ag->tiebreaker);
        if (nominate) wrtc_stun_put_empty(&w, WRTC_STUN_A_USE_CANDIDATE);
    }
    else wrtc_stun_put_u64(&w, WRTC_STUN_A_ICE_CONTROLLED, ag->tiebreaker);
    return wrtc_stun_close(&w, ag->rpwd, strlen(ag->rpwd), 1);
}

/* Datagrama de/para um par: direto pela base, ou envelopado pelo cliente TURN. */
static int leave(WrtcIceAgent* ag, int base, int relay, const WrtcAddress* destination, const uint8_t* msg, int n,
               int* b_out, WrtcAddress* d_out, uint8_t* buf, size_t cap)
{
    if (n <= 0) return n;
    if (relay >= 0)
    {
        Relay* r = &ag->relays[relay];
        int m = wrtc_turn_send(r->c, destination, msg, (size_t)n, buf, cap);
        if (m <= 0) return m;
        *b_out = r->base;
        *d_out = *wrtc_turn_server(r->c);
        return m;
    }
    if ((size_t)n > cap) return WRTC_ERROR_SHORT;
    if (msg != buf) memcpy(buf, msg, (size_t)n);
    *b_out = base;
    *d_out = *destination;
    return n;
}

int wrtc_ice_next_send(WrtcIceAgent* ag, int* base, WrtcAddress* destination, uint8_t* buf, size_t cap)
{
    uint8_t tmp[MSG_MAX];
    if (!ag || !base || !destination || !buf) return WRTC_ERROR_ARGUMENT;

    while (ag->resp_n)
    {
        Resp* r = &ag->resp[ag->resp_ini];
        ag->resp_ini = (ag->resp_ini + 1) % MAX_RESP;
        ag->resp_n--;
        int n = leave(ag, r->base, r->relay, &r->destination, r->d, r->n, base, destination, buf, cap);
        if (n > 0) return n;
    }
    for (int i = 0; i < ag->n_relays; i++)
    {
        Relay* r = &ag->relays[i];
        if (!r->c) continue;
        int n = wrtc_turn_next_send(r->c, buf, cap);
        if (n > 0)
        {
            *base = r->base;
            *destination = *wrtc_turn_server(r->c);
            return n;
        }
    }
    while (ag->queue_n)
    {
        Item it = ag->queue[ag->queue_ini];
        ag->queue_ini = (ag->queue_ini + 1) % MAX_QUEUE;
        ag->queue_n--;
        if (it.type == Q_COLLECT)
        {
            Collect* c = &ag->gatherings[it.idx];
            if (!c->activated) continue;
            WrtcStunWriter w;
            wrtc_stun_begin(&w, tmp, sizeof tmp, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, c->t.tid);
            int n = wrtc_stun_close(&w, NULL, 0, 1);
            return leave(ag, c->base, -1, &ag->stun[c->server], tmp, n, base, destination, buf, cap);
        }
        if (it.type == Q_CONSENT && ag->previous.active && ag->selected < 0)
        {
            if (!ag->consent_active) continue;
            WrtcStunWriter w;
            char user[UFRAG_MAX * 2 + 2];
            snprintf(user, sizeof user, "%s:%s", ag->previous.rufrag, ag->previous.ufrag);
            wrtc_stun_begin(&w, tmp, sizeof tmp, WRTC_STUN_BINDING, WRTC_STUN_REQUEST, ag->consent.tid);
            wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, user);
            wrtc_stun_put_u32(&w, WRTC_STUN_A_PRIORITY, ag->previous.priority);
            wrtc_stun_put_u64(&w, ag->previous.controlando ? WRTC_STUN_A_ICE_CONTROLLING : WRTC_STUN_A_ICE_CONTROLLED, ag->tiebreaker);
            int n = wrtc_stun_close(&w, ag->previous.rpwd, strlen(ag->previous.rpwd), 1);
            int m = leave(ag, ag->previous.base, ag->previous.relay, &ag->previous.destination,
                        tmp, n, base, destination, buf, cap);
            if (m <= 0) continue;
            ag->ct.consents_sent++;
            return m;
        }
        int pi = it.type == Q_CONSENT ? ag->selected : it.idx;
        if (pi < 0 || pi >= ag->n_pairs || !ag->has_remote) continue;
        Par* p = &ag->pairs[pi];
        const uint8_t* tid;
        int nominate = 0, role = ag->controlando;
        if (it.type == Q_CONSENT)
        {
            if (!ag->consent_active) continue;
            tid = ag->consent.tid;
        }
        else
        {
            if (!p->em_transaction) continue;
            tid = p->t.tid;
            nominate = p->nominating;
            role = p->role;
        }
        int n = build_check(ag, p, tid, role, nominate, tmp, sizeof tmp);
        const Local* l = &ag->locais[p->local];
        int m = leave(ag, l->base, l->type == WRTC_ICE_RELAY ? l->relay : -1, &ag->remotes[p->remote].end, tmp, n, base, destination, buf, cap);
        if (m <= 0) continue;                                  /* sem permissao ainda: a retransmissao leva */
        if (it.type == Q_CONSENT) ag->ct.consents_sent++;
        else ag->ct.checks_sent++;
        return m;
    }
    return 0;
}

/* ================================================================== recepcao */

static void respond(WrtcIceAgent* ag, int base, int relay, const WrtcAddress* origin, const WrtcStunMsg* m,
                     int code, const char* reason, const uint16_t* unknown, int n_desc)
{
    Resp* r = new_response(ag, base, relay, origin);
    if (!r) return;
    WrtcStunWriter w;
    wrtc_stun_begin(&w, r->d, sizeof r->d, WRTC_STUN_BINDING, code ? WRTC_STUN_ERROR : WRTC_STUN_SUCCESS, m->tid);
    if (code)
    {
        wrtc_stun_put_error(&w, code, reason);
        if (n_desc)
        {
            uint8_t v[8];
            for (int i = 0; i < n_desc && i < 4; i++) wrtc_put_be16(v + 2 * i, unknown[i]);
            wrtc_stun_put(&w, WRTC_STUN_A_UNKNOWN_ATTRIBUTES, v, (size_t)(n_desc < 4 ? n_desc : 4) * 2);
        }
    }
    else wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_MAPPED_ADDRESS, origin);
    /* 400 e 401 sao a quem nao provou a senha: sem integridade (RFC 8489 9.1.3) */
    int with_mi = code != 400 && code != 401;
    r->n = wrtc_stun_close(&w, with_mi ? ag->pwd : NULL, strlen(ag->pwd), 1);
    if (r->n > 0) ag->resp_n++;
}

static int request(WrtcIceAgent* ag, int base, int relay, const WrtcAddress* origin, const WrtcStunMsg* m, uint64_t now)
{
    static const uint16_t known[] = { WRTC_STUN_A_USERNAME, WRTC_STUN_A_MESSAGE_INTEGRITY, WRTC_STUN_A_PRIORITY,
                                           WRTC_STUN_A_USE_CANDIDATE };
    uint16_t nu = 0, desc[4];
    ag->ct.checks_received++;
    if (ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;

    const uint8_t* u = wrtc_stun_value(m, WRTC_STUN_A_USERNAME, &nu);
    if (!u || m->pos_integrity < 0) { ag->ct.refusals_400++; respond(ag, base, relay, origin, m, 400, "Bad Request", NULL, 0); return WRTC_OK; }
    /* A geracao anterior so pode renovar o consentimento da rota que ja foi validada.
     * Nao cria pares nem altera os papeis ou credenciais da nova geracao. */
    if (ag->previous.active && now < ag->ult_consent_ok + (uint64_t)ag->cfg.failure_ms * MS &&
        base == ag->previous.base && relay == ag->previous.relay &&
        wrtc_address_equal(origin, &ag->previous.destination))
    {
        char user[UFRAG_MAX * 2 + 2];
        snprintf(user, sizeof user, "%s:%s", ag->previous.ufrag, ag->previous.rufrag);
        if (nu == strlen(user) && !memcmp(u, user, nu) &&
            wrtc_stun_check_integrity(m, ag->previous.pwd, strlen(ag->previous.pwd)) == WRTC_OK)
        {
            Resp* r = new_response(ag, base, relay, origin);
            if (r)
            {
                WrtcStunWriter w;
                wrtc_stun_begin(&w, r->d, sizeof r->d, WRTC_STUN_BINDING, WRTC_STUN_SUCCESS, m->tid);
                wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_MAPPED_ADDRESS, origin);
                r->n = wrtc_stun_close(&w, ag->previous.pwd, strlen(ag->previous.pwd), 1);
                if (r->n > 0) ag->resp_n++;
            }
            return WRTC_OK;
        }
    }
    size_t lu = strlen(ag->ufrag);
    if (nu <= lu || memcmp(u, ag->ufrag, lu) != 0 || u[lu] != ':' ||
        wrtc_stun_check_integrity(m, ag->pwd, strlen(ag->pwd)) != WRTC_OK)
    {
        ag->ct.refusals_401++;
        respond(ag, base, relay, origin, m, 401, "Unauthenticated", NULL, 0);
        return WRTC_OK;
    }
    int nd = wrtc_stun_unknown(m, known, (int)(sizeof known / sizeof known[0]), desc, 4);
    if (nd > 0) { ag->ct.refusals_420++; respond(ag, base, relay, origin, m, 420, "Unknown Attribute", desc, nd); return WRTC_OK; }

    /* conflito de papel (RFC 8445 7.3.1.1). Num reinicio em andamento, o mesmo papel do outro
     * lado e uma redeterminacao iniciada por ele, e o agente "MUST accept if the peer initiates a
     * redetermination of the roles" (RFC 8445 6.1.1): troca sem 487. O libwebrtc faz isso no
     * reinicio (quem responde fica controlado); pelo desempate, o 487 so resolvia quando o outro
     * lado repetia a verificacao, ~1,8 s depois (medido com o Chrome 156, etapa 4.9). */
    uint64_t tb = 0;
    /* So a PRIMEIRA redeterminacao do reinicio e aceita sem desempate (A3, pendencia 4.4): com os
     * dois lados nossos reiniciando e mudando de papel ao mesmo tempo, cada um aceitava o do outro
     * a cada verificacao e os dois trocavam juntos, de novo e de novo, ate o prazo. Depois da
     * primeira troca vale o desempate do RFC 8445 7.3.1.1, que sempre converge. */
    int accepts = ag->restarting && !ag->completed && !ag->redetermined;
    if (ag->controlando && wrtc_stun_u64(m, WRTC_STUN_A_ICE_CONTROLLING, &tb) == WRTC_OK)
    {
        if (ag->tiebreaker >= tb && !accepts)
        {
            ag->ct.conflicts_487_sent++;
            respond(ag, base, relay, origin, m, 487, "Role Conflict", NULL, 0);
            return WRTC_OK;
        }
        switch_role(ag, 0);
    }
    else if (!ag->controlando && wrtc_stun_u64(m, WRTC_STUN_A_ICE_CONTROLLED, &tb) == WRTC_OK)
    {
        if (ag->tiebreaker >= tb || accepts) switch_role(ag, 1);
        else
        {
            ag->ct.conflicts_487_sent++;
            respond(ag, base, relay, origin, m, 487, "Role Conflict", NULL, 0);
            return WRTC_OK;
        }
    }
    respond(ag, base, relay, origin, m, 0, NULL, NULL, 0);

    int l = relay >= 0 ? local_relay(ag, relay) : local_host(ag, base);
    if (l < 0) return WRTC_OK;
    int r = find_remote(ag, origin);
    if (r < 0)
    {
        /* prflx remoto (RFC 8445 7.3.1.3): prioridade da verificacao, fundacao propria */
        uint32_t prio = 0;
        if (ag->n_remotes == WRTC_ICE_MAX_REMOTES || wrtc_stun_u32(m, WRTC_STUN_A_PRIORITY, &prio) != WRTC_OK) return WRTC_OK;
        Remote* rc = &ag->remotes[ag->n_remotes];
        rc->type = WRTC_ICE_PRFLX;
        rc->end = *origin;
        rc->priority = prio;
        snprintf(rc->foundation_str, sizeof rc->foundation_str, "prflx%u", ++ag->seq_prflx);
        r = ag->n_remotes++;
        ag->ct.prflx_remotes++;
        ag->ult_news = now;
    }
    int i = create_par(ag, l, r, now);
    if (i < 0) return WRTC_OK;
    Par* p = &ag->pairs[i];
    int use = !ag->controlando && wrtc_stun_has(m, WRTC_STUN_A_USE_CANDIDATE);
    if (use) p->requested_nomination = 1;
    if (p->state == P_SUCCESS)
    {
        if (use) select_pair(ag, i, now);                       /* RFC 8445 7.3.1.5 */
    }
    else if (!ag->completed || use)
    {
        /* verificacao disparada (7.3.1.4). Em andamento: a transacao atual para de retransmitir
         * (a resposta dela ainda vale) e sai uma nova no proximo Ta -- o caminho de la para ca
         * acabou de funcionar, entao vale testar o de volta agora, sem esperar o atraso crescente */
        if (p->state == P_PROGRESS && p->em_transaction)
        {
            memcpy(p->tid_old, p->t.tid, 12);
            p->role_old = p->role;
            p->has_old = 1;
            shutdown_transaction(p);
        }
        p->state = P_WAITING;
        fire(ag, i);
    }
    return WRTC_OK;
}

static void add_srflx(WrtcIceAgent* ag, int base, const WrtcAddress* mapped, int server, uint64_t now)
{
    if (wrtc_address_equal(mapped, &ag->bases[base])) return;          /* sem NAT: seria igual ao host */
    add_local(ag, WRTC_ICE_SRFLX, mapped, &ag->bases[base], base, -1, server, now);
}

static int response(WrtcIceAgent* ag, int base, int relay, const WrtcAddress* origin, const WrtcStunMsg* m, uint64_t now)
{
    /* coleta srflx */
    for (int i = 0; i < ag->n_gatherings; i++)
    {
        Collect* c = &ag->gatherings[i];
        if (!c->activated || memcmp(c->t.tid, m->tid, 12) != 0) continue;
        if (relay >= 0 || c->base != base || !wrtc_address_equal(origin, &ag->stun[c->server])) return WRTC_ERROR;
        WrtcAddress mapped;
        if (m->cls == WRTC_STUN_SUCCESS)
        {
            if (wrtc_stun_address(m, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &mapped) != WRTC_OK &&
                wrtc_stun_address(m, WRTC_STUN_A_MAPPED_ADDRESS, &mapped) != WRTC_OK) return WRTC_ERROR_FORMAT;
            add_srflx(ag, base, &mapped, c->server, now);
        }
        c->activated = 0;
        wrtc_stun_transaction_end(&c->t);
        end_gathering(ag);
        return WRTC_OK;
    }

    /* consentimento */
    if (ag->consent_active && (ag->selected >= 0 || ag->previous.active) && memcmp(ag->consent.tid, m->tid, 12) == 0)
    {
        if (now >= ag->ult_consent_ok + (uint64_t)ag->cfg.failure_ms * MS) return WRTC_ERROR_STATE;
        int stale = ag->selected < 0;
        const Par* p = stale ? NULL : &ag->pairs[ag->selected];
        const Local* l = p ? &ag->locais[p->local] : NULL;
        const char* password = stale ? ag->previous.rpwd : ag->rpwd;
        const WrtcAddress* destination = stale ? &ag->previous.destination : &ag->remotes[p->remote].end;
        int b = stale ? ag->previous.base : l->base;
        int rel = stale ? ag->previous.relay : (l->type == WRTC_ICE_RELAY ? l->relay : -1);
        if (base != b || relay != rel || !wrtc_address_equal(origin, destination)) return WRTC_ERROR;
        if (wrtc_stun_check_integrity(m, password, strlen(password)) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        if (m->cls != WRTC_STUN_SUCCESS)
        {
            ag->ct.respostas_error++;
            ag->consent_active = 0;
            wrtc_stun_transaction_end(&ag->consent);
            return WRTC_OK;
        }
        ag->consent_active = 0;
        wrtc_stun_transaction_end(&ag->consent);
        ag->ult_consent_ok = now;
        ag->ct.consents_ok++;
        if (ag->state == WRTC_ICE_DISCONNECTED) change_state(ag, WRTC_ICE_CONNECTED);
        return WRTC_OK;
    }

    /* verificacoes */
    for (int i = 0; i < ag->n_pairs; i++)
    {
        Par* p = &ag->pairs[i];
        int current = p->em_transaction && memcmp(p->t.tid, m->tid, 12) == 0;
        int is_old = !current && p->has_old && memcmp(p->tid_old, m->tid, 12) == 0;
        if (!current && !is_old) continue;
        if (is_old && p->state == P_SUCCESS) { p->has_old = 0; return WRTC_OK; }   /* ja resolvido pela nova */
        if (m->cls == WRTC_STUN_ERROR)
        {
            int code = 0;
            ag->ct.respostas_error++;
            wrtc_stun_error(m, &code, NULL, 0);
            if (code == 487)
            {
                /* o outro lado ganhou o desempate: vai para o papel oposto ao que o pedido levava
                 * (7.2.5.1) -- se ja trocou por outra verificacao, nao desfaz -- e verifica de novo */
                ag->ct.conflicts_487_received++;
                int role_request = is_old ? p->role_old : p->role;
                p->has_old = 0;
                shutdown_transaction(p);
                switch_role(ag, !role_request);
                if (p->state != P_SUCCESS) p->state = P_WAITING;
                fire(ag, i);
                return WRTC_OK;
            }
            if (is_old) { p->has_old = 0; return WRTC_OK; }  /* a nova decide */
            failure_par(ag, p);
            return WRTC_OK;
        }
        if (wrtc_stun_check_integrity(m, ag->rpwd, strlen(ag->rpwd)) != WRTC_OK) return WRTC_ERROR_CRYPTO;
        const Local* l = &ag->locais[p->local];
        int relay_par = l->type == WRTC_ICE_RELAY ? l->relay : -1;
        /* simetria (7.2.5.2.1): a resposta vem de quem foi verificado e chega por onde saiu */
        if (!wrtc_address_equal(origin, &ag->remotes[p->remote].end) || relay != relay_par || (relay < 0 && l->base != base))
        {
            failure_par(ag, p);
            return WRTC_OK;
        }
        int was_nominating = current && p->nominating;
        shutdown_transaction(p);                                   /* a resposta da antiga tambem encerra a nova */
        p->has_old = 0;
        if (p->state == P_WAITING)                           /* tirar da fila de disparadas */
            for (int k = 0; k < ag->n_trigger; k++)
                if (ag->trigger_queue[k] == i)
                {
                    memmove(&ag->trigger_queue[k], &ag->trigger_queue[k + 1], (size_t)(ag->n_trigger - k - 1) * sizeof(int));
                    ag->n_trigger--;
                    break;
                }
        p->state = P_SUCCESS;
        ag->ct.respostas_ok++;
        if (!ag->first_valid) ag->first_valid = now;
        unfreeze(ag, p);
        if (was_nominating || (!ag->controlando && p->requested_nomination)) select_pair(ag, i, now);
        else if (ag->completed && i == ag->selected) ag->ult_consent_ok = now;
        maybe_nominate(ag, now);
        return WRTC_OK;
    }
    return WRTC_ERROR;                                           /* resposta que nao e de nada pendente */
}

static int process_stun(WrtcIceAgent* ag, int base, int relay, const WrtcAddress* origin, const uint8_t* d, size_t n, uint64_t now)
{
    WrtcStunMsg m;
    int r = wrtc_stun_read(&m, d, n);
    if (r != WRTC_OK) return r;
    if (m.metodo != WRTC_STUN_BINDING) return WRTC_ERROR;
    switch (m.cls)
    {
        case WRTC_STUN_REQUEST:    return request(ag, base, relay, origin, &m, now);
        case WRTC_STUN_INDICATION: return WRTC_OK;               /* keepalive */
        default:                  return response(ag, base, relay, origin, &m, now);
    }
}

static void failure_relay_par(WrtcIceAgent* ag, int relay, const WrtcAddress* par)
{
    for (int i = 0; i < ag->n_pairs; i++)
    {
        Par* p = &ag->pairs[i];
        const Local* l = &ag->locais[p->local];
        if (l->type == WRTC_ICE_RELAY && l->relay == relay && wrtc_address_same_ip(&ag->remotes[p->remote].end, par) &&
            p->state != P_SUCCESS && p->state != P_FAILED) failure_par(ag, p);
    }
}

int wrtc_ice_receive(WrtcIceAgent* ag, int base, const WrtcAddress* origin, const uint8_t* data, size_t n,
                    uint64_t now, WrtcIceEvent* ev)
{
    WrtcIceEvent local;
    if (!ev) ev = &local;
    memset(ev, 0, sizeof *ev);
    if (!ag || !origin || !data || base < 0 || base >= ag->n_bases) return WRTC_ERROR_ARGUMENT;

    /* do servidor TURN: o cliente TURN tira o envelope */
    for (int i = 0; i < ag->n_relays; i++)
    {
        Relay* r = &ag->relays[i];
        if (!r->c || r->base != base || !wrtc_address_equal(origin, wrtc_turn_server(r->c))) continue;
        WrtcTurnEvent te;
        int rc = wrtc_turn_receive(r->c, data, n, now, &te);
        if (rc != WRTC_OK) return rc;
        switch (te.type)
        {
            case WRTC_TURN_EV_DATA:
                if (wrtc_stun_looks_like(te.data, te.n)) return process_stun(ag, base, i, &te.par, te.data, te.n, now);
                if (ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;
                ev->type = WRTC_ICE_EV_DATA;
                ev->data = te.data;
                ev->n = te.n;
                ev->origin = te.par;
                return WRTC_OK;
            case WRTC_TURN_EV_ALLOCATED:
            {
                WrtcAddress rel, map, null;
                if (!r->done && wrtc_turn_relayed_address(r->c, &rel) == WRTC_OK)
                {
                    int has_map = wrtc_turn_mapped_address(r->c, &map) == WRTC_OK;
                    memset(&null, 0, sizeof null);
                    null.family = rel.family;
                    add_local(ag, WRTC_ICE_RELAY, &rel, ag->cfg.so_relay ? &null : (has_map ? &map : NULL), base, i, WRTC_ICE_MAX_STUN + r->server, now);
                    if (has_map && !ag->cfg.so_relay) add_srflx(ag, base, &map, WRTC_ICE_MAX_STUN + r->server, now);
                }
                r->done = 1;
                end_gathering(ag);
                return WRTC_OK;
            }
            case WRTC_TURN_EV_FAILURE:
                if (wrtc_turn_state(r->c) == WRTC_TURN_FAILED) { r->done = 1; end_gathering(ag); }
                else if (te.par.family) failure_relay_par(ag, i, &te.par);
                return WRTC_OK;
            default:
                return WRTC_OK;
        }
    }
    if (ag->cfg.so_relay) return WRTC_OK;                       /* so relay: descarta o que veio direto */
    if (wrtc_stun_looks_like(data, n)) return process_stun(ag, base, -1, origin, data, n, now);
    if (ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;
    ev->type = WRTC_ICE_EV_DATA;                               /* DTLS/RTP direto: segue para quem chamou */
    ev->data = data;
    ev->n = n;
    ev->origin = *origin;
    return WRTC_OK;
}

int wrtc_ice_next_event(WrtcIceAgent* ag, WrtcIceEvent* ev)
{
    if (!ag || !ev || !ag->ev_n) return 0;
    *ev = ag->events[ag->ev_ini];
    ag->ev_ini = (ag->ev_ini + 1) % MAX_EVENTS;
    ag->ev_n--;
    return 1;
}

/* ================================================================== tempo */

static int par_alive(const WrtcIceAgent* ag)
{
    for (int i = 0; i < ag->n_pairs; i++) if (ag->pairs[i].state != P_FAILED) return 1;
    return 0;
}

int wrtc_ice_tick(WrtcIceAgent* ag, uint64_t now)
{
    if (!ag) return WRTC_ERROR_ARGUMENT;

    for (int i = 0; i < ag->n_relays; i++)
    {
        Relay* r = &ag->relays[i];
        if (!r->c) continue;
        wrtc_turn_tick(r->c, now);
        if (!r->done && wrtc_turn_state(r->c) == WRTC_TURN_FAILED) { r->done = 1; end_gathering(ag); }
    }
    for (int i = 0; i < ag->n_gatherings; i++)
    {
        Collect* c = &ag->gatherings[i];
        if (!c->activated) continue;
        int a = wrtc_stun_transaction_step(&c->t, now);
        if (a == WRTC_STUN_DO_SEND) enqueue(ag, Q_COLLECT, i);
        else if (a == WRTC_STUN_EXHAUSTED) { c->activated = 0; end_gathering(ag); }
    }
    if (ag->state == WRTC_ICE_CLOSED || ag->state == WRTC_ICE_FAILED) return WRTC_OK;

    for (int i = 0; i < ag->n_pairs; i++)
    {
        Par* p = &ag->pairs[i];
        if (!p->em_transaction) continue;
        int a = wrtc_stun_transaction_step(&p->t, now);
        if (a == WRTC_STUN_DO_SEND)
        {
            enqueue(ag, Q_PAR, i);
            if (p->t.sent > 1) ag->ct.retransmissions++;
        }
        else if (a == WRTC_STUN_EXHAUSTED)
        {
            if (p->state == P_SUCCESS) shutdown_transaction(p);   /* nomeacao sem resposta: o par deixa de valer */
            failure_par(ag, p);
        }
    }

    /* depois de concluida, so as disparadas (nova nomeacao do controlador, mudanca de rede) */
    if (ag->has_remote && (!ag->completed || ag->n_trigger) && now >= ag->next_ta)
    {
        int i = choose(ag, ag->completed);
        if (i >= 0)
        {
            init_transaction(ag, i, 0, now);
            ag->next_ta = now + WRTC_ICE_TA_MS * MS;
        }
    }
    maybe_nominate(ag, now);

    /* consentimento (RFC 7675) */
    if (ag->selected >= 0 || ag->previous.active)
    {
        if (ag->consent_active)
        {
            int a = wrtc_stun_transaction_step(&ag->consent, now);
            if (a == WRTC_STUN_DO_SEND) enqueue(ag, Q_CONSENT, 0);
            else if (a == WRTC_STUN_EXHAUSTED) ag->consent_active = 0;
        }
        if (now >= ag->next_consent)
        {
            if (ag->consent_active) wrtc_stun_transaction_end(&ag->consent);
            wrtc_stun_transaction_init(&ag->consent, now, 500, RC);     /* id novo a cada vez (5.1) */
            ag->consent_active = 1;
            if (wrtc_stun_transaction_step(&ag->consent, now) == WRTC_STUN_DO_SEND) enqueue(ag, Q_CONSENT, 0);
            ag->next_consent = now + interval_consent(ag);
        }
        uint64_t silence = now - ag->ult_consent_ok;
        if (silence >= (uint64_t)ag->cfg.failure_ms * MS)
        {
            ag->consent_active = 0;
            if (ag->previous.active && ag->selected < 0)
            {
                ag->previous.active = 0;                       /* nao estende o prazo ao reiniciar */
                change_state(ag, WRTC_ICE_DISCONNECTED);         /* a nova geracao ainda pode conectar */
            }
            else change_state(ag, WRTC_ICE_FAILED);
            return WRTC_OK;
        }
        if (silence >= (uint64_t)ag->cfg.disconnected_ms * MS) change_state(ag, WRTC_ICE_DISCONNECTED);
        else if (ag->state == WRTC_ICE_DISCONNECTED) change_state(ag, WRTC_ICE_CONNECTED);
    }

    if (ag->restarting && now >= ag->restart_limit) { change_state(ag, WRTC_ICE_FAILED); return WRTC_OK; }

    /* Sem caminho (RFC 8838 8): todos os pares falharam e o outro lado avisou o fim dos
     * candidatos. Sem par nenhum (so candidatos mDNS, por exemplo) o fim nao basta: o caminho
     * ainda pode aparecer como prflx quando a verificacao do outro lado chegar. Ai, e tambem
     * quando o fim nunca vem, a espera e de espera_candidatos_ms sem novidade. */
    if (ag->state == WRTC_ICE_CHECKING && ag->selected < 0 && wrtc_ice_gathering_done(ag) && !par_alive(ag) &&
        ((ag->end_of_remotes && ag->n_pairs > 0) || now >= ag->ult_news + (uint64_t)ag->cfg.wait_candidates_ms * MS))
        change_state(ag, WRTC_ICE_FAILED);
    return WRTC_OK;
}

uint64_t wrtc_ice_deadline(const WrtcIceAgent* ag)
{
    uint64_t p = UINT64_MAX;
#define MIN_(x) do { uint64_t x_ = (x); if (x_ < p) p = x_; } while (0)
    if (!ag) return p;
    for (int i = 0; i < ag->n_relays; i++) if (ag->relays[i].c) MIN_(wrtc_turn_deadline(ag->relays[i].c));
    for (int i = 0; i < ag->n_gatherings; i++) if (ag->gatherings[i].activated) MIN_(wrtc_stun_transaction_deadline(&ag->gatherings[i].t));
    if (ag->state == WRTC_ICE_CLOSED || ag->state == WRTC_ICE_FAILED) return p;
    /* So entram prazos que fazem algo quando chegam; um prazo vencido que nao muda nada faria
     * o laco de quem chama girar sem parar. */
    int pending = 0, valid = 0, nominating = 0, triggered = 0;
    for (int i = 0; i < ag->n_pairs; i++)
    {
        const Par* q = &ag->pairs[i];
        if (q->em_transaction) MIN_(wrtc_stun_transaction_deadline(&q->t));
        if ((q->state == P_WAITING || q->state == P_FROZEN) && !q->em_transaction && eligible(ag, q)) pending = 1;
        if (q->state == P_SUCCESS) valid = 1;
        if (q->nominating) nominating = 1;
    }
    for (int k = 0; k < ag->n_trigger; k++)
    {
        const Par* q = &ag->pairs[ag->trigger_queue[k]];
        if (q->state == P_WAITING && !q->em_transaction && eligible(ag, q)) triggered = 1;
    }
    if (ag->has_remote && ((!ag->completed && pending) || triggered)) MIN_(ag->next_ta);
    if (ag->controlando && !ag->completed && valid && !nominating) MIN_(ag->first_valid + (uint64_t)ag->cfg.wait_nomination_ms * MS);
    if (ag->selected >= 0 || ag->previous.active)
    {
        if (ag->consent_active) MIN_(wrtc_stun_transaction_deadline(&ag->consent));
        MIN_(ag->next_consent);
        if (ag->state == WRTC_ICE_CONNECTED) MIN_(ag->ult_consent_ok + (uint64_t)ag->cfg.disconnected_ms * MS);
        MIN_(ag->ult_consent_ok + (uint64_t)ag->cfg.failure_ms * MS);
    }
    if (ag->restarting) MIN_(ag->restart_limit);
    if (ag->state == WRTC_ICE_CHECKING && ag->selected < 0 && wrtc_ice_gathering_done(ag) && !par_alive(ag))
        MIN_(ag->ult_news + (uint64_t)ag->cfg.wait_candidates_ms * MS);
#undef MIN_
    return p;
}

/* ================================================================== dados, reinicio, fim */

int wrtc_ice_send(WrtcIceAgent* ag, const void* data, size_t n, uint8_t* tmp, size_t cap, WrtcIceRoute* route)
{
    if (!ag || !data || !route) return WRTC_ERROR_ARGUMENT;
    if (ag->state == WRTC_ICE_FAILED || ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;
    int base, relay;
    WrtcAddress destination;
    if (ag->selected >= 0)
    {
        const Par* p = &ag->pairs[ag->selected];
        const Local* l = &ag->locais[p->local];
        base = l->base;
        relay = l->type == WRTC_ICE_RELAY ? l->relay : -1;
        destination = ag->remotes[p->remote].end;
    }
    else if (ag->previous.active)
    {
        base = ag->previous.base;
        relay = ag->previous.relay;
        destination = ag->previous.destination;
    }
    else return WRTC_ERROR_STATE;

    if (relay >= 0)
    {
        if (!tmp) return WRTC_ERROR_ARGUMENT;
        Relay* r = &ag->relays[relay];
        int m = wrtc_turn_send(r->c, &destination, data, n, tmp, cap);
        if (m <= 0) return m;
        route->base = r->base;
        route->destination = *wrtc_turn_server(r->c);
        route->data = tmp;
        route->n = (size_t)m;
        return WRTC_OK;
    }
    route->base = base;
    route->destination = destination;
    route->data = (const uint8_t*)data;
    route->n = n;
    return WRTC_OK;
}

int wrtc_ice_restart(WrtcIceAgent* ag, uint64_t now)
{
    if (!ag) return WRTC_ERROR_ARGUMENT;
    if (ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;
    if (ag->selected >= 0 && ag->state != WRTC_ICE_FAILED)
    {
        const Par* p = &ag->pairs[ag->selected];
        const Local* l = &ag->locais[p->local];
        ag->previous.active = 1;
        ag->previous.base = l->base;
        ag->previous.relay = l->type == WRTC_ICE_RELAY ? l->relay : -1;
        ag->previous.destination = ag->remotes[p->remote].end;
        wrtc_ice_selected_pair(ag, &ag->previous.info);
        ag->previous.controlando = ag->controlando;
        ag->previous.priority = wrtc_ice_priority(WRTC_ICE_PRFLX, (uint16_t)((l->priority >> 8) & 0xFFFF), 1);
        memcpy(ag->previous.ufrag, ag->ufrag, sizeof ag->ufrag);
        memcpy(ag->previous.pwd, ag->pwd, sizeof ag->pwd);
        memcpy(ag->previous.rufrag, ag->rufrag, sizeof ag->rufrag);
        memcpy(ag->previous.rpwd, ag->rpwd, sizeof ag->rpwd);
    }
    for (int i = 0; i < ag->n_pairs; i++) shutdown_transaction(&ag->pairs[i]);
    if (!ag->previous.active && ag->consent_active) { wrtc_stun_transaction_end(&ag->consent); ag->consent_active = 0; }
    credential(ag->ufrag, 8);
    credential(ag->pwd, 24);
    memset(ag->rufrag, 0, sizeof ag->rufrag);
    memset(ag->rpwd, 0, sizeof ag->rpwd);
    ag->has_remote = 0;
    ag->n_remotes = 0;
    ag->end_of_remotes = 0;
    ag->n_pairs = 0;
    ag->n_trigger = 0;
    ag->queue_n = 0;
    ag->resp_n = 0;
    ag->selected = -1;
    ag->completed = 0;
    ag->first_valid = 0;
    ag->next_ta = 0;
    ag->ult_news = now;
    ag->restarting = ag->previous.active;
    ag->redetermined = 0;
    ag->restart_limit = now + (uint64_t)ag->cfg.failure_ms * MS;
    ag->ct.restarts++;
    /* recoleta STUN (o mapeamento do NAT pode ter mudado); os candidatos locais valem de novo */
    if (ag->n_gatherings > 0)
    {
        ag->gathering_end_notified = 0;
        for (int i = 0; i < ag->n_gatherings; i++)
        {
            Collect* c = &ag->gatherings[i];
            if (c->activated) wrtc_stun_transaction_end(&c->t);
            c->activated = 1;
            wrtc_stun_transaction_init(&c->t, now, 500, RC);
            if (wrtc_stun_transaction_step(&c->t, now) == WRTC_STUN_DO_SEND) enqueue(ag, Q_COLLECT, i);
        }
    }
    for (int i = 0; i < ag->n_locais; i++)
    {
        WrtcIceEvent e;
        memset(&e, 0, sizeof e);
        e.type = WRTC_ICE_EV_CANDIDATE;
        e.idx = i;
        event(ag, &e);
    }
    if (ag->gathering_end_notified)
    {
        WrtcIceEvent e;
        memset(&e, 0, sizeof e);
        e.type = WRTC_ICE_EV_END_OF_CANDIDATES;
        event(ag, &e);
    }
    if (ag->state == WRTC_ICE_FAILED) change_state(ag, WRTC_ICE_NEW);
    return WRTC_OK;
}

void wrtc_ice_release_relays(WrtcIceAgent* ag, uint64_t now)
{
    if (!ag) return;
    for (int i = 0; i < ag->n_relays; i++)
        if (ag->relays[i].c && wrtc_turn_state(ag->relays[i].c) == WRTC_TURN_ALLOCATED) wrtc_turn_free(ag->relays[i].c, now);
}

int wrtc_ice_change_bases(WrtcIceAgent* ag, const WrtcAddress* bases, int n_bases, uint64_t now)
{
    if (!ag || !bases || n_bases <= 0 || n_bases > WRTC_ICE_MAX_BASES) return WRTC_ERROR_ARGUMENT;
    if (ag->state == WRTC_ICE_CLOSED) return WRTC_ERROR_STATE;
    for (int i = 0; i < n_bases; i++)
        if (bases[i].family != 4 && bases[i].family != 6) return WRTC_ERROR_ARGUMENT;
    int was_active = (ag->selected >= 0 || ag->restarting) && ag->state != WRTC_ICE_FAILED;
    for (int i = 0; i < ag->n_gatherings; i++) if (ag->gatherings[i].activated) wrtc_stun_transaction_end(&ag->gatherings[i].t);
    for (int i = 0; i < ag->n_pairs; i++) shutdown_transaction(&ag->pairs[i]);
    if (ag->consent_active) { wrtc_stun_transaction_end(&ag->consent); ag->consent_active = 0; }
    for (int i = 0; i < ag->n_relays; i++) wrtc_turn_destroy(ag->relays[i].c);
    ag->n_gatherings = 0;
    ag->n_relays = 0;
    ag->n_locais = 0;
    ag->gathered = 0;
    ag->gathering_end_notified = 0;
    ag->ev_ini = 0;
    ag->ev_n = 0;
    ag->selected = -1;
    ag->previous.active = 0;
    memcpy(ag->bases, bases, sizeof(WrtcAddress) * (size_t)n_bases);
    ag->n_bases = n_bases;
    int r = wrtc_ice_restart(ag, now);
    if (r != WRTC_OK) return r;
    ag->restarting = was_active;
    ag->restart_limit = now + (uint64_t)ag->cfg.failure_ms * MS;
    change_state(ag, WRTC_ICE_NEW);
    return wrtc_ice_gather(ag, now);
}

int wrtc_ice_close(WrtcIceAgent* ag, uint64_t now)
{
    if (!ag) return WRTC_ERROR_ARGUMENT;
    if (ag->state == WRTC_ICE_CLOSED) return WRTC_OK;
    for (int i = 0; i < ag->n_relays; i++)
        if (ag->relays[i].c && wrtc_turn_state(ag->relays[i].c) == WRTC_TURN_ALLOCATED) wrtc_turn_free(ag->relays[i].c, now);
    for (int i = 0; i < ag->n_pairs; i++) shutdown_transaction(&ag->pairs[i]);
    ag->consent_active = 0;
    ag->n_trigger = 0;
    ag->queue_n = 0;
    ag->previous.active = 0;
    change_state(ag, WRTC_ICE_CLOSED);
    return WRTC_OK;
}

/* ================================================================== consultas */

WrtcIceState wrtc_ice_state(const WrtcIceAgent* ag) { return ag ? ag->state : WRTC_ICE_CLOSED; }
int wrtc_ice_controlando(const WrtcIceAgent* ag) { return ag ? ag->controlando : 0; }
const WrtcIceCounters* wrtc_ice_counters(const WrtcIceAgent* ag) { return ag ? &ag->ct : NULL; }

int wrtc_ice_selected_pair(const WrtcIceAgent* ag, WrtcIceParInfo* info)
{
    if (!ag || !info) return WRTC_ERROR_ARGUMENT;
    if (ag->selected < 0)
    {
        if (!ag->previous.active) return WRTC_ERROR_STATE;
        *info = ag->previous.info;
        return WRTC_OK;
    }
    const Par* p = &ag->pairs[ag->selected];
    const Local* l = &ag->locais[p->local];
    const Remote* r = &ag->remotes[p->remote];
    info->local_type = l->type;
    info->type_remote = r->type;
    info->local = l->end;
    info->remote = r->end;
    info->base = l->base;
    info->via_relay = l->type == WRTC_ICE_RELAY;
    info->priority = p->priority;
    return WRTC_OK;
}
