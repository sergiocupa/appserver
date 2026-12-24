//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (turn): cliente TURN sobre UDP (ver wrtc_turn.h).

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "turn/wrtc_turn.h"
#include "stun/wrtc_stun.h"
#include "crypto/wrtc_crypto.h"
#include <string.h>

#define MAX_TRANS     16
#define QUEUE_MAX      32
#define MSG_MAX       1400      /* USERNAME, REALM e NONCE de ate 256 cabem */
#define RTO_MS        500
#define MAX_SENDS    7
#define MAX_REAUT     3
#define LEAD  60000000ULL     /* renova 60 s antes de vencer */
#define SEG           1000000ULL

typedef enum { T_FREE = 0, T_ALLOC, T_REFRESH, T_PERMISSION, T_CHANNEL } TypeTrans;

typedef struct Trans
{
    TypeTrans         type;
    WrtcStunTransaction t;
    uint8_t           msg[MSG_MAX];
    int               n;
    int               par;             /* indice em pares (permissao/canal) */
    uint32_t          life;            /* LIFETIME pedido no Refresh */
    int               reauthentications;
} Trans;

typedef struct Par
{
    int          used;
    WrtcAddress end;
    int          allowed, requesting_perm;
    uint64_t     perm_expire;
    uint16_t     channel;
    int          channel_active, requesting_channel;
    uint64_t     channel_expire;
} Par;

struct WrtcTurnClient
{
    WrtcAddress   server;
    char           user[257], password[257], realm[257], nonce[257];
    uint8_t        key[16];
    int            has_key;
    WrtcTurnState state;
    int            code;
    WrtcAddress   relay, mapped;
    uint32_t       life_s;
    uint64_t       expire_us, renew_us;
    Trans          trans[MAX_TRANS];
    Par            pairs[WRTC_TURN_MAX_PAIRS];
    uint16_t       next_channel;
    int            queue[QUEUE_MAX];
    int            queue_ini, queue_n;
};

static int copy_txt(char* dst, size_t cap, const char* src)
{
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) return WRTC_ERROR_SUPPORT;
    memcpy(dst, src ? src : "", n);
    dst[n] = '\0';
    return WRTC_OK;
}

/* ------------------------------------------------------------------ ChannelData */

int wrtc_turn_is_channeldata(const uint8_t* d, size_t n)
{
    return d && n >= 4 && d[0] >= 0x40 && d[0] <= 0x7F;
}

int wrtc_turn_channeldata_write(uint16_t channel, const void* data, size_t n, uint8_t* output, size_t cap)
{
    if (channel < WRTC_TURN_CHANNEL_MIN || channel > WRTC_TURN_CHANNEL_MAX || n > 0xFFFF || !output || (n && !data)) return WRTC_ERROR_ARGUMENT;
    size_t total = 4 + ((n + 3) & ~(size_t)3);
    if (total > cap) return WRTC_ERROR_SHORT;
    wrtc_put_be16(output, channel);
    wrtc_put_be16(output + 2, (uint16_t)n);
    if (n) memcpy(output + 4, data, n);
    memset(output + 4 + n, 0, total - 4 - n);
    return (int)total;
}

int wrtc_turn_channeldata_read(const uint8_t* d, size_t n, uint16_t* channel, const uint8_t** data, size_t* n_data)
{
    if (!wrtc_turn_is_channeldata(d, n)) return WRTC_ERROR_FORMAT;
    uint16_t len = wrtc_be16(d + 2);
    if ((size_t)len > n - 4) return WRTC_ERROR_FORMAT;      /* sobre UDP o preenchimento pode faltar */
    if (channel) *channel = wrtc_be16(d);
    if (data) *data = d + 4;
    if (n_data) *n_data = len;
    return WRTC_OK;
}

/* ------------------------------------------------------------------ criacao */

static WrtcCounter g_alive = WRTC_COUNTER("WrtcTurnClient");

WrtcTurnClient* wrtc_turn_create(const WrtcAddress* server, const char* user, const char* password)
{
    if (!server || !user || !password) return NULL;
    WrtcTurnClient* c = (WrtcTurnClient*)wrtc_alloc_zero(sizeof(*c));
    if (!c) return NULL;
    c->server = *server;
    if (copy_txt(c->user, sizeof c->user, user) || copy_txt(c->password, sizeof c->password, password))
    {
        wrtc_free(c);
        return NULL;
    }
    c->next_channel = WRTC_TURN_CHANNEL_MIN;
    wrtc_counter_add(&g_alive);
    return c;
}

void wrtc_turn_destroy(WrtcTurnClient* c)
{
    if (!c) return;
    memset(c->password, 0, sizeof c->password);
    memset(c->key, 0, sizeof c->key);
    wrtc_free(c);
    wrtc_counter_remove(&g_alive);
}

/* ------------------------------------------------------------------ transacoes */

/* A fila guarda o indice da transacao, nao a mensagem: se o indice ja esta la, o envio
 * pendente ja levara a mensagem atual (refeita apos 401/438). Sem duplicata, cabe sempre. */
static void enqueue(WrtcTurnClient* c, int i)
{
    for (int k = 0; k < c->queue_n; k++) if (c->queue[(c->queue_ini + k) % QUEUE_MAX] == i) return;
    c->queue[(c->queue_ini + c->queue_n) % QUEUE_MAX] = i;
    c->queue_n++;
}

static int build(WrtcTurnClient* c, Trans* t)
{
    WrtcStunWriter w;
    uint16_t metodo = t->type == T_ALLOC ? WRTC_STUN_ALLOCATE : t->type == T_REFRESH ? WRTC_STUN_REFRESH :
                      t->type == T_PERMISSION ? WRTC_STUN_CREATE_PERMISSION : WRTC_STUN_CHANNEL_BIND;
    wrtc_stun_begin(&w, t->msg, sizeof t->msg, metodo, WRTC_STUN_REQUEST, t->t.tid);
    if (t->type == T_ALLOC)
    {
        static const uint8_t udp[4] = { 17, 0, 0, 0 };
        wrtc_stun_put(&w, WRTC_STUN_A_REQUESTED_TRANSPORT, udp, 4);
    }
    else if (t->type == T_REFRESH)
        wrtc_stun_put_u32(&w, WRTC_STUN_A_LIFETIME, t->life);
    else
    {
        const Par* p = &c->pairs[t->par];
        if (t->type == T_CHANNEL)
        {
            uint8_t v[4] = { (uint8_t)(p->channel >> 8), (uint8_t)p->channel, 0, 0 };
            wrtc_stun_put(&w, WRTC_STUN_A_CHANNEL_NUMBER, v, 4);
        }
        wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_PEER_ADDRESS, &p->end);
    }
    if (c->has_key)
    {
        wrtc_stun_put_text(&w, WRTC_STUN_A_USERNAME, c->user);
        wrtc_stun_put_text(&w, WRTC_STUN_A_REALM, c->realm);
        wrtc_stun_put_text(&w, WRTC_STUN_A_NONCE, c->nonce);
    }
    t->n = wrtc_stun_close(&w, c->has_key ? c->key : NULL, 16, 1);
    return t->n > 0 ? WRTC_OK : t->n;
}

/* (Re)comeca a transacao com um id novo e manda o primeiro envio para a fila. */
static int fire(WrtcTurnClient* c, int i, uint64_t now_us)
{
    Trans* t = &c->trans[i];
    wrtc_stun_transaction_init(&t->t, now_us, RTO_MS, MAX_SENDS);
    int r = build(c, t);
    if (r != WRTC_OK) { t->type = T_FREE; return r; }
    if (wrtc_stun_transaction_step(&t->t, now_us) == WRTC_STUN_DO_SEND) enqueue(c, i);
    return WRTC_OK;
}

static int is_new(WrtcTurnClient* c, TypeTrans type, int par, uint32_t life, uint64_t now_us)
{
    for (int i = 0; i < MAX_TRANS; i++)
    {
        if (c->trans[i].type != T_FREE) continue;
        Trans* t = &c->trans[i];
        memset(t, 0, sizeof(*t));
        t->type = type;
        t->par = par;
        t->life = life;
        return fire(c, i, now_us);
    }
    return WRTC_ERROR_SUPPORT;
}

static int em_progress(const WrtcTurnClient* c, TypeTrans type)
{
    for (int i = 0; i < MAX_TRANS; i++) if (c->trans[i].type == type) return 1;
    return 0;
}

static int par_de(WrtcTurnClient* c, const WrtcAddress* e, int create)
{
    int avail = -1;
    for (int i = 0; i < WRTC_TURN_MAX_PAIRS; i++)
    {
        if (c->pairs[i].used && wrtc_address_equal(&c->pairs[i].end, e)) return i;
        if (!c->pairs[i].used && avail < 0) avail = i;
    }
    if (!create || avail < 0) return -1;
    memset(&c->pairs[avail], 0, sizeof(Par));
    c->pairs[avail].used = 1;
    c->pairs[avail].end = *e;
    return avail;
}

/* Falha definitiva de uma transacao (erro STUN ou sem resposta). */
static void failure(WrtcTurnClient* c, Trans* t, int code, WrtcTurnEvent* ev)
{
    if (ev) { ev->type = WRTC_TURN_EV_FAILURE; ev->code = code; }
    switch (t->type)
    {
        case T_ALLOC:
            c->state = WRTC_TURN_FAILED; c->code = code; break;
        case T_REFRESH:
            if (t->life == 0) { c->state = WRTC_TURN_RELEASED; if (ev) ev->type = WRTC_TURN_EV_RELEASED; }
            else { c->state = WRTC_TURN_FAILED; c->code = code; }
            break;
        case T_PERMISSION:
            c->pairs[t->par].requesting_perm = 0; c->pairs[t->par].allowed = 0;
            if (ev) ev->par = c->pairs[t->par].end;
            break;
        case T_CHANNEL:
            c->pairs[t->par].requesting_channel = 0; c->pairs[t->par].channel_active = 0;
            if (ev) ev->par = c->pairs[t->par].end;
            break;
        default: break;
    }
    wrtc_stun_transaction_end(&t->t);
    t->type = T_FREE;
    /* sem alocacao, permissoes e canais pendentes perdem o sentido */
    if (c->state == WRTC_TURN_FAILED || c->state == WRTC_TURN_RELEASED)
        for (int i = 0; i < MAX_TRANS; i++) c->trans[i].type = T_FREE;
}

/* ------------------------------------------------------------------ API */

int wrtc_turn_alloc(WrtcTurnClient* c, uint64_t now_us)
{
    if (!c) return WRTC_ERROR_ARGUMENT;
    if (c->state != WRTC_TURN_INITIAL && c->state != WRTC_TURN_FAILED && c->state != WRTC_TURN_RELEASED) return WRTC_ERROR_STATE;
    memset(c->trans, 0, sizeof c->trans);
    memset(c->pairs, 0, sizeof c->pairs);
    c->queue_n = 0;
    c->code = 0;
    c->next_channel = WRTC_TURN_CHANNEL_MIN;
    c->state = WRTC_TURN_ALLOCATING;
    int r = is_new(c, T_ALLOC, -1, 0, now_us);
    if (r != WRTC_OK) c->state = WRTC_TURN_FAILED;
    return r;
}

int wrtc_turn_allow(WrtcTurnClient* c, const WrtcAddress* par, uint64_t now_us)
{
    if (!c || !par) return WRTC_ERROR_ARGUMENT;
    if (c->state != WRTC_TURN_ALLOCATED) return WRTC_ERROR_STATE;
    int i = par_de(c, par, 1);
    if (i < 0) return WRTC_ERROR_SUPPORT;
    if (c->pairs[i].requesting_perm) return WRTC_OK;
    int r = is_new(c, T_PERMISSION, i, 0, now_us);
    if (r == WRTC_OK) c->pairs[i].requesting_perm = 1;
    return r;
}

int wrtc_turn_channel(WrtcTurnClient* c, const WrtcAddress* par, uint64_t now_us)
{
    if (!c || !par) return WRTC_ERROR_ARGUMENT;
    if (c->state != WRTC_TURN_ALLOCATED) return WRTC_ERROR_STATE;
    int i = par_de(c, par, 1);
    if (i < 0) return WRTC_ERROR_SUPPORT;
    Par* p = &c->pairs[i];
    if (p->requesting_channel || p->channel_active) return WRTC_OK;
    if (!p->channel)
    {
        if (c->next_channel > WRTC_TURN_CHANNEL_MAX) return WRTC_ERROR_SUPPORT;
        p->channel = c->next_channel++;
    }
    int r = is_new(c, T_CHANNEL, i, 0, now_us);
    if (r == WRTC_OK) p->requesting_channel = 1;
    return r;
}

int wrtc_turn_free(WrtcTurnClient* c, uint64_t now_us)
{
    if (!c) return WRTC_ERROR_ARGUMENT;
    if (c->state != WRTC_TURN_ALLOCATED) return WRTC_ERROR_STATE;
    for (int i = 0; i < MAX_TRANS; i++) c->trans[i].type = T_FREE;    /* pendentes perdem o sentido */
    c->state = WRTC_TURN_RELEASING;
    int r = is_new(c, T_REFRESH, -1, 0, now_us);
    if (r != WRTC_OK) c->state = WRTC_TURN_RELEASED;
    return r;
}

int wrtc_turn_tick(WrtcTurnClient* c, uint64_t now_us)
{
    int failures = 0;
    if (!c) return 0;
    for (int i = 0; i < MAX_TRANS; i++)
    {
        Trans* t = &c->trans[i];
        if (t->type == T_FREE) continue;
        int a = wrtc_stun_transaction_step(&t->t, now_us);
        if (a == WRTC_STUN_DO_SEND) enqueue(c, i);
        else if (a == WRTC_STUN_EXHAUSTED) { failure(c, t, 0, NULL); failures++; }
    }
    if (c->state != WRTC_TURN_ALLOCATED) return failures;
    if (now_us >= c->renew_us && !em_progress(c, T_REFRESH))
        is_new(c, T_REFRESH, -1, c->life_s, now_us);
    /* Renova 60 s antes de vencer. O canal (10 min) renova tambem a permissao; a permissao
     * (5 min) vence antes e se renova sozinha, com ou sem canal. */
    for (int i = 0; i < WRTC_TURN_MAX_PAIRS; i++)
    {
        Par* p = &c->pairs[i];
        if (!p->used) continue;
        if (p->channel_active && !p->requesting_channel && now_us + LEAD >= p->channel_expire)
        {
            if (is_new(c, T_CHANNEL, i, 0, now_us) == WRTC_OK) p->requesting_channel = 1;
        }
        else if (p->allowed && !p->requesting_perm && !p->requesting_channel && now_us + LEAD >= p->perm_expire)
        {
            if (is_new(c, T_PERMISSION, i, 0, now_us) == WRTC_OK) p->requesting_perm = 1;
        }
    }
    return failures;
}

static uint64_t before(uint64_t expire) { return expire > LEAD ? expire - LEAD : 0; }

uint64_t wrtc_turn_deadline(const WrtcTurnClient* c)
{
    uint64_t p = UINT64_MAX;
    if (!c) return p;
    for (int i = 0; i < MAX_TRANS; i++)
        if (c->trans[i].type != T_FREE)
        {
            uint64_t q = wrtc_stun_transaction_deadline(&c->trans[i].t);
            if (q < p) p = q;
        }
    if (c->state == WRTC_TURN_ALLOCATED)
    {
        if (!em_progress(c, T_REFRESH) && c->renew_us < p) p = c->renew_us;
        for (int i = 0; i < WRTC_TURN_MAX_PAIRS; i++)
        {
            const Par* q = &c->pairs[i];
            if (!q->used) continue;
            if (q->channel_active && !q->requesting_channel && before(q->channel_expire) < p) p = before(q->channel_expire);
            if (q->allowed && !q->requesting_perm && !q->requesting_channel && before(q->perm_expire) < p) p = before(q->perm_expire);
        }
    }
    return p;
}

int wrtc_turn_next_send(WrtcTurnClient* c, uint8_t* buf, size_t cap)
{
    if (!c || !buf) return WRTC_ERROR_ARGUMENT;
    while (c->queue_n)
    {
        int i = c->queue[c->queue_ini];
        c->queue_ini = (c->queue_ini + 1) % QUEUE_MAX;
        c->queue_n--;
        Trans* t = &c->trans[i];
        if (t->type == T_FREE || t->n <= 0) continue;          /* ja respondida */
        if ((size_t)t->n > cap) return WRTC_ERROR_SHORT;
        memcpy(buf, t->msg, (size_t)t->n);
        return t->n;
    }
    return 0;
}

/* Vida da alocacao: renova 60 s antes de vencer (ou na metade, se a vida for curta). Um
 * LIFETIME 0 numa resposta de sucesso nao faz sentido; vira o minimo para nao liberar no Refresh. */
static void schedule_life(WrtcTurnClient* c, uint32_t life, uint64_t now_us)
{
    if (life < 30) life = 30;
    c->life_s = life;
    c->expire_us = now_us + life * SEG;
    c->renew_us = life > 120 ? c->expire_us - LEAD : now_us + life * SEG / 2;
}

static int response(WrtcTurnClient* c, const WrtcStunMsg* m, uint64_t now_us, WrtcTurnEvent* ev)
{
    Trans* t = NULL;
    for (int i = 0; i < MAX_TRANS && !t; i++)
        if (c->trans[i].type != T_FREE && memcmp(c->trans[i].t.tid, m->tid, 12) == 0) t = &c->trans[i];
    if (!t) return WRTC_ERROR;                                   /* resposta que nao e de nada pendente */

    if (m->cls == WRTC_STUN_ERROR)
    {
        int code = 0;
        char realm[257], nonce[257];
        if (wrtc_stun_error(m, &code, NULL, 0) != WRTC_OK) return WRTC_ERROR_FORMAT;
        int has_nonce = wrtc_stun_text(m, WRTC_STUN_A_NONCE, nonce, sizeof nonce) == WRTC_OK;
        int has_realm = wrtc_stun_text(m, WRTC_STUN_A_REALM, realm, sizeof realm) == WRTC_OK;
        /* 401: desafio da credencial de longo prazo. 438: nonce vencido. Os dois: refaz com id novo. */
        if ((code == 401 && has_nonce && has_realm && t->reauthentications < 1) ||
            (code == 438 && has_nonce && t->reauthentications < MAX_REAUT))
        {
            strcpy(c->nonce, nonce);
            if (has_realm) strcpy(c->realm, realm);
            if (wrtc_stun_long_term_key(c->user, c->realm, c->password, c->key) != WRTC_OK) { failure(c, t, code, ev); return WRTC_OK; }
            c->has_key = 1;
            t->reauthentications++;
            return fire(c, (int)(t - c->trans), now_us);
        }
        failure(c, t, code, ev);
        return WRTC_OK;
    }

    /* sucesso: com credencial, a resposta tem de trazer integridade valida; sem ela, e descartada */
    if (c->has_key && wrtc_stun_check_integrity(m, c->key, 16) != WRTC_OK) return WRTC_ERROR_CRYPTO;
    switch (t->type)
    {
        case T_ALLOC:
        {
            uint32_t life = 600;
            if (wrtc_stun_address(m, WRTC_STUN_A_XOR_RELAYED_ADDRESS, &c->relay) != WRTC_OK) { failure(c, t, 0, ev); return WRTC_ERROR_FORMAT; }
            wrtc_stun_address(m, WRTC_STUN_A_XOR_MAPPED_ADDRESS, &c->mapped);
            wrtc_stun_u32(m, WRTC_STUN_A_LIFETIME, &life);
            schedule_life(c, life, now_us);
            c->state = WRTC_TURN_ALLOCATED;
            ev->type = WRTC_TURN_EV_ALLOCATED;
            break;
        }
        case T_REFRESH:
            if (t->life == 0)
            {
                c->state = WRTC_TURN_RELEASED;
                ev->type = WRTC_TURN_EV_RELEASED;
            }
            else
            {
                uint32_t life = t->life;
                wrtc_stun_u32(m, WRTC_STUN_A_LIFETIME, &life);
                schedule_life(c, life, now_us);
            }
            break;
        case T_PERMISSION:
        {
            Par* p = &c->pairs[t->par];
            p->allowed = 1; p->requesting_perm = 0;
            p->perm_expire = now_us + WRTC_TURN_PERMISSION_S * SEG;
            ev->type = WRTC_TURN_EV_PERMISSION; ev->par = p->end;
            break;
        }
        case T_CHANNEL:
        {
            Par* p = &c->pairs[t->par];
            p->channel_active = 1; p->requesting_channel = 0;
            p->channel_expire = now_us + WRTC_TURN_CHANNEL_S * SEG;
            p->allowed = 1;
            p->perm_expire = now_us + WRTC_TURN_PERMISSION_S * SEG;
            ev->type = WRTC_TURN_EV_CHANNEL; ev->par = p->end;
            break;
        }
        default: break;
    }
    wrtc_stun_transaction_end(&t->t);
    t->type = T_FREE;
    return WRTC_OK;
}

int wrtc_turn_receive(WrtcTurnClient* c, const uint8_t* data, size_t n, uint64_t now_us, WrtcTurnEvent* ev)
{
    WrtcTurnEvent local;
    if (!ev) ev = &local;
    memset(ev, 0, sizeof(*ev));
    if (!c || !data) return WRTC_ERROR_ARGUMENT;

    if (wrtc_turn_is_channeldata(data, n))
    {
        uint16_t channel; const uint8_t* d; size_t nd;
        if (wrtc_turn_channeldata_read(data, n, &channel, &d, &nd) != WRTC_OK) return WRTC_ERROR_FORMAT;
        for (int i = 0; i < WRTC_TURN_MAX_PAIRS; i++)
        {
            const Par* p = &c->pairs[i];
            if (p->used && p->channel_active && p->channel == channel)
            {
                ev->type = WRTC_TURN_EV_DATA; ev->par = p->end; ev->data = d; ev->n = nd;
                return WRTC_OK;
            }
        }
        return WRTC_ERROR;                                        /* canal que nao abrimos */
    }

    WrtcStunMsg m;
    int r = wrtc_stun_read(&m, data, n);
    if (r != WRTC_OK) return r;
    if (m.cls == WRTC_STUN_INDICATION && m.metodo == WRTC_STUN_DATA)
    {
        uint16_t nd = 0;
        const uint8_t* d = wrtc_stun_value(&m, WRTC_STUN_A_DATA, &nd);
        if (!d || wrtc_stun_address(&m, WRTC_STUN_A_XOR_PEER_ADDRESS, &ev->par) != WRTC_OK) return WRTC_ERROR_FORMAT;
        ev->type = WRTC_TURN_EV_DATA; ev->data = d; ev->n = nd;
        return WRTC_OK;
    }
    if (m.cls == WRTC_STUN_SUCCESS || m.cls == WRTC_STUN_ERROR) return response(c, &m, now_us, ev);
    return WRTC_ERROR;                                            /* pedido ou indicacao que nao e para cliente */
}

int wrtc_turn_send(WrtcTurnClient* c, const WrtcAddress* par, const void* data, size_t n, uint8_t* output, size_t cap)
{
    if (!c || !par || !output || (n && !data)) return WRTC_ERROR_ARGUMENT;
    if (c->state != WRTC_TURN_ALLOCATED) return WRTC_ERROR_STATE;
    if (n > 0xFFFF) return WRTC_ERROR_ARGUMENT;
    int i = par_de(c, par, 0);
    if (i >= 0 && c->pairs[i].channel_active) return wrtc_turn_channeldata_write(c->pairs[i].channel, data, n, output, cap);
    /* sem permissao instalada o servidor descartaria em silencio: melhor avisar quem chama */
    if (!wrtc_turn_has_permission(c, par)) return WRTC_ERROR_STATE;
    WrtcStunWriter w;
    uint8_t tid[12];
    wrtc_stun_new_tid(tid);
    wrtc_stun_begin(&w, output, cap, WRTC_STUN_SEND, WRTC_STUN_INDICATION, tid);
    wrtc_stun_put_address(&w, WRTC_STUN_A_XOR_PEER_ADDRESS, par);
    wrtc_stun_put(&w, WRTC_STUN_A_DATA, data, n);
    return wrtc_stun_close(&w, NULL, 0, 0);
}

WrtcTurnState wrtc_turn_state(const WrtcTurnClient* c) { return c ? c->state : WRTC_TURN_FAILED; }
int wrtc_turn_error_code(const WrtcTurnClient* c) { return c ? c->code : 0; }
const WrtcAddress* wrtc_turn_server(const WrtcTurnClient* c) { return c ? &c->server : NULL; }

int wrtc_turn_relayed_address(const WrtcTurnClient* c, WrtcAddress* e)
{
    if (!c || !e || c->state != WRTC_TURN_ALLOCATED) return WRTC_ERROR_STATE;
    *e = c->relay;
    return WRTC_OK;
}

int wrtc_turn_mapped_address(const WrtcTurnClient* c, WrtcAddress* e)
{
    if (!c || !e || c->state != WRTC_TURN_ALLOCATED || !c->mapped.family) return WRTC_ERROR_STATE;
    *e = c->mapped;
    return WRTC_OK;
}

int wrtc_turn_has_permission(const WrtcTurnClient* c, const WrtcAddress* par)
{
    if (!c || !par) return 0;
    for (int i = 0; i < WRTC_TURN_MAX_PAIRS; i++)
        if (c->pairs[i].used && c->pairs[i].allowed && wrtc_address_same_ip(&c->pairs[i].end, par)) return 1;
    return 0;
}

int wrtc_turn_has_channel(const WrtcTurnClient* c, const WrtcAddress* par)
{
    if (!c || !par) return 0;
    for (int i = 0; i < WRTC_TURN_MAX_PAIRS; i++)
        if (c->pairs[i].used && c->pairs[i].channel_active && wrtc_address_equal(&c->pairs[i].end, par)) return 1;
    return 0;
}
