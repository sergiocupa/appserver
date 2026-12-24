//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 3 (midia): FEC de paridade do RFC 8627 com L e D fixos. Ver o .h.

#include "media/fec/wrtc_fec.h"
#include "base/wrtc_bytes.h"
#include "crypto/wrtc_crypto.h"
#include <string.h>

static WrtcCounter g_ger = WRTC_COUNTER("WrtcFecGenerator");
static WrtcCounter g_rec = WRTC_COUNTER("WrtcFecReceiver");

#define CHAIN_MAX   (8 + WRTC_FEC_PACKET_MAX)    /* 2 + 2 + 4 + carga depois dos 12 bytes */
#define REPAIR_MAX   (12 + 4 + 12 + WRTC_FEC_PACKET_MAX)
#define QUEUE_MAX     (WRTC_FEC_MAX_L + 2)
#define PENDING    64

/* XOR acumulado de um grupo (linha ou coluna). */
typedef struct Acum
{
    uint8_t  c[CHAIN_MAX];
    size_t   n;                                  /* maior cadeia somada */
    int      k;                                  /* pacotes somados */
    uint16_t sn;                                 /* SEQ do primeiro */
    uint32_t ts;                                 /* timestamp do ultimo (vai no cabecalho RTP do reparo) */
} Acum;

/* Soma a cadeia do pacote (RFC 8627 6.2) no acumulador. */
static void sum(Acum* a, const uint8_t* p, size_t n)
{
    uint8_t cab[8];
    cab[0] = p[0];
    cab[1] = p[1];
    wrtc_put_be16(cab + 2, (uint16_t)(n - 12));
    memcpy(cab + 4, p + 4, 4);
    for (int i = 0; i < 8; i++) a->c[i] ^= cab[i];
    for (size_t i = 12; i < n; i++) a->c[8 + i - 12] ^= p[i];
    if (8 + n - 12 > a->n) a->n = 8 + n - 12;
    if (!a->k) a->sn = wrtc_be16(p + 2);
    a->ts = wrtc_be32(p + 4);
    a->k++;
}

static void clear(Acum* a) { memset(a->c, 0, a->n > 8 ? a->n : 8); a->n = 8; a->k = 0; }

/* ================================================================== gerador */

struct WrtcFecGenerator
{
    WrtcFecConfig     c;
    uint8_t           L, D, next_L, next_D;
    int               change;
    int               has_base;
    uint16_t          next_seq;              /* SEQ esperado do proximo pacote de midia */
    int               no_block;              /* pacotes ja no bloco */
    Acum              line;
    Acum              col[WRTC_FEC_MAX_L];
    uint16_t          seq_fec;
    uint8_t           queue[QUEUE_MAX][REPAIR_MAX];
    uint16_t          queue_n[QUEUE_MAX];
    int               queue_ini, queue_qtd;
    WrtcFecCounters ct;
};

static int levels_valid(uint8_t L, uint8_t D) { return L <= WRTC_FEC_MAX_L && D <= WRTC_FEC_MAX_D && D != 1; }

WrtcFecGenerator* wrtc_fec_generator_create(const WrtcFecConfig* c)
{
    if (!c || !c->ssrc_fec || !levels_valid(c->L, c->D)) return NULL;
    WrtcFecGenerator* g = (WrtcFecGenerator*)wrtc_alloc_zero(sizeof *g);
    if (!g) return NULL;
    wrtc_counter_add(&g_ger);
    g->c = *c;
    g->L = c->L;
    g->D = c->D;
    clear(&g->line);
    for (int i = 0; i < WRTC_FEC_MAX_L; i++) clear(&g->col[i]);
    g->seq_fec = (uint16_t)(wrtc_random_u32() & 0x7FFF);   /* RFC 3550: inicio aleatorio */
    return g;
}

void wrtc_fec_generator_destroy(WrtcFecGenerator* g)
{
    if (!g) return;
    wrtc_free(g);
    wrtc_counter_remove(&g_ger);
}

const WrtcFecCounters* wrtc_fec_generator_counters(const WrtcFecGenerator* g) { return g ? &g->ct : NULL; }

int wrtc_fec_generator_levels(WrtcFecGenerator* g, uint8_t L, uint8_t D)
{
    if (!g || !levels_valid(L, D)) return WRTC_ERROR_ARGUMENT;
    g->next_L = L;
    g->next_D = D;
    g->change = 1;
    return WRTC_OK;
}

/* Monta o reparo do acumulador na fila. 'campo_d' = o D que vai no cabecalho. */
static void emit(WrtcFecGenerator* g, const Acum* a, uint8_t field_d)
{
    if (g->queue_qtd == QUEUE_MAX) { g->ct.ignored++; return; }   /* nao acontece: a fila cabe um bloco */
    int i = (g->queue_ini + g->queue_qtd) % QUEUE_MAX;
    uint8_t* p = g->queue[i];
    p[0] = 0x81;                                              /* V = 2, CC = 1 */
    p[1] = g->c.pt_fec & 0x7F;
    wrtc_put_be16(p + 2, g->seq_fec++);
    wrtc_put_be32(p + 4, a->ts);
    wrtc_put_be32(p + 8, g->c.ssrc_fec);
    wrtc_put_be32(p + 12, g->c.ssrc_protected);
    uint8_t* f = p + 16;
    f[0] = (uint8_t)(0x40 | (a->c[0] & 0x3F));                /* R = 0, F = 1, P X CC recuperados */
    f[1] = a->c[1];                                           /* M e PT */
    memcpy(f + 2, a->c + 2, 2);                               /* tamanho */
    memcpy(f + 4, a->c + 4, 4);                               /* timestamp */
    wrtc_put_be16(f + 8, a->sn);
    f[10] = g->L;
    f[11] = field_d;
    size_t payload = a->n - 8;
    memcpy(f + 12, a->c + 8, payload);
    g->queue_n[i] = (uint16_t)(16 + 12 + payload);
    g->queue_qtd++;
    g->ct.repairs++;
}

int wrtc_fec_generator_put(WrtcFecGenerator* g, const uint8_t* p, size_t n)
{
    if (!g || !p) return WRTC_ERROR_ARGUMENT;
    if (n < 12 || (p[0] >> 6) != 2 || n > WRTC_FEC_PACKET_MAX) { g->ct.malformed++; return WRTC_ERROR_FORMAT; }
    if (wrtc_be32(p + 8) != g->c.ssrc_protected) { g->ct.ignored++; return WRTC_OK; }
    uint16_t seq = wrtc_be16(p + 2);
    g->ct.media++;
    if (g->has_base && seq != g->next_seq)
    {
        /* buraco no SEQ do que mandamos (nao deveria): o bloco recomeca */
        clear(&g->line);
        for (int i = 0; i < g->L; i++) clear(&g->col[i]);
        g->no_block = 0;
    }
    g->has_base = 1;
    g->next_seq = (uint16_t)(seq + 1);
    if (g->no_block == 0 && g->change) { g->L = g->next_L; g->D = g->next_D; g->change = 0; }
    if (!g->L) return WRTC_OK;                                /* desligado */
    int i = g->no_block;
    sum(&g->line, p, n);
    if (g->D >= 2) sum(&g->col[i % g->L], p, n);
    g->no_block++;
    if (g->line.k == g->L)
    {
        emit(g, &g->line, g->D >= 2 ? 1 : 0);
        clear(&g->line);
    }
    int block = g->D >= 2 ? g->L * g->D : g->L;
    if (g->no_block == block)
    {
        if (g->D >= 2)
            for (int k = 0; k < g->L; k++) { emit(g, &g->col[k], g->D); clear(&g->col[k]); }
        g->no_block = 0;
    }
    return WRTC_OK;
}

int wrtc_fec_generator_next(WrtcFecGenerator* g, uint8_t* buf, size_t cap)
{
    if (!g || !buf) return WRTC_ERROR_ARGUMENT;
    if (!g->queue_qtd) return 0;
    int i = g->queue_ini;
    if (g->queue_n[i] > cap) return WRTC_ERROR_SHORT;
    memcpy(buf, g->queue[i], g->queue_n[i]);
    g->queue_ini = (g->queue_ini + 1) % QUEUE_MAX;
    g->queue_qtd--;
    return g->queue_n[i];
}

/* ================================================================== receptor */

typedef struct Stored { uint16_t seq; uint8_t has; uint16_t n; uint8_t d[WRTC_FEC_PACKET_MAX]; } Stored;
typedef struct Repair
{
    uint8_t  has;
    uint16_t sn;
    uint8_t  L, D;                           /* D como veio no cabecalho */
    uint8_t  cab[8];                         /* P X CC (6 bits), M PT, tamanho, timestamp recuperados */
    uint16_t n;                              /* carga de reparo */
    uint8_t  payload[WRTC_FEC_PACKET_MAX];
} Repair;

struct WrtcFecReceiver
{
    uint32_t          ssrc_protected, ssrc_fec;
    Stored*         g;
    size_t            mask;
    Repair            rep[PENDING];
    int               next_rep;
    uint8_t           output[QUEUE_MAX][WRTC_FEC_PACKET_MAX];
    uint16_t          output_n[QUEUE_MAX];
    int               output_ini, output_qtd;
    WrtcFecCounters ct;
};

WrtcFecReceiver* wrtc_fec_receiver_create(uint32_t ssrc_protected, uint32_t ssrc_fec, size_t window)
{
    size_t cap = 1;
    while (cap < (window ? window : 128)) cap <<= 1;
    if (cap > 4096) return NULL;
    WrtcFecReceiver* r = (WrtcFecReceiver*)wrtc_alloc_zero(sizeof *r);
    if (!r) return NULL;
    wrtc_counter_add(&g_rec);
    r->ssrc_protected = ssrc_protected;
    r->ssrc_fec = ssrc_fec;
    r->mask = cap - 1;
    r->g = (Stored*)wrtc_alloc_zero(sizeof(Stored) * cap);
    if (!r->g) { wrtc_fec_receiver_destroy(r); return NULL; }
    return r;
}

void wrtc_fec_receiver_destroy(WrtcFecReceiver* r)
{
    if (!r) return;
    if (r->g) wrtc_free(r->g);
    wrtc_free(r);
    wrtc_counter_remove(&g_rec);
}

const WrtcFecCounters* wrtc_fec_receiver_counters(const WrtcFecReceiver* r) { return r ? &r->ct : NULL; }

static Stored* find(WrtcFecReceiver* r, uint16_t seq)
{
    Stored* x = &r->g[seq & r->mask];
    return x->has && x->seq == seq ? x : NULL;
}

static void store(WrtcFecReceiver* r, const uint8_t* p, size_t n)
{
    Stored* x = &r->g[wrtc_be16(p + 2) & r->mask];
    x->seq = wrtc_be16(p + 2);
    x->has = 1;
    x->n = (uint16_t)n;
    memcpy(x->d, p, n);
}

/* SEQs que o reparo protege. */
static int protected_set(const Repair* rp, uint16_t* v)
{
    if (rp->D <= 1) { for (int i = 0; i < rp->L; i++) v[i] = (uint16_t)(rp->sn + i); return rp->L; }
    for (int i = 0; i < rp->D; i++) v[i] = (uint16_t)(rp->sn + i * rp->L);
    return rp->D;
}

/* Tenta recuperar com o reparo: 1 se recuperou, 0 se ainda falta mais de um, -1 se ja nao serve. */
static int try_recover(WrtcFecReceiver* r, Repair* rp)
{
    uint16_t v[WRTC_FEC_MAX_L > WRTC_FEC_MAX_D ? WRTC_FEC_MAX_L : WRTC_FEC_MAX_D];
    int n = protected_set(rp, v), n_missing = 0, missing = -1;
    for (int i = 0; i < n; i++) if (!find(r, v[i])) { n_missing++; missing = i; }
    if (n_missing == 0) return -1;
    if (n_missing > 1) return 0;
    uint8_t c[CHAIN_MAX];
    memset(c, 0, sizeof c);
    memcpy(c, rp->cab, 8);
    memcpy(c + 8, rp->payload, rp->n);
    for (int i = 0; i < n; i++)
    {
        if (i == missing) continue;
        const Stored* x = find(r, v[i]);
        c[0] ^= x->d[0];
        c[1] ^= x->d[1];
        c[2] ^= (uint8_t)((x->n - 12) >> 8);
        c[3] ^= (uint8_t)(x->n - 12);
        for (int k = 0; k < 4; k++) c[4 + k] ^= x->d[4 + k];
        for (size_t k = 12; k < x->n; k++) c[8 + k - 12] ^= x->d[k];
    }
    size_t tam = wrtc_be16(c + 2);
    if (tam > rp->n || tam + 12 > WRTC_FEC_PACKET_MAX) { r->ct.malformed++; return -1; }   /* reparo inconsistente */
    if (r->output_qtd == QUEUE_MAX) return 0;                   /* quem le esta atrasado: tenta depois */
    int s = (r->output_ini + r->output_qtd) % QUEUE_MAX;
    uint8_t* p = r->output[s];
    p[0] = (uint8_t)(0x80 | (c[0] & 0x3F));
    p[1] = c[1];
    wrtc_put_be16(p + 2, v[missing]);
    memcpy(p + 4, c + 4, 4);
    wrtc_put_be32(p + 8, r->ssrc_protected);
    memcpy(p + 12, c + 8, tam);
    r->output_n[s] = (uint16_t)(12 + tam);
    r->output_qtd++;
    store(r, p, 12 + tam);
    r->ct.recovered++;
    return 1;
}

/* Tenta todos os reparos pendentes ate nao haver progresso (2-D: um recuperado destrava outro). */
static void try_all(WrtcFecReceiver* r)
{
    int progress = 1;
    while (progress)
    {
        progress = 0;
        for (int i = 0; i < PENDING; i++)
        {
            if (!r->rep[i].has) continue;
            int t = try_recover(r, &r->rep[i]);
            if (t != 0) r->rep[i].has = 0;
            if (t == 1) progress = 1;
        }
    }
}

int wrtc_fec_receiver_media(WrtcFecReceiver* r, const uint8_t* p, size_t n)
{
    if (!r || !p) return WRTC_ERROR_ARGUMENT;
    if (n < 12 || (p[0] >> 6) != 2 || n > WRTC_FEC_PACKET_MAX) { r->ct.malformed++; return WRTC_ERROR_FORMAT; }
    if (wrtc_be32(p + 8) != r->ssrc_protected) { r->ct.ignored++; return WRTC_OK; }
    r->ct.media++;
    store(r, p, n);
    try_all(r);
    return WRTC_OK;
}

int wrtc_fec_receiver_repair(WrtcFecReceiver* r, const uint8_t* p, size_t n)
{
    if (!r || !p) return WRTC_ERROR_ARGUMENT;
    if (n < 28 || (p[0] >> 6) != 2 || (p[0] & 0x0F) != 1) { r->ct.malformed++; return WRTC_ERROR_FORMAT; }
    size_t off = 16;                                          /* cabecalho RTP e o CSRC */
    if (p[0] & 0x10) off = 20 + 4 * (size_t)wrtc_be16(p + 18);   /* extensao no reparo (o CRC do modo verificado) */
    if (n < off + 12 || n - off - 12 > WRTC_FEC_PACKET_MAX) { r->ct.malformed++; return WRTC_ERROR_FORMAT; }
    if (wrtc_be32(p + 8) != r->ssrc_fec || wrtc_be32(p + 12) != r->ssrc_protected) { r->ct.ignored++; return WRTC_OK; }
    const uint8_t* f = p + off;
    if ((f[0] >> 6) != 1 || f[10] == 0 || f[10] > WRTC_FEC_MAX_L || f[11] > WRTC_FEC_MAX_D) { r->ct.malformed++; return WRTC_ERROR_FORMAT; }
    r->ct.repairs++;
    Repair* rp = &r->rep[r->next_rep];
    if (rp->has) r->ct.unrecovered++;                       /* o mais velho sai sem ter servido */
    r->next_rep = (r->next_rep + 1) % PENDING;
    rp->has = 1;
    rp->sn = wrtc_be16(f + 8);
    rp->L = f[10];
    rp->D = f[11];
    rp->cab[0] = (uint8_t)(f[0] & 0x3F);
    rp->cab[1] = f[1];
    memcpy(rp->cab + 2, f + 2, 6);
    rp->n = (uint16_t)(n - off - 12);
    memcpy(rp->payload, f + 12, rp->n);
    try_all(r);
    return WRTC_OK;
}

int wrtc_fec_receiver_recovered(WrtcFecReceiver* r, uint8_t* buf, size_t cap)
{
    if (!r || !buf) return WRTC_ERROR_ARGUMENT;
    if (!r->output_qtd) return 0;
    int i = r->output_ini;
    if (r->output_n[i] > cap) return WRTC_ERROR_SHORT;
    memcpy(buf, r->output[i], r->output_n[i]);
    r->output_ini = (r->output_ini + 1) % QUEUE_MAX;
    r->output_qtd--;
    return r->output_n[i];
}
