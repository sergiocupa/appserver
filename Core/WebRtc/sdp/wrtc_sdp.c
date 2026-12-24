//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 2 (sdp): leitura e escrita do SDP do WebRTC (ver wrtc_sdp.h).

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "sdp/wrtc_sdp.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ utilitarios de texto */

/* Copia n bytes de src para dst (capacidade cap, com '\0'). Nao cabe = WRTC_ERROR_SUPPORT. */
static int copy(char* dst, size_t cap, const char* src, size_t n)
{
    if (n >= cap) return WRTC_ERROR_SUPPORT;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return WRTC_OK;
}

typedef struct { const char* p; const char* end; } Span;

static int empty(const Span* t) { return t->p >= t->end; }

static void skip_spaces(Span* t) { while (t->p < t->end && (*t->p == ' ' || *t->p == '\t')) t->p++; }

/* Proximo token separado por espaco. */
static int token(Span* t, Span* tok)
{
    skip_spaces(t);
    if (empty(t)) return 0;
    tok->p = t->p;
    while (t->p < t->end && *t->p != ' ' && *t->p != '\t') t->p++;
    tok->end = t->p;
    return 1;
}

static int equal(const Span* t, const char* s)
{
    size_t n = strlen(s);
    return (size_t)(t->end - t->p) == n && memcmp(t->p, s, n) == 0;
}

static int begin(const Span* t, const char* s)
{
    size_t n = strlen(s);
    return (size_t)(t->end - t->p) >= n && memcmp(t->p, s, n) == 0;
}

/* Inteiro sem sinal decimal que ocupa o trecho inteiro, ate max. */
static int number(const Span* t, uint64_t max, uint64_t* v)
{
    uint64_t x = 0;
    if (empty(t) || t->end - t->p > 20) return WRTC_ERROR_FORMAT;
    for (const char* p = t->p; p < t->end; p++)
    {
        if (*p < '0' || *p > '9') return WRTC_ERROR_FORMAT;
        uint64_t d = (uint64_t)(*p - '0');
        if (x > (max - d) / 10) return WRTC_ERROR_FORMAT;
        x = x * 10 + d;
    }
    *v = x;
    return WRTC_OK;
}

static int copy_span(char* dst, size_t cap, const Span* t)
{
    return copy(dst, cap, t->p, (size_t)(t->end - t->p));
}

/* ------------------------------------------------------------------ criacao */

static WrtcCounter g_alive = WRTC_COUNTER("WrtcSdp");

WrtcSdp* wrtc_sdp_create(void)
{
    WrtcSdp* s = (WrtcSdp*)wrtc_alloc_zero(sizeof(*s));
    if (!s) return NULL;
    s->medias = (WrtcSdpMedia*)wrtc_alloc_zero(sizeof(WrtcSdpMedia) * WRTC_SDP_MAX_MEDIAS);
    if (!s->medias) { wrtc_free(s); return NULL; }
    wrtc_counter_add(&g_alive);
    return s;
}

void wrtc_sdp_destroy(WrtcSdp* s)
{
    if (!s) return;
    wrtc_free(s->medias);
    wrtc_free(s);
    wrtc_counter_remove(&g_alive);
}

void wrtc_sdp_clear(WrtcSdp* s)
{
    if (!s) return;
    WrtcSdpMedia* m = s->medias;
    memset(m, 0, sizeof(WrtcSdpMedia) * WRTC_SDP_MAX_MEDIAS);
    memset(s, 0, sizeof(*s));
    s->medias = m;
}

static const char* name_type(WrtcSdpType t)
{
    return t == WRTC_SDP_AUDIO ? "audio" : t == WRTC_SDP_VIDEO ? "video" : t == WRTC_SDP_APPLICATION ? "application" : "";
}

WrtcSdpMedia* wrtc_sdp_new_media(WrtcSdp* s, WrtcSdpType type)
{
    if (!s || s->n_medias >= WRTC_SDP_MAX_MEDIAS) return NULL;
    WrtcSdpMedia* m = &s->medias[s->n_medias++];
    memset(m, 0, sizeof(*m));
    m->type = type;
    strcpy(m->type_text, name_type(type));
    m->port = 9;
    strcpy(m->protocol, type == WRTC_SDP_APPLICATION ? "UDP/DTLS/SCTP" : "UDP/TLS/RTP/SAVPF");
    if (type == WRTC_SDP_APPLICATION) strcpy(m->format_app, "webrtc-datachannel");
    return m;
}

WrtcSdpCodec* wrtc_sdp_new_codec(WrtcSdpMedia* m, uint8_t pt, const char* name, uint32_t clock_rate, uint8_t channels)
{
    if (!m || m->n_codecs >= WRTC_SDP_MAX_CODECS || pt > 127) return NULL;
    WrtcSdpCodec* c = &m->codecs[m->n_codecs++];
    memset(c, 0, sizeof(*c));
    c->pt = pt;
    if (name && copy(c->name, sizeof c->name, name, strlen(name)) != WRTC_OK) { m->n_codecs--; return NULL; }
    c->clock_rate = clock_rate;
    c->channels = channels;
    return c;
}

/* ------------------------------------------------------------------ consultas */

const WrtcSdpMedia* wrtc_sdp_media_by_mid(const WrtcSdp* s, const char* mid)
{
    if (!s || !mid) return NULL;
    for (int i = 0; i < s->n_medias; i++)
        if (strcmp(s->medias[i].mid, mid) == 0) return &s->medias[i];
    return NULL;
}

const WrtcSdpCodec* wrtc_sdp_codec_by_pt(const WrtcSdpMedia* m, uint8_t pt)
{
    if (!m) return NULL;
    for (int i = 0; i < m->n_codecs; i++)
        if (m->codecs[i].pt == pt) return &m->codecs[i];
    return NULL;
}

static WrtcSdpCodec* codec_mut(WrtcSdpMedia* m, uint8_t pt)
{
    return (WrtcSdpCodec*)wrtc_sdp_codec_by_pt(m, pt);
}

int wrtc_sdp_fmtp_value(const char* fmtp, const char* name, char* value, size_t cap)
{
    size_t nn;
    if (!fmtp || !name || !value || !cap) return WRTC_ERROR_ARGUMENT;
    nn = strlen(name);
    const char* p = fmtp;
    while (*p)
    {
        while (*p == ' ' || *p == ';') p++;
        const char* end = p;
        while (*end && *end != ';') end++;
        const char* igualp = memchr(p, '=', (size_t)(end - p));
        if (igualp && (size_t)(igualp - p) == nn && memcmp(p, name, nn) == 0)
            return copy(value, cap, igualp + 1, (size_t)(end - igualp - 1));
        p = end;
    }
    value[0] = '\0';
    return WRTC_ERROR;
}

int wrtc_sdp_rtx_for(const WrtcSdpMedia* m, uint8_t pt)
{
    char v[8];
    if (!m) return -1;
    for (int i = 0; i < m->n_codecs; i++)
    {
        const WrtcSdpCodec* c = &m->codecs[i];
        if (strcmp(c->name, "rtx") != 0) continue;
        uint64_t apt;
        Span t;
        if (wrtc_sdp_fmtp_value(c->fmtp, "apt", v, sizeof v) != WRTC_OK) continue;
        t.p = v; t.end = v + strlen(v);
        if (number(&t, 127, &apt) == WRTC_OK && apt == pt) return c->pt;
    }
    return -1;
}

int wrtc_sdp_codec_has_fb(const WrtcSdpCodec* c, const char* fb)
{
    if (!c || !fb) return 0;
    for (int i = 0; i < c->n_fb; i++) if (strcmp(c->fb[i], fb) == 0) return 1;
    return 0;
}

/* ------------------------------------------------------------------ candidato */

int wrtc_sdp_candidate_read(const char* line, WrtcSdpCandidate* c)
{
    Span t, k, v;
    uint64_t n;
    if (!line || !c) return WRTC_ERROR_ARGUMENT;
    memset(c, 0, sizeof(*c));
    c->generation = -1;
    t.p = line; t.end = line + strlen(line);
    while (t.end > t.p && (t.end[-1] == '\r' || t.end[-1] == '\n' || t.end[-1] == ' ')) t.end--;
    if (begin(&t, "a=")) t.p += 2;
    if (!begin(&t, "candidate:")) return WRTC_ERROR_FORMAT;
    t.p += 10;
    if (!token(&t, &k) || copy_span(c->foundation, sizeof c->foundation, &k)) return WRTC_ERROR_FORMAT;
    if (!token(&t, &k) || number(&k, 256, &n)) return WRTC_ERROR_FORMAT;
    c->component = (uint16_t)n;
    if (!token(&t, &k) || copy_span(c->transport, sizeof c->transport, &k)) return WRTC_ERROR_FORMAT;
    for (char* p = c->transport; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    if (!token(&t, &k) || number(&k, 0xFFFFFFFFu, &n)) return WRTC_ERROR_FORMAT;
    c->priority = (uint32_t)n;
    if (!token(&t, &k) || copy_span(c->address, sizeof c->address, &k)) return WRTC_ERROR_FORMAT;
    if (!token(&t, &k) || number(&k, 65535, &n)) return WRTC_ERROR_FORMAT;
    c->port = (uint16_t)n;
    if (!token(&t, &k) || !equal(&k, "typ") || !token(&t, &v) || copy_span(c->type, sizeof c->type, &v)) return WRTC_ERROR_FORMAT;
    /* extensoes em pares nome valor; as que nao usamos sao ignoradas */
    while (token(&t, &k))
    {
        if (!token(&t, &v)) return WRTC_ERROR_FORMAT;
        if (equal(&k, "raddr")) { if (copy_span(c->raddr, sizeof c->raddr, &v)) return WRTC_ERROR_FORMAT; }
        else if (equal(&k, "rport")) { if (number(&v, 65535, &n)) return WRTC_ERROR_FORMAT; c->rport = (uint16_t)n; }
        else if (equal(&k, "generation")) { if (number(&v, 0x7FFFFFFF, &n)) return WRTC_ERROR_FORMAT; c->generation = (int)n; }
    }
    return WRTC_OK;
}

int wrtc_sdp_candidate_write(const WrtcSdpCandidate* c, char* buf, size_t cap)
{
    int n;
    if (!c || !buf || !cap) return WRTC_ERROR_ARGUMENT;
    n = snprintf(buf, cap, "candidate:%s %u %s %u %s %u typ %s", c->foundation, c->component,
                 c->transport[0] ? c->transport : "udp", c->priority, c->address, c->port, c->type);
    if (n > 0 && (size_t)n < cap && c->raddr[0])
        n += snprintf(buf + n, cap - (size_t)n, " raddr %s rport %u", c->raddr, c->rport);
    if (n > 0 && (size_t)n < cap && c->generation >= 0)
        n += snprintf(buf + n, cap - (size_t)n, " generation %d", c->generation);
    return (n > 0 && (size_t)n < cap) ? n : WRTC_ERROR_SHORT;
}

/* ------------------------------------------------------------------ leitura */

static WrtcSdpSetup setup_de(const Span* v)
{
    if (equal(v, "actpass")) return WRTC_SDP_ACTPASS;
    if (equal(v, "active"))  return WRTC_SDP_ACTIVE;
    if (equal(v, "passive")) return WRTC_SDP_PASSIVE;
    return WRTC_SDP_SETUP_NONE;
}

/* Atributos de ICE/DTLS que valem tanto na sessao quanto na midia. 1 = tratou, 0 = nao e dele, <0 erro. */
static int attribute_transport(const Span* name, const Span* value, char* ufrag, char* pwd, int* trickle,
                               char* fp_alg, char* fp, WrtcSdpSetup* setup)
{
    Span v = *value, a, b;
    if (equal(name, "ice-ufrag")) return copy_span(ufrag, 64, &v) ? WRTC_ERROR_SUPPORT : 1;
    if (equal(name, "ice-pwd"))   return copy_span(pwd, 257, &v) ? WRTC_ERROR_SUPPORT : 1;
    if (equal(name, "ice-options"))
    {
        while (token(&v, &a)) if (equal(&a, "trickle")) *trickle = 1;
        return 1;
    }
    if (equal(name, "fingerprint"))
    {
        if (!token(&v, &a) || !token(&v, &b)) return WRTC_ERROR_FORMAT;
        if (copy_span(fp_alg, 16, &a) || copy_span(fp, 100, &b)) return WRTC_ERROR_SUPPORT;
        for (char* p = fp_alg; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
        return 1;
    }
    if (equal(name, "setup"))
    {
        *setup = setup_de(&v);
        return *setup == WRTC_SDP_SETUP_NONE ? WRTC_ERROR_FORMAT : 1;
    }
    return 0;
}

static int line_m(WrtcSdp* s, Span v, WrtcSdpMedia** current)
{
    Span type, port, proto, fmt;
    uint64_t n;
    if (!token(&v, &type) || !token(&v, &port) || !token(&v, &proto)) return WRTC_ERROR_FORMAT;
    WrtcSdpType t = equal(&type, "audio") ? WRTC_SDP_AUDIO : equal(&type, "video") ? WRTC_SDP_VIDEO :
                    equal(&type, "application") ? WRTC_SDP_APPLICATION : WRTC_SDP_OTHER;
    WrtcSdpMedia* m = wrtc_sdp_new_media(s, t);
    if (!m) return WRTC_ERROR_SUPPORT;
    if (copy_span(m->type_text, sizeof m->type_text, &type)) return WRTC_ERROR_SUPPORT;
    /* porta pode vir como "porta/quantidade" */
    Span p = port;
    const char* slash = memchr(p.p, '/', (size_t)(p.end - p.p));
    if (slash) p.end = slash;
    if (number(&p, 65535, &n)) return WRTC_ERROR_FORMAT;
    m->port = (uint16_t)n;
    if (copy_span(m->protocol, sizeof m->protocol, &proto)) return WRTC_ERROR_SUPPORT;
    m->format_app[0] = '\0';
    while (token(&v, &fmt))
    {
        if (t == WRTC_SDP_AUDIO || t == WRTC_SDP_VIDEO)
        {
            if (number(&fmt, 127, &n)) return WRTC_ERROR_FORMAT;
            if (wrtc_sdp_codec_by_pt(m, (uint8_t)n)) return WRTC_ERROR_FORMAT;      /* PT repetido */
            if (!wrtc_sdp_new_codec(m, (uint8_t)n, "", 0, 0)) return WRTC_ERROR_SUPPORT;
        }
        else if (!m->format_app[0])
        {
            if (copy_span(m->format_app, sizeof m->format_app, &fmt)) return WRTC_ERROR_SUPPORT;
        }
    }
    *current = m;
    return WRTC_OK;
}

static int attribute_media(WrtcSdpMedia* m, const Span* name, Span v)
{
    Span a, b;
    uint64_t n = 0;
    int r = attribute_transport(name, &v, m->ice_ufrag, m->ice_pwd, &m->ice_trickle, m->fp_alg, m->fp, &m->setup);
    if (r != 0) return r < 0 ? r : WRTC_OK;

    if (equal(name, "mid"))         return copy_span(m->mid, sizeof m->mid, &v);
    if (equal(name, "sendrecv"))    { m->direction = WRTC_SDP_SENDRECV; return WRTC_OK; }
    if (equal(name, "sendonly"))    { m->direction = WRTC_SDP_SENDONLY; return WRTC_OK; }
    if (equal(name, "recvonly"))    { m->direction = WRTC_SDP_RECVONLY; return WRTC_OK; }
    if (equal(name, "inactive"))    { m->direction = WRTC_SDP_INACTIVE; return WRTC_OK; }
    if (equal(name, "rtcp-mux"))    { m->rtcp_mux = 1; return WRTC_OK; }
    if (equal(name, "rtcp-rsize"))  { m->rtcp_rsize = 1; return WRTC_OK; }
    if (equal(name, "bundle-only")) { m->bundle_only = 1; return WRTC_OK; }
    if (equal(name, "end-of-candidates")) { m->end_of_candidates = 1; return WRTC_OK; }
    if (equal(name, "msid"))        return copy_span(m->msid, sizeof m->msid, &v);

    if (equal(name, "rtpmap"))
    {
        WrtcSdpCodec* c;
        if (!token(&v, &a) || number(&a, 127, &n) || !token(&v, &b)) return WRTC_ERROR_FORMAT;
        c = codec_mut(m, (uint8_t)n);
        if (!c) return WRTC_OK;                                    /* PT fora da linha m=: ignora */
        /* nome/relogio[/canais] */
        const char* b1 = memchr(b.p, '/', (size_t)(b.end - b.p));
        if (!b1) return WRTC_ERROR_FORMAT;
        if (copy(c->name, sizeof c->name, b.p, (size_t)(b1 - b.p))) return WRTC_ERROR_SUPPORT;
        Span rel; rel.p = b1 + 1; rel.end = b.end;
        const char* b2 = memchr(rel.p, '/', (size_t)(rel.end - rel.p));
        Span can; can.p = can.end = NULL;
        if (b2) { can.p = b2 + 1; can.end = rel.end; rel.end = b2; }
        if (number(&rel, 0xFFFFFFFFu, &n)) return WRTC_ERROR_FORMAT;
        c->clock_rate = (uint32_t)n;
        if (can.p) { if (number(&can, 255, &n)) return WRTC_ERROR_FORMAT; c->channels = (uint8_t)n; }
        return WRTC_OK;
    }
    if (equal(name, "fmtp"))
    {
        WrtcSdpCodec* c;
        if (!token(&v, &a) || number(&a, 127, &n)) return WRTC_ERROR_FORMAT;
        c = codec_mut(m, (uint8_t)n);
        if (!c) return WRTC_OK;
        skip_spaces(&v);
        if ((size_t)(v.end - v.p) >= sizeof c->fmtp)
        {
            /* fmtp que nao cabe: o codec sai da lista (ver codecs_ignorados), o resto segue */
            int i = (int)(c - m->codecs);
            memmove(&m->codecs[i], &m->codecs[i + 1], sizeof m->codecs[0] * (size_t)(m->n_codecs - i - 1));
            m->n_codecs--;
            m->codecs_ignored++;
            return WRTC_OK;
        }
        return copy_span(c->fmtp, sizeof c->fmtp, &v);
    }
    if (equal(name, "rtcp-fb"))
    {
        if (!token(&v, &a)) return WRTC_ERROR_FORMAT;
        skip_spaces(&v);
        if (empty(&v)) return WRTC_ERROR_FORMAT;
        int all = equal(&a, "*");
        if (!all && number(&a, 127, &n)) return WRTC_ERROR_FORMAT;
        for (int i = 0; i < m->n_codecs; i++)
        {
            WrtcSdpCodec* c = &m->codecs[i];
            if (!all && c->pt != n) continue;
            if (c->n_fb >= WRTC_SDP_MAX_FB) return WRTC_ERROR_SUPPORT;
            if (copy_span(c->fb[c->n_fb], sizeof c->fb[0], &v)) return WRTC_ERROR_SUPPORT;
            c->n_fb++;
        }
        return WRTC_OK;
    }
    if (equal(name, "extmap"))
    {
        if (!token(&v, &a) || !token(&v, &b)) return WRTC_ERROR_FORMAT;
        const char* slash = memchr(a.p, '/', (size_t)(a.end - a.p));       /* "id/direcao" */
        if (slash) a.end = slash;
        if (number(&a, 255, &n) || n == 0) return WRTC_ERROR_FORMAT;
        if (m->n_ext >= WRTC_SDP_MAX_EXT) return WRTC_ERROR_SUPPORT;
        m->ext[m->n_ext].id = (uint8_t)n;
        if (copy_span(m->ext[m->n_ext].uri, sizeof m->ext[0].uri, &b)) return WRTC_ERROR_SUPPORT;
        m->n_ext++;
        return WRTC_OK;
    }
    if (equal(name, "ssrc"))
    {
        WrtcSdpSsrc* x = NULL;
        if (!token(&v, &a) || number(&a, 0xFFFFFFFFu, &n)) return WRTC_ERROR_FORMAT;
        for (int i = 0; i < m->n_ssrc; i++) if (m->ssrc[i].ssrc == n) x = &m->ssrc[i];
        if (!x)
        {
            if (m->n_ssrc >= WRTC_SDP_MAX_SSRC) return WRTC_ERROR_SUPPORT;
            x = &m->ssrc[m->n_ssrc++];
            memset(x, 0, sizeof(*x));
            x->ssrc = (uint32_t)n;
        }
        skip_spaces(&v);
        if (begin(&v, "cname:")) { v.p += 6; return copy_span(x->cname, sizeof x->cname, &v); }
        if (begin(&v, "msid:"))  { v.p += 5; return copy_span(x->msid, sizeof x->msid, &v); }
        return WRTC_OK;
    }
    if (equal(name, "ssrc-group"))
    {
        if (m->n_groups >= WRTC_SDP_MAX_GROUPS) return WRTC_ERROR_SUPPORT;
        WrtcSdpSsrcGroup* g = &m->groups[m->n_groups];
        memset(g, 0, sizeof(*g));
        if (!token(&v, &a) || copy_span(g->semantics, sizeof g->semantics, &a)) return WRTC_ERROR_FORMAT;
        while (token(&v, &b))
        {
            if (g->n >= 4) return WRTC_ERROR_SUPPORT;
            if (number(&b, 0xFFFFFFFFu, &n)) return WRTC_ERROR_FORMAT;
            g->ssrcs[g->n++] = (uint32_t)n;
        }
        m->n_groups++;
        return WRTC_OK;
    }
    if (equal(name, "sctp-port"))        { if (number(&v, 65535, &n)) return WRTC_ERROR_FORMAT; m->sctp_port = (uint16_t)n; return WRTC_OK; }
    if (equal(name, "max-message-size")) { if (number(&v, 0xFFFFFFFFu, &n)) return WRTC_ERROR_FORMAT; m->max_message = (uint32_t)n; return WRTC_OK; }
    if (equal(name, "candidate"))
    {
        char buf[WRTC_SDP_MAX_LINE + 16];
        WrtcSdpCandidate c;
        snprintf(buf, sizeof buf, "candidate:%.*s", (int)(v.end - v.p), v.p);
        int r2 = wrtc_sdp_candidate_read(buf, &c);
        if (r2 != WRTC_OK) return r2;                 /* malformado continua recusando */
        if (m->n_candidates >= WRTC_SDP_MAX_CANDIDATES) { m->candidates_ignored++; return WRTC_OK; }
        m->candidates[m->n_candidates++] = c;
        return WRTC_OK;
    }
    return WRTC_OK;     /* atributo que nao usamos */
}

static int attribute_session(WrtcSdp* s, const Span* name, Span v)
{
    Span a;
    int r = attribute_transport(name, &v, s->ice_ufrag, s->ice_pwd, &s->ice_trickle, s->fp_alg, s->fp, &s->setup);
    if (r != 0) return r < 0 ? r : WRTC_OK;
    if (equal(name, "ice-lite"))           { s->ice_lite = 1; return WRTC_OK; }
    if (equal(name, "extmap-allow-mixed")) { s->extmap_allow_mixed = 1; return WRTC_OK; }
    if (equal(name, "group"))
    {
        if (!token(&v, &a)) return WRTC_ERROR_FORMAT;
        if (!equal(&a, "BUNDLE")) return WRTC_OK;
        s->n_bundle = 0;
        while (token(&v, &a))
        {
            if (s->n_bundle >= WRTC_SDP_MAX_MEDIAS) return WRTC_ERROR_SUPPORT;
            if (copy_span(s->bundle[s->n_bundle], sizeof s->bundle[0], &a)) return WRTC_ERROR_SUPPORT;
            s->n_bundle++;
        }
        return WRTC_OK;
    }
    return WRTC_OK;
}

int wrtc_sdp_read(WrtcSdp* s, const char* text, size_t n)
{
    WrtcSdpMedia* current = NULL;
    const char* p = text;
    const char* end = text + n;
    int first = 1;
    if (!s || !text) return WRTC_ERROR_ARGUMENT;
    wrtc_sdp_clear(s);

    while (p < end)
    {
        const char* nl = memchr(p, '\n', (size_t)(end - p));
        const char* fl = nl ? nl : end;
        Span line; line.p = p; line.end = fl;
        if (line.end > line.p && line.end[-1] == '\r') line.end--;
        p = nl ? nl + 1 : end;
        if (line.end - line.p > WRTC_SDP_MAX_LINE) return WRTC_ERROR_SUPPORT;
        if (empty(&line)) continue;
        if (line.end - line.p < 2 || line.p[1] != '=' || line.p[0] < 'a' || line.p[0] > 'z') return WRTC_ERROR_FORMAT;
        char type = line.p[0];
        Span v; v.p = line.p + 2; v.end = line.end;

        if (first)
        {
            if (type != 'v' || !equal(&v, "0")) return WRTC_ERROR_FORMAT;
            first = 0;
            continue;
        }
        if (type == 'o' && !current)
        {
            Span user, id, ver;
            uint64_t x;
            if (!token(&v, &user) || !token(&v, &id) || !token(&v, &ver)) return WRTC_ERROR_FORMAT;
            if (number(&id, UINT64_MAX, &x)) return WRTC_ERROR_FORMAT;
            s->session_id = x;
            if (number(&ver, UINT64_MAX, &x)) return WRTC_ERROR_FORMAT;
            s->session_version = x;
            continue;
        }
        if (type == 'm')
        {
            int r = line_m(s, v, &current);
            if (r) return r;
            continue;
        }
        if (type != 'a') continue;                               /* s=, t=, c=, b=: nao usamos */
        Span name; name.p = v.p;
        const char* two = memchr(v.p, ':', (size_t)(v.end - v.p));
        name.end = two ? two : v.end;
        Span value; value.p = two ? two + 1 : v.end; value.end = v.end;
        int r = current ? attribute_media(current, &name, value) : attribute_session(s, &name, value);
        if (r) return r;
    }
    if (first) return WRTC_ERROR_FORMAT;

    /* padroes de sessao para as midias que nao trazem os seus */
    for (int i = 0; i < s->n_medias; i++)
    {
        WrtcSdpMedia* m = &s->medias[i];
        if (!m->ice_ufrag[0]) strcpy(m->ice_ufrag, s->ice_ufrag);
        if (!m->ice_pwd[0])   strcpy(m->ice_pwd, s->ice_pwd);
        if (!m->fp[0])        { strcpy(m->fp_alg, s->fp_alg); strcpy(m->fp, s->fp); }
        if (m->setup == WRTC_SDP_SETUP_NONE) m->setup = s->setup;
        if (s->ice_trickle) m->ice_trickle = 1;
    }
    return WRTC_OK;
}

/* ------------------------------------------------------------------ escrita */

typedef struct { char* p; size_t cap, n; int error; } Output;

static void ap(Output* o, const char* fmt, ...)
{
    va_list va;
    if (o->error) return;
    va_start(va, fmt);
    int k = vsnprintf(o->p + o->n, o->cap - o->n, fmt, va);
    va_end(va);
    if (k < 0 || (size_t)k >= o->cap - o->n) { o->error = WRTC_ERROR_SHORT; return; }
    o->n += (size_t)k;
}

static const char* text_setup(WrtcSdpSetup s)
{
    return s == WRTC_SDP_ACTPASS ? "actpass" : s == WRTC_SDP_ACTIVE ? "active" : s == WRTC_SDP_PASSIVE ? "passive" : NULL;
}

static const char* text_direction(WrtcSdpDirection d)
{
    return d == WRTC_SDP_SENDONLY ? "sendonly" : d == WRTC_SDP_RECVONLY ? "recvonly" : d == WRTC_SDP_INACTIVE ? "inactive" : "sendrecv";
}

int wrtc_sdp_write(const WrtcSdp* s, char* buf, size_t cap)
{
    Output o;
    char cand[512];
    if (!s || !buf || cap < 2) return WRTC_ERROR_ARGUMENT;
    o.p = buf; o.cap = cap; o.n = 0; o.error = 0;
    buf[0] = '\0';

    ap(&o, "v=0\r\no=- %llu %llu IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n", (unsigned long long)s->session_id, (unsigned long long)s->session_version);
    if (s->n_bundle)
    {
        ap(&o, "a=group:BUNDLE");
        for (int i = 0; i < s->n_bundle; i++) ap(&o, " %s", s->bundle[i]);
        ap(&o, "\r\n");
    }
    if (s->extmap_allow_mixed) ap(&o, "a=extmap-allow-mixed\r\n");
    ap(&o, "a=msid-semantic: WMS\r\n");
    if (s->ice_lite) ap(&o, "a=ice-lite\r\n");

    for (int i = 0; i < s->n_medias; i++)
    {
        const WrtcSdpMedia* m = &s->medias[i];
        int rtp = m->type == WRTC_SDP_AUDIO || m->type == WRTC_SDP_VIDEO;
        ap(&o, "m=%s %u %s", m->type_text, m->port, m->protocol);
        if (rtp) for (int k = 0; k < m->n_codecs; k++) ap(&o, " %u", m->codecs[k].pt);
        else if (m->format_app[0]) ap(&o, " %s", m->format_app);
        ap(&o, "\r\nc=IN IP4 0.0.0.0\r\n");
        if (rtp) ap(&o, "a=rtcp:9 IN IP4 0.0.0.0\r\n");
        for (int k = 0; k < m->n_candidates; k++)
        {
            if (wrtc_sdp_candidate_write(&m->candidates[k], cand, sizeof cand) < 0) return WRTC_ERROR_FORMAT;
            ap(&o, "a=%s\r\n", cand);
        }
        if (m->ice_ufrag[0]) ap(&o, "a=ice-ufrag:%s\r\n", m->ice_ufrag);
        if (m->ice_pwd[0])   ap(&o, "a=ice-pwd:%s\r\n", m->ice_pwd);
        if (m->ice_trickle)  ap(&o, "a=ice-options:trickle\r\n");
        if (m->fp[0])        ap(&o, "a=fingerprint:%s %s\r\n", m->fp_alg[0] ? m->fp_alg : "sha-256", m->fp);
        if (text_setup(m->setup)) ap(&o, "a=setup:%s\r\n", text_setup(m->setup));
        if (m->mid[0])       ap(&o, "a=mid:%s\r\n", m->mid);
        if (m->bundle_only)  ap(&o, "a=bundle-only\r\n");
        for (int k = 0; k < m->n_ext; k++) ap(&o, "a=extmap:%u %s\r\n", m->ext[k].id, m->ext[k].uri);
        if (rtp)
        {
            ap(&o, "a=%s\r\n", text_direction(m->direction));
            if (m->msid[0]) ap(&o, "a=msid:%s\r\n", m->msid);
            if (m->rtcp_mux) ap(&o, "a=rtcp-mux\r\n");
            if (m->rtcp_rsize) ap(&o, "a=rtcp-rsize\r\n");
            for (int k = 0; k < m->n_codecs; k++)
            {
                const WrtcSdpCodec* c = &m->codecs[k];
                if (c->name[0])
                {
                    if (c->channels) ap(&o, "a=rtpmap:%u %s/%u/%u\r\n", c->pt, c->name, c->clock_rate, c->channels);
                    else           ap(&o, "a=rtpmap:%u %s/%u\r\n", c->pt, c->name, c->clock_rate);
                }
                for (int f = 0; f < c->n_fb; f++) ap(&o, "a=rtcp-fb:%u %s\r\n", c->pt, c->fb[f]);
                if (c->fmtp[0]) ap(&o, "a=fmtp:%u %s\r\n", c->pt, c->fmtp);
            }
            for (int g = 0; g < m->n_groups; g++)
            {
                ap(&o, "a=ssrc-group:%s", m->groups[g].semantics);
                for (int k = 0; k < m->groups[g].n; k++) ap(&o, " %u", m->groups[g].ssrcs[k]);
                ap(&o, "\r\n");
            }
            for (int k = 0; k < m->n_ssrc; k++)
            {
                if (m->ssrc[k].cname[0]) ap(&o, "a=ssrc:%u cname:%s\r\n", m->ssrc[k].ssrc, m->ssrc[k].cname);
                if (m->ssrc[k].msid[0])  ap(&o, "a=ssrc:%u msid:%s\r\n", m->ssrc[k].ssrc, m->ssrc[k].msid);
            }
        }
        else
        {
            if (m->sctp_port)   ap(&o, "a=sctp-port:%u\r\n", m->sctp_port);
            if (m->max_message) ap(&o, "a=max-message-size:%u\r\n", m->max_message);
        }
        if (m->end_of_candidates) ap(&o, "a=end-of-candidates\r\n");
    }
    return o.error ? o.error : (int)o.n;
}

/* ------------------------------------------------------------------ H.264 */

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int wrtc_sdp_h264_profile(const char* fmtp, WrtcH264Profile* p)
{
    char v[16];
    if (!fmtp || !p) return WRTC_ERROR_ARGUMENT;
    memset(p, 0, sizeof(*p));
    /* sem profile-level-id o padrao do RFC 6184 e 42000A (Baseline 1.0) */
    if (wrtc_sdp_fmtp_value(fmtp, "profile-level-id", v, sizeof v) != WRTC_OK) strcpy(v, "42000a");
    if (strlen(v) != 6) return WRTC_ERROR_FORMAT;
    uint8_t b[3];
    for (int i = 0; i < 3; i++)
    {
        int h = hex_digit(v[2 * i]), l = hex_digit(v[2 * i + 1]);
        if (h < 0 || l < 0) return WRTC_ERROR_FORMAT;
        b[i] = (uint8_t)(h * 16 + l);
    }
    p->profile_idc = b[0]; p->profile_iop = b[1]; p->level_idc = b[2];
    if (wrtc_sdp_fmtp_value(fmtp, "packetization-mode", v, sizeof v) == WRTC_OK) p->packetization_mode = (int)strtol(v, NULL, 10);
    if (wrtc_sdp_fmtp_value(fmtp, "level-asymmetry-allowed", v, sizeof v) == WRTC_OK) p->level_asymmetry = strcmp(v, "1") == 0;
    return WRTC_OK;
}

/* Classificacao do perfil (como o libwebrtc faz, pela tabela de profile_idc e constraint flags). */
enum { PROFILE_UNKNOWN, PROFILE_CB, PROFILE_BASELINE, PROFILE_MAIN, PROFILE_CONSTRAINED_HIGH, PROFILE_HIGH, PROFILE_PREDICTIVE_HIGH_444 };

static int classify(const WrtcH264Profile* p)
{
    uint8_t idc = p->profile_idc, iop = p->profile_iop;
    if (idc == 0x42) return (iop & 0x40) ? PROFILE_CB : PROFILE_BASELINE;
    if (idc == 0x4D) return (iop & 0x80) ? PROFILE_CB : PROFILE_MAIN;
    if (idc == 0x58) return (iop & 0xC0) == 0xC0 ? PROFILE_CB : (iop & 0x80) ? PROFILE_BASELINE : PROFILE_UNKNOWN;
    if (idc == 0x64) return (iop & 0x0C) == 0x0C ? PROFILE_CONSTRAINED_HIGH : PROFILE_HIGH;
    if (idc == 0xF4) return PROFILE_PREDICTIVE_HIGH_444;
    return PROFILE_UNKNOWN;
}

int wrtc_h264_constrained_baseline(const WrtcH264Profile* p)
{
    return p && classify(p) == PROFILE_CB;
}

int wrtc_h264_compatible(const WrtcH264Profile* a, const WrtcH264Profile* b)
{
    if (!a || !b) return 0;
    int ca = classify(a), cb = classify(b);
    return ca != PROFILE_UNKNOWN && ca == cb && a->packetization_mode == b->packetization_mode;
}
