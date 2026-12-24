//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Servidor TURN minimo dos testes (ver test_turn_server.h).

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "test_turn_server.h"
#include "stun/wrtc_stun.h"
#include "turn/wrtc_turn.h"
#include <stdio.h>
#include <string.h>

#define S_MAX   16
#define S_QUEUE  32
#define S_DG    1600
#define SEG     1000000ULL

typedef struct OutputDg
{
    WrtcAddress destination;
    int          to_client;
    int          n;
    uint8_t      d[S_DG];
} OutputDg;

struct ServTurn
{
    WrtcAddress address, relay;
    char         realm[64], user[128], nonce[48];
    uint8_t      key[16];
    unsigned     nonce_seq;
    uint32_t     life_s, nonce_life_s;
    uint64_t     nonce_expire;
    int          muted, without_integrity;

    int          allocated;
    WrtcAddress client;
    uint64_t     expire;
    uint8_t      tid_alloc[12];
    struct { int used; WrtcAddress ip; uint64_t expire; } perm[S_MAX];
    struct { int used; uint16_t channel; WrtcAddress par; uint64_t expire; } channel[S_MAX];

    OutputDg      queue[S_QUEUE];
    int          ini, n;
    ServTurnCounters ct;
};

static void new_nonce(ServTurn* s, uint64_t now)
{
    s->nonce_seq++;
    snprintf(s->nonce, sizeof s->nonce, "nonce-test-%08x-%u", 0x5EED0000u + s->nonce_seq, s->nonce_seq);
    s->nonce_expire = s->nonce_life_s ? now + s->nonce_life_s * SEG : UINT64_MAX;
}

ServTurn* serv_turn_create(const WrtcAddress* address, const WrtcAddress* relay,
                         const char* realm, const char* user, const char* password)
{
    ServTurn* s = (ServTurn*)wrtc_alloc_zero(sizeof(*s));
    if (!s) return NULL;
    s->address = *address;
    s->relay = *relay;
    snprintf(s->realm, sizeof s->realm, "%s", realm);
    snprintf(s->user, sizeof s->user, "%s", user);
    wrtc_stun_long_term_key(user, realm, password, s->key);
    s->life_s = 600;
    new_nonce(s, 0);
    return s;
}

void serv_turn_destroy(ServTurn* s) { wrtc_free(s); }
void serv_turn_life(ServTurn* s, uint32_t seconds) { s->life_s = seconds; }
void serv_turn_nonce_life(ServTurn* s, uint32_t seconds) { s->nonce_life_s = seconds; s->nonce_expire = UINT64_MAX; }
void serv_turn_expires_nonce(ServTurn* s) { new_nonce(s, 0); s->nonce_expire = UINT64_MAX; }
void serv_turn_muted(ServTurn* s, int muted) { s->muted = muted; }
void serv_turn_without_integrity(ServTurn* s, int silence) { s->without_integrity = silence; }
const ServTurnCounters* serv_turn_counters(const ServTurn* s) { return &s->ct; }

/* ------------------------------------------------------------------ vencimentos */

static void clear_allocation(ServTurn* s)
{
    s->allocated = 0;
    memset(s->perm, 0, sizeof s->perm);
    memset(s->channel, 0, sizeof s->channel);
}

static void expires(ServTurn* s, uint64_t now)
{
    /* cada permissao e canal pelo proprio relogio, antes da alocacao que os levaria junto */
    for (int i = 0; i < S_MAX; i++)
    {
        if (s->perm[i].used && now >= s->perm[i].expire) { s->perm[i].used = 0; s->ct.expired_permission++; }
        if (s->channel[i].used && now >= s->channel[i].expire) { s->channel[i].used = 0; s->ct.expired_channel++; }
    }
    if (s->allocated && now >= s->expire) { s->ct.expired_allocation++; clear_allocation(s); }
    if (s->nonce_life_s && s->nonce_expire == UINT64_MAX) s->nonce_expire = now + s->nonce_life_s * SEG;
    if (now >= s->nonce_expire) new_nonce(s, now);
}

static int perm_of(const ServTurn* s, const WrtcAddress* par)
{
    for (int i = 0; i < S_MAX; i++) if (s->perm[i].used && wrtc_address_same_ip(&s->perm[i].ip, par)) return i;
    return -1;
}

static int channel_per_par(const ServTurn* s, const WrtcAddress* par)
{
    for (int i = 0; i < S_MAX; i++) if (s->channel[i].used && wrtc_address_equal(&s->channel[i].par, par)) return i;
    return -1;
}

static int channel_per_number(const ServTurn* s, uint16_t number)
{
    for (int i = 0; i < S_MAX; i++) if (s->channel[i].used && s->channel[i].channel == number) return i;
    return -1;
}

static int installs_perm(ServTurn* s, const WrtcAddress* par, uint64_t now)
{
    int i = perm_of(s, par);
    for (int k = 0; i < 0 && k < S_MAX; k++) if (!s->perm[k].used) i = k;
    if (i < 0) return -1;
    s->perm[i].used = 1;
    s->perm[i].ip = *par;
    s->perm[i].expire = now + WRTC_TURN_PERMISSION_S * SEG;
    return i;
}

int serv_turn_allocated(ServTurn* s, uint64_t now) { expires(s, now); return s->allocated; }
int serv_turn_allowed(ServTurn* s, const WrtcAddress* par, uint64_t now) { expires(s, now); return perm_of(s, par) >= 0; }
uint16_t serv_turn_channel_of(ServTurn* s, const WrtcAddress* par, uint64_t now)
{
    expires(s, now);
    int i = channel_per_par(s, par);
    return i < 0 ? 0 : s->channel[i].channel;
}

/* ------------------------------------------------------------------ saida */

static OutputDg* reserve(ServTurn* s, const WrtcAddress* destination, int to_client)
{
    if (s->n == S_QUEUE) return NULL;                     /* teste que nao drena: perde, como a rede */
    OutputDg* g = &s->queue[(s->ini + s->n) % S_QUEUE];
    g->destination = *destination;
    g->to_client = to_client;
    g->n = 0;
    return g;
}

static void confirm(ServTurn* s, OutputDg* g, int n)
{
    if (n <= 0) return;
    g->n = n;
    s->n++;
}

int serv_turn_output(ServTurn* s, WrtcAddress* destination, int* to_client, uint8_t* buf, size_t cap)
{
    if (!s->n) return 0;
    OutputDg* g = &s->queue[s->ini];
    if ((size_t)g->n > cap) return WRTC_ERROR_SHORT;
    s->ini = (s->ini + 1) % S_QUEUE;
    s->n--;
    *destination = g->destination;
    *to_client = g->to_client;
    memcpy(buf, g->d, (size_t)g->n);
    return g->n;
}

static void error(ServTurn* s, const WrtcAddress* origin, const WrtcStunMsg* m, int code, const char* reason, int with_nonce)
{
    OutputDg* g = reserve(s, origin, 1);
    if (!g) return;
    WrtcStunWriter w;
    wrtc_stun_begin(&w, g->d, sizeof g->d, m->metodo, WRTC_STUN_ERROR, m->tid);
    wrtc_stun_put_error(&w, code, reason);
    if (with_nonce)
    {
        wrtc_stun_put_text(&w, WRTC_STUN_A_REALM, s->realm);
        wrtc_stun_put_text(&w, WRTC_STUN_A_NONCE, s->nonce);
    }
    confirm(s, g, wrtc_stun_close(&w, NULL, 0, 1));
    if (code == 401) { if (with_nonce == 2) s->ct.refusals_401++; else s->ct.challenges_401++; }
    else if (code == 438) s->ct.nonce_438++;
    else s->ct.errors_others++;
}

/* Sucesso com os enderecos e a vida conforme o metodo; integridade com a chave longa. */
static void success(ServTurn* s, const WrtcAddress* origin, const WrtcStunMsg* m, uint32_t life, int with_life)
{
    OutputDg* g = reserve(s, origin, 1);
    if (!g) return;
    WrtcStunWriter w;
    wrtc_stun_begin(&w, g->d, sizeof g->d, m->metodo, WRTC_STUN_SUCCESS, m->tid);
    if (m->metodo == WRTC_STUN_ALLOCATE)
    {
        wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_RELAYED_ADDRESS, &s->relay);
        wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_MAPPED_ADDRESS, origin);
    }
    if (with_life) wrtc_stun_put_u32(&w, WRTC_STUN_A_LIFETIME, life);
    confirm(s, g, wrtc_stun_close(&w, s->without_integrity ? NULL : s->key, 16, 1));
}

/* ------------------------------------------------------------------ pedidos */

static void request(ServTurn* s, const WrtcAddress* origin, const WrtcStunMsg* m, uint64_t now)
{
    char user[257], nonce[257];
    s->ct.requests++;

    /* credencial de longo prazo (RFC 8489 9.2) */
    if (m->pos_integrity < 0 || !wrtc_stun_has(m, WRTC_STUN_A_USERNAME)) { error(s, origin, m, 401, "Unauthenticated", 1); return; }
    if (wrtc_stun_text(m, WRTC_STUN_A_USERNAME, user, sizeof user) != WRTC_OK ||
        wrtc_stun_text(m, WRTC_STUN_A_NONCE, nonce, sizeof nonce) != WRTC_OK ||
        !wrtc_stun_has(m, WRTC_STUN_A_REALM)) { error(s, origin, m, 400, "Bad Request", 0); return; }
    if (strcmp(user, s->user) != 0) { error(s, origin, m, 401, "Unauthenticated", 2); return; }
    if (strcmp(nonce, s->nonce) != 0) { error(s, origin, m, 438, "Stale Nonce", 1); return; }
    if (wrtc_stun_check_integrity(m, s->key, 16) != WRTC_OK) { error(s, origin, m, 401, "Unauthenticated", 2); return; }

    static const uint16_t known[] = {
        WRTC_STUN_A_USERNAME, WRTC_STUN_A_REALM, WRTC_STUN_A_NONCE, WRTC_STUN_A_MESSAGE_INTEGRITY,
        WRTC_STUN_A_REQUESTED_TRANSPORT, WRTC_STUN_A_LIFETIME, WRTC_STUN_A_XOR_PEER_ADDRESS,
        WRTC_STUN_A_CHANNEL_NUMBER, WRTC_STUN_A_DONT_FRAGMENT };
    uint16_t unknown[4];
    if (wrtc_stun_unknown(m, known, (int)(sizeof known / sizeof known[0]), unknown, 4) > 0)
    {
        error(s, origin, m, 420, "Unknown Attribute", 0);
        return;
    }

    if (m->metodo == WRTC_STUN_ALLOCATE)
    {
        if (s->allocated)
        {
            /* mesma transacao: a resposta se perdeu e o cliente retransmitiu (RFC 8656 7.2) */
            if (wrtc_address_equal(origin, &s->client) && memcmp(m->tid, s->tid_alloc, 12) == 0)
            {
                s->ct.resends_allocation++;
                success(s, origin, m, (uint32_t)((s->expire - now) / SEG), 1);
            }
            else error(s, origin, m, 437, "Allocation Mismatch", 0);
            return;
        }
        uint16_t nt = 0;
        const uint8_t* t = wrtc_stun_value(m, WRTC_STUN_A_REQUESTED_TRANSPORT, &nt);
        if (!t || nt != 4) { error(s, origin, m, 400, "Bad Request", 0); return; }
        if (t[0] != 17) { error(s, origin, m, 442, "Unsupported Transport Protocol", 0); return; }
        s->allocated = 1;
        s->client = *origin;
        s->expire = now + s->life_s * SEG;
        memcpy(s->tid_alloc, m->tid, 12);
        s->ct.allocations++;
        success(s, origin, m, s->life_s, 1);
        return;
    }

    if (!s->allocated || !wrtc_address_equal(origin, &s->client)) { error(s, origin, m, 437, "Allocation Mismatch", 0); return; }

    switch (m->metodo)
    {
        case WRTC_STUN_REFRESH:
        {
            uint32_t life = s->life_s;
            wrtc_stun_u32(m, WRTC_STUN_A_LIFETIME, &life);
            if (life > 3600) life = 3600;
            if (life == 0)
            {
                clear_allocation(s);
                s->ct.releases++;
            }
            else
            {
                s->expire = now + life * SEG;
                s->ct.refreshes++;
            }
            success(s, origin, m, life, 1);
            return;
        }
        case WRTC_STUN_CREATE_PERMISSION:
        {
            WrtcAddress par;
            if (wrtc_stun_address(m, WRTC_STUN_A_XOR_PEER_ADDRESS, &par) != WRTC_OK) { error(s, origin, m, 400, "Bad Request", 0); return; }
            if (installs_perm(s, &par, now) < 0) { error(s, origin, m, 508, "Insufficient Capacity", 0); return; }
            s->ct.permissions++;
            success(s, origin, m, 0, 0);
            return;
        }
        case WRTC_STUN_CHANNEL_BIND:
        {
            WrtcAddress par;
            uint16_t nc = 0;
            const uint8_t* v = wrtc_stun_value(m, WRTC_STUN_A_CHANNEL_NUMBER, &nc);
            if (!v || nc != 4 || wrtc_stun_address(m, WRTC_STUN_A_XOR_PEER_ADDRESS, &par) != WRTC_OK) { error(s, origin, m, 400, "Bad Request", 0); return; }
            uint16_t number = wrtc_be16(v);
            int i = channel_per_number(s, number), j = channel_per_par(s, &par);
            /* canal fora da faixa, ou ja ligado a outro par, ou par ja em outro canal: 400 */
            if (number < WRTC_TURN_CHANNEL_MIN || number > WRTC_TURN_CHANNEL_MAX || (i >= 0 && i != j) || (j >= 0 && i != j))
            {
                error(s, origin, m, 400, "Bad Request", 0);
                return;
            }
            for (int k = 0; i < 0 && k < S_MAX; k++) if (!s->channel[k].used) i = k;
            if (i < 0 || installs_perm(s, &par, now) < 0) { error(s, origin, m, 508, "Insufficient Capacity", 0); return; }
            s->channel[i].used = 1;
            s->channel[i].channel = number;
            s->channel[i].par = par;
            s->channel[i].expire = now + WRTC_TURN_CHANNEL_S * SEG;
            s->ct.channels++;
            success(s, origin, m, 0, 0);
            return;
        }
        default:
            error(s, origin, m, 400, "Bad Request", 0);
            return;
    }
}

static void to_par(ServTurn* s, const WrtcAddress* par, const uint8_t* d, size_t n)
{
    OutputDg* g = reserve(s, par, 0);
    if (!g || n > sizeof g->d) return;
    memcpy(g->d, d, n);
    confirm(s, g, (int)n);
    s->ct.to_par++;
}

void serv_turn_of_client(ServTurn* s, const WrtcAddress* origin, const uint8_t* d, size_t n, uint64_t now)
{
    expires(s, now);
    if (s->muted) { s->ct.dropped_muted++; return; }

    if (wrtc_turn_is_channeldata(d, n))
    {
        uint16_t number; const uint8_t* data; size_t nd;
        if (wrtc_turn_channeldata_read(d, n, &number, &data, &nd) != WRTC_OK) { s->ct.malformed++; return; }
        int i = channel_per_number(s, number);
        if (!s->allocated || !wrtc_address_equal(origin, &s->client) || i < 0) { s->ct.dropped_without_channel++; return; }
        s->ct.channeldata_of_client++;
        to_par(s, &s->channel[i].par, data, nd);
        return;
    }

    WrtcStunMsg m;
    if (wrtc_stun_read(&m, d, n) != WRTC_OK) { s->ct.malformed++; return; }
    if (m.cls == WRTC_STUN_REQUEST) { request(s, origin, &m, now); return; }
    if (m.cls == WRTC_STUN_INDICATION && m.metodo == WRTC_STUN_SEND)
    {
        WrtcAddress par;
        uint16_t nd = 0;
        const uint8_t* data = wrtc_stun_value(&m, WRTC_STUN_A_DATA, &nd);
        if (!data || wrtc_stun_address(&m, WRTC_STUN_A_XOR_PEER_ADDRESS, &par) != WRTC_OK) { s->ct.malformed++; return; }
        if (!s->allocated || !wrtc_address_equal(origin, &s->client) || perm_of(s, &par) < 0) { s->ct.dropped_without_permission++; return; }
        s->ct.send_ind++;
        to_par(s, &par, data, nd);
        return;
    }
    s->ct.malformed++;
}

void serv_turn_of_par(ServTurn* s, const WrtcAddress* origin, const uint8_t* d, size_t n, uint64_t now)
{
    expires(s, now);
    if (!s->allocated || perm_of(s, origin) < 0) { s->ct.dropped_without_permission++; return; }
    OutputDg* g = reserve(s, &s->client, 1);
    if (!g) return;
    int i = channel_per_par(s, origin);
    if (i >= 0)
    {
        confirm(s, g, wrtc_turn_channeldata_write(s->channel[i].channel, d, n, g->d, sizeof g->d));
        s->ct.to_client_channel++;
        return;
    }
    WrtcStunWriter w;
    uint8_t tid[12];
    wrtc_stun_new_tid(tid);
    wrtc_stun_begin(&w, g->d, sizeof g->d, WRTC_STUN_DATA, WRTC_STUN_INDICATION, tid);
    wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_PEER_ADDRESS, origin);
    wrtc_stun_put(&w, WRTC_STUN_A_DATA, d, n);
    confirm(s, g, wrtc_stun_close(&w, NULL, 0, 1));
    s->ct.to_client_data++;
}
