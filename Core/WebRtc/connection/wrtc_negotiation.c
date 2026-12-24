//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (conexao): negociacao oferta/resposta. Ver o .h.

#include "connection/wrtc_negotiation.h"
#include "crypto/wrtc_crypto.h"
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ capacidades */

typedef struct Cap
{
    WrtcSdpType type;
    WrtcFormat f;
    const char* name;
    uint32_t    clock_rate;
    uint8_t     channels;
    uint8_t     pt, pt_rtx;
    const char* fmtp;
} Cap;

/* Ordem padrao da oferta: H.264 primeiro (e o que o resto do servidor converte e grava). */
static const Cap CAPS[] = {
    { WRTC_SDP_VIDEO, WRTC_FMT_H264, "H264", 90000, 0, 102, 103, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f" },
    { WRTC_SDP_VIDEO, WRTC_FMT_VP8,  "VP8",  90000, 0, 96,  97,  "" },
    { WRTC_SDP_VIDEO, WRTC_FMT_VP9,  "VP9",  90000, 0, 98,  99,  "profile-id=0" },
    { WRTC_SDP_VIDEO, WRTC_FMT_AV1,  "AV1",  90000, 0, 45,  46,  "" },
    { WRTC_SDP_VIDEO, WRTC_FMT_H265, "H265", 90000, 0, 49,  50,  "" },
    { WRTC_SDP_AUDIO, WRTC_FMT_OPUS, "opus", 48000, 2, 111, 0,   "minptime=10;useinbandfec=1" },
    { WRTC_SDP_AUDIO, WRTC_FMT_G711, "PCMU", 8000,  0, 0,   0,   "" },
    { WRTC_SDP_AUDIO, WRTC_FMT_G711, "PCMA", 8000,  0, 8,   0,   "" },
};
#define N_CAPS ((int)(sizeof CAPS / sizeof CAPS[0]))
#define EXT_ID_MID  1
#define EXT_ID_TWCC 3
#define SCTP_PORT  5000
#define MAX_MESSAGE 262144u

static int equal_ci(const char* a, const char* b)
{
    for (; *a && *b; a++, b++)
    {
        char x = *a, y = *b;
        if (x >= 'A' && x <= 'Z') x = (char)(x + 32);
        if (y >= 'A' && y <= 'Z') y = (char)(y + 32);
        if (x != y) return 0;
    }
    return *a == *b;
}

static void copy(char* d, size_t cap, const char* s)
{
    size_t n = s ? strlen(s) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(d, s, n);
    d[n] = 0;
}

WrtcFormat wrtc_neg_format(const char* name)
{
    if (!name) return (WrtcFormat)0;
    if (equal_ci(name, "H264")) return WRTC_FMT_H264;
    if (equal_ci(name, "H265") || equal_ci(name, "HEVC")) return WRTC_FMT_H265;
    if (equal_ci(name, "VP8")) return WRTC_FMT_VP8;
    if (equal_ci(name, "VP9")) return WRTC_FMT_VP9;
    if (equal_ci(name, "AV1")) return WRTC_FMT_AV1;
    if (equal_ci(name, "opus")) return WRTC_FMT_OPUS;
    if (equal_ci(name, "PCMU") || equal_ci(name, "PCMA")) return WRTC_FMT_G711;
    return (WrtcFormat)0;
}

static uint32_t ssrc_new(const WrtcNegotiation* n)
{
    for (;;)
    {
        uint32_t s = wrtc_random_u32();
        int used = s == 0;
        for (int i = 0; i < n->n_tracks && !used; i++) used = n->tracks[i].ssrc == s || n->tracks[i].ssrc_rtx == s;
        if (!used) return s;
    }
}

/* ------------------------------------------------------------------ inicio e trilhas */

void wrtc_neg_init(WrtcNegotiation* n, const char* ufrag, const char* pwd, const char* fingerprint, const char* cname)
{
    if (!n) return;
    memset(n, 0, sizeof *n);
    copy(n->ufrag, sizeof n->ufrag, ufrag);
    copy(n->pwd, sizeof n->pwd, pwd);
    copy(n->fp, sizeof n->fp, fingerprint);
    copy(n->cname, sizeof n->cname, cname);
    n->dtls_client = -1;
    wrtc_random(&n->session, sizeof n->session);
    n->session &= 0x3FFFFFFFFFFFFFFFull;                       /* positivo em 63 bits, como pedem os leitores */
    n->version = 1;
}

static int format_do_type(WrtcSdpType t, WrtcFormat f)
{
    int video = wrtc_format_video(f);
    return f && ((t == WRTC_SDP_VIDEO && video) || (t == WRTC_SDP_AUDIO && !video));
}

int wrtc_neg_track(WrtcNegotiation* n, WrtcSdpType type, WrtcSdpDirection wanted, const WrtcFormat* formats, int n_formats,
                    const char* stream, const char* id)
{
    if (!n || (type != WRTC_SDP_AUDIO && type != WRTC_SDP_VIDEO) || wanted == WRTC_SDP_INACTIVE || n_formats < 0 || n_formats > WRTC_NEG_MAX_FORMATS
        || (n_formats && !formats))
        return WRTC_ERROR_ARGUMENT;
    if (n->negotiated || n->state != WRTC_JSEP_STABLE) return WRTC_ERROR_STATE;
    if (n->n_tracks == WRTC_NEG_MAX_TRACKS) return WRTC_ERROR_MEMORY;
    for (int i = 0; i < n_formats; i++) if (!format_do_type(type, formats[i])) return WRTC_ERROR_ARGUMENT;
    int k = n->n_tracks;
    WrtcNegTrack* t = &n->tracks[k];
    memset(t, 0, sizeof *t);
    t->type = type;
    t->wanted = wanted;
    t->n_formats = n_formats;
    for (int i = 0; i < n_formats; i++) t->formats[i] = formats[i];
    t->ssrc = ssrc_new(n);
    n->n_tracks++;                                           /* conta antes: o RTX nao repete o SSRC de midia */
    if (type == WRTC_SDP_VIDEO) t->ssrc_rtx = ssrc_new(n);
    copy(t->stream, sizeof t->stream, stream && *stream ? stream : "wrtc");
    if (id && *id) copy(t->id, sizeof t->id, id);
    else snprintf(t->id, sizeof t->id, "trilha%d", k);
    return k;
}

int wrtc_neg_track_variant(WrtcNegotiation* n, int k, uint8_t h264_profile, uint8_t opus_stereo, uint8_t g711_lei_a)
{
    if (!n || k < 0 || k >= n->n_tracks) return WRTC_ERROR_ARGUMENT;
    if (h264_profile && h264_profile != 0x42 && h264_profile != 0x4D && h264_profile != 0x64) return WRTC_ERROR_SUPPORT;
    if (n->negotiated || n->state != WRTC_JSEP_STABLE) return WRTC_ERROR_STATE;
    WrtcNegTrack* t = &n->tracks[k];
    t->h264_profile = h264_profile;
    t->opus_stereo = opus_stereo ? 1 : 0;
    t->g711_lei_a = g711_lei_a ? 1 : 0;
    return WRTC_OK;
}

int wrtc_neg_data(WrtcNegotiation* n)
{
    if (!n) return WRTC_ERROR_ARGUMENT;
    if (n->negotiated || n->state != WRTC_JSEP_STABLE) return n->wants_data || n->data ? WRTC_OK : WRTC_ERROR_STATE;
    n->wants_data = 1;
    return WRTC_OK;
}

int wrtc_neg_track_by_mid(const WrtcNegotiation* n, const char* mid)
{
    if (!n || !mid || !*mid) return -1;
    for (int i = 0; i < n->n_tracks; i++) if (!strcmp(n->tracks[i].mid, mid)) return i;
    return -1;
}

/* ------------------------------------------------------------------ montagem */

static int wants_send(WrtcSdpDirection d) { return d == WRTC_SDP_SENDRECV || d == WRTC_SDP_SENDONLY; }
static int wants_receive(WrtcSdpDirection d) { return d == WRTC_SDP_SENDRECV || d == WRTC_SDP_RECVONLY; }

static WrtcSdpDirection direction_de(int do_send, int receive)
{
    return do_send && receive ? WRTC_SDP_SENDRECV : do_send ? WRTC_SDP_SENDONLY : receive ? WRTC_SDP_RECVONLY : WRTC_SDP_INACTIVE;
}

/* A direcao negociada: mandamos se queremos e o outro lado recebe; recebemos se queremos e ele manda. */
static void combine_direction(WrtcNegTrack* t, WrtcSdpDirection do_other)
{
    t->do_send = wants_send(t->wanted) && wants_receive(do_other);
    t->receive = wants_receive(t->wanted) && wants_send(do_other);
    t->direction = direction_de(t->do_send, t->receive);
}

static void transport(const WrtcNegotiation* n, WrtcSdpMedia* m, WrtcSdpSetup setup)
{
    copy(m->ice_ufrag, sizeof m->ice_ufrag, n->ufrag);
    copy(m->ice_pwd, sizeof m->ice_pwd, n->pwd);
    m->ice_trickle = 1;
    copy(m->fp_alg, sizeof m->fp_alg, "sha-256");
    copy(m->fp, sizeof m->fp, n->fp);
    m->setup = setup;
    if (m->type != WRTC_SDP_APPLICATION) { m->rtcp_mux = 1; m->rtcp_rsize = 1; }
}

static void put_fb(WrtcSdpCodec* c, const char* fb)
{
    if (c->n_fb < WRTC_SDP_MAX_FB) copy(c->fb[c->n_fb++], sizeof c->fb[0], fb);
}

static int put_codec(WrtcSdpMedia* m, const WrtcCodecNeg* k)
{
    WrtcSdpCodec* c = wrtc_sdp_new_codec(m, k->pt, k->name, k->clock_rate, k->channels);
    if (!c) return WRTC_ERROR_SUPPORT;
    copy(c->fmtp, sizeof c->fmtp, k->fmtp);
    if (k->remb) put_fb(c, "goog-remb");
    if (k->twcc) put_fb(c, "transport-cc");
    if (k->fir) put_fb(c, "ccm fir");
    if (k->nack) put_fb(c, "nack");
    if (k->pli) put_fb(c, "nack pli");
    if (k->pt_rtx)
    {
        WrtcSdpCodec* r = wrtc_sdp_new_codec(m, k->pt_rtx, "rtx", k->clock_rate, 0);
        if (!r) return WRTC_ERROR_SUPPORT;
        snprintf(r->fmtp, sizeof r->fmtp, "apt=%u", k->pt);
    }
    return WRTC_OK;
}

static void codec_da_cap(const Cap* c, WrtcCodecNeg* k)
{
    memset(k, 0, sizeof *k);
    k->format = c->f;
    copy(k->name, sizeof k->name, c->name);
    k->pt = c->pt;
    k->pt_rtx = c->pt_rtx;
    k->clock_rate = c->clock_rate;
    k->channels = c->channels;
    copy(k->fmtp, sizeof k->fmtp, c->fmtp);
    k->twcc = 1;
    if (c->type == WRTC_SDP_VIDEO) { k->nack = k->pli = k->fir = 1; }
}

/* A variante da trilha no fmtp do codec: o perfil do H.264 que oferecemos e o estereo do Opus
 * (stereo=1: queremos receber estereo; sprop-stereo=1: mandamos estereo -- RFC 7587 7.1). */
static void apply_variant(const WrtcNegTrack* t, WrtcCodecNeg* k, int offer)
{
    if (k->format == WRTC_FMT_H264 && t->h264_profile && offer)
        snprintf(k->fmtp, sizeof k->fmtp, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=%02x001f", t->h264_profile);
    if (k->format == WRTC_FMT_OPUS && t->opus_stereo && !strstr(k->fmtp, "stereo="))
    {
        size_t n = strlen(k->fmtp);
        snprintf(k->fmtp + n, sizeof k->fmtp - n, "%sstereo=1;sprop-stereo=1", n ? ";" : "");
    }
}

/* O codec oferecido e a variante pedida pela trilha? (sem variante: qualquer um serve) */
static int da_variant(const WrtcNegTrack* t, const WrtcSdpCodec* c, WrtcFormat f)
{
    if (f == WRTC_FMT_H264 && t->h264_profile)
    {
        WrtcH264Profile p;
        if (wrtc_sdp_h264_profile(c->fmtp, &p) != WRTC_OK || p.profile_idc != t->h264_profile) return 0;
        return t->h264_profile != 0x42 || !wrtc_h264_constrained_baseline(&p);
    }
    if (f == WRTC_FMT_G711) return equal_ci(c->name, t->g711_lei_a ? "PCMA" : "PCMU");
    return 1;
}

/* As linhas de SSRC e o msid de quem manda. */
static void put_ssrc(const WrtcNegotiation* n, const WrtcNegTrack* t, WrtcSdpMedia* m, int with_rtx)
{
    char msid[sizeof m->msid];
    snprintf(msid, sizeof msid, "%s %s", t->stream, t->id);
    copy(m->msid, sizeof m->msid, msid);
    m->n_ssrc = 0;
    m->ssrc[m->n_ssrc].ssrc = t->ssrc;
    copy(m->ssrc[m->n_ssrc].cname, sizeof m->ssrc[0].cname, n->cname);
    copy(m->ssrc[m->n_ssrc].msid, sizeof m->ssrc[0].msid, msid);
    m->n_ssrc++;
    if (with_rtx && t->ssrc_rtx)
    {
        m->ssrc[m->n_ssrc].ssrc = t->ssrc_rtx;
        copy(m->ssrc[m->n_ssrc].cname, sizeof m->ssrc[0].cname, n->cname);
        copy(m->ssrc[m->n_ssrc].msid, sizeof m->ssrc[0].msid, msid);
        m->n_ssrc++;
        m->n_groups = 1;
        copy(m->groups[0].semantics, sizeof m->groups[0].semantics, "FID");
        m->groups[0].n = 2;
        m->groups[0].ssrcs[0] = t->ssrc;
        m->groups[0].ssrcs[1] = t->ssrc_rtx;
    }
}

static void put_ext(WrtcSdpMedia* m, uint8_t id_mid, uint8_t id_twcc)
{
    if (id_mid && m->n_ext < WRTC_SDP_MAX_EXT) { m->ext[m->n_ext].id = id_mid; copy(m->ext[m->n_ext].uri, sizeof m->ext[0].uri, WRTC_EXT_MID); m->n_ext++; }
    if (id_twcc && m->n_ext < WRTC_SDP_MAX_EXT) { m->ext[m->n_ext].id = id_twcc; copy(m->ext[m->n_ext].uri, sizeof m->ext[0].uri, WRTC_EXT_TWCC); m->n_ext++; }
}

static void put_candidates(WrtcSdpMedia* m, const WrtcSdpCandidate* cand, int n_cand, int end)
{
    for (int i = 0; i < n_cand && m->n_candidates < WRTC_SDP_MAX_CANDIDATES; i++) m->candidates[m->n_candidates++] = cand[i];
    m->end_of_candidates = end;
}

static int put_bundle(WrtcSdp* s, const char* mid)
{
    if (s->n_bundle >= WRTC_SDP_MAX_MEDIAS) return WRTC_ERROR_SUPPORT;
    copy(s->bundle[s->n_bundle++], sizeof s->bundle[0], mid);
    return WRTC_OK;
}

static void register_section(WrtcNegotiation* n, const WrtcSdpMedia* m, int track)
{
    if (n->n_sections >= WRTC_SDP_MAX_MEDIAS) return;
    WrtcNegSection* x = &n->sections[n->n_sections++];
    memset(x, 0, sizeof *x);
    x->track = track;
    x->type = m->type;
    copy(x->type_text, sizeof x->type_text, m->type_text);
    copy(x->protocol, sizeof x->protocol, m->protocol);
    copy(x->format_app, sizeof x->format_app, m->format_app);
    copy(x->mid, sizeof x->mid, m->mid);
    x->pt = m->n_codecs ? m->codecs[0].pt : 0;
}

int wrtc_neg_restart_ice(WrtcNegotiation* n, const char* ufrag, const char* pwd)
{
    if (!n || !ufrag || !pwd) return WRTC_ERROR_ARGUMENT;
    size_t nu = strlen(ufrag), np = strlen(pwd);
    if (nu < 4 || np < 22) return WRTC_ERROR_FORMAT;
    if (nu >= sizeof n->ufrag || np >= sizeof n->pwd) return WRTC_ERROR_SUPPORT;
    if (!n->negotiated || (n->state != WRTC_JSEP_STABLE && n->state != WRTC_JSEP_REMOTE_OFFER)) return WRTC_ERROR_STATE;
    if (!strcmp(n->ufrag, ufrag) || !strcmp(n->pwd, pwd)) return WRTC_ERROR_ARGUMENT;
    copy(n->ufrag, sizeof n->ufrag, ufrag);
    copy(n->pwd, sizeof n->pwd, pwd);
    n->missing_local_cred = 0;
    n->restart_ice = n->state == WRTC_JSEP_STABLE;
    return WRTC_OK;
}

static int build_sections(WrtcNegotiation* n, WrtcSdpSetup setup, const WrtcSdpCandidate* cand, int n_cand, int end, WrtcSdp* s)
{
    wrtc_sdp_clear(s);
    s->session_id = n->session;
    s->session_version = n->version++;
    int first = -1;
    for (int i = 0; i < n->n_sections; i++)
    {
        const WrtcNegSection* x = &n->sections[i];
        WrtcSdpMedia* m = wrtc_sdp_new_media(s, x->type);
        if (!m) return WRTC_ERROR_SUPPORT;
        copy(m->type_text, sizeof m->type_text, x->type_text);
        copy(m->protocol, sizeof m->protocol, x->protocol);
        copy(m->format_app, sizeof m->format_app, x->format_app);
        copy(m->mid, sizeof m->mid, x->mid);
        if (x->track == -1)
        {
            /* recusada: porta 0, com um tipo de carga da oferta para a linha m= ficar valida */
            m->port = 0;
            if (x->type == WRTC_SDP_AUDIO || x->type == WRTC_SDP_VIDEO) wrtc_sdp_new_codec(m, x->pt, NULL, 0, 0);
            continue;
        }
        transport(n, m, setup);
        if (x->track == -2)
        {
            m->sctp_port = SCTP_PORT;
            m->max_message = MAX_MESSAGE;
        }
        else
        {
            const WrtcNegTrack* t = &n->tracks[x->track];
            if (put_codec(m, &t->codec) != WRTC_OK) return WRTC_ERROR_SUPPORT;
            put_ext(m, t->ext_mid, t->ext_twcc);
            m->direction = t->direction;
            if (t->do_send) put_ssrc(n, t, m, t->codec.pt_rtx != 0);
        }
        if (put_bundle(s, m->mid) != WRTC_OK) return WRTC_ERROR_SUPPORT;
        if (first < 0) first = i;
    }
    if (first >= 0) put_candidates(&s->medias[first], cand, n_cand, end);
    return WRTC_OK;
}

int wrtc_neg_offer(WrtcNegotiation* n, const WrtcSdpCandidate* cand, int n_cand, int end, WrtcSdp* s)
{
    if (!n || !s || (n_cand && !cand)) return WRTC_ERROR_ARGUMENT;
    if (n->state != WRTC_JSEP_STABLE) return WRTC_ERROR_STATE;
    if (n->negotiated)
    {
        if (!n->restart_ice) return WRTC_ERROR_STATE;
        int r = build_sections(n, WRTC_SDP_ACTPASS, cand, n_cand, end, s);
        if (r != WRTC_OK) return r;
        n->state = WRTC_JSEP_LOCAL_OFFER;
        return WRTC_OK;
    }
    if (!n->n_tracks && !n->wants_data) return WRTC_ERROR_STATE;   /* nada a negociar */
    wrtc_sdp_clear(s);
    s->session_id = n->session;
    s->session_version = n->version++;
    n->n_sections = 0;
    for (int i = 0; i < n->n_tracks; i++)
    {
        WrtcNegTrack* t = &n->tracks[i];
        WrtcSdpMedia* m = wrtc_sdp_new_media(s, t->type);
        if (!m) return WRTC_ERROR_SUPPORT;
        snprintf(t->mid, sizeof t->mid, "%d", i);
        copy(m->mid, sizeof m->mid, t->mid);
        register_section(n, m, i);
        transport(n, m, WRTC_SDP_ACTPASS);
        m->direction = t->wanted;
        /* codecs: a preferencia da trilha, ou a ordem padrao */
        int n_pref = t->n_formats;
        for (int p = 0; p < (n_pref ? n_pref : 1); p++)
            for (int k0 = 0; k0 < N_CAPS; k0++)
            {
                /* lei A: o PCMA vem antes do PCMU (os dois sao G.711, vizinhos na tabela) */
                int k = k0;
                if (t->g711_lei_a && CAPS[k0].f == WRTC_FMT_G711)
                    k = equal_ci(CAPS[k0].name, "PCMU") ? k0 + 1 : k0 - 1;
                if (CAPS[k].type != t->type || (n_pref && CAPS[k].f != t->formats[p])) continue;
                WrtcCodecNeg c;
                codec_da_cap(&CAPS[k], &c);
                apply_variant(t, &c, 1);
                if (put_codec(m, &c) != WRTC_OK) return WRTC_ERROR_SUPPORT;
            }
        put_ext(m, EXT_ID_MID, EXT_ID_TWCC);
        if (wants_send(t->wanted)) put_ssrc(n, t, m, t->type == WRTC_SDP_VIDEO);
        if (put_bundle(s, m->mid) != WRTC_OK) return WRTC_ERROR_SUPPORT;
    }
    if (n->wants_data)
    {
        WrtcSdpMedia* m = wrtc_sdp_new_media(s, WRTC_SDP_APPLICATION);
        if (!m) return WRTC_ERROR_SUPPORT;
        snprintf(n->mid_data, sizeof n->mid_data, "%d", n->n_tracks);
        copy(m->mid, sizeof m->mid, n->mid_data);
        register_section(n, m, -2);
        transport(n, m, WRTC_SDP_ACTPASS);
        m->sctp_port = SCTP_PORT;
        m->max_message = MAX_MESSAGE;
        if (put_bundle(s, m->mid) != WRTC_OK) return WRTC_ERROR_SUPPORT;
    }
    put_candidates(&s->medias[0], cand, n_cand, end);
    n->state = WRTC_JSEP_LOCAL_OFFER;
    n->controlando = 1;
    return WRTC_OK;
}

/* ------------------------------------------------------------------ o outro lado */

/* ICE, DTLS e candidatos: da primeira secao aceita; candidatos de todas. */
static int le_transport(WrtcNegotiation* n, const WrtcSdp* s)
{
    const WrtcSdpMedia* t = NULL;
    for (int i = 0; i < s->n_medias && !t; i++) if (s->medias[i].port) t = &s->medias[i];
    if (!t) return WRTC_ERROR_FORMAT;
    if (!t->ice_ufrag[0] || !t->ice_pwd[0] || !t->fp[0]) return WRTC_ERROR_FORMAT;
    copy(n->ufrag_remote, sizeof n->ufrag_remote, t->ice_ufrag);
    copy(n->pwd_remote, sizeof n->pwd_remote, t->ice_pwd);
    copy(n->fp_alg_remote, sizeof n->fp_alg_remote, t->fp_alg[0] ? t->fp_alg : "sha-256");
    copy(n->fp_remote, sizeof n->fp_remote, t->fp);
    n->setup_remote = t->setup;
    n->n_candidates_remotes = 0;
    n->remote_end_of_candidates = 0;
    n->candidates_remotes_ignored = 0;
    for (int i = 0; i < s->n_medias; i++)
    {
        const WrtcSdpMedia* m = &s->medias[i];
        n->candidates_remotes_ignored += m->candidates_ignored;
        for (int k = 0; k < m->n_candidates; k++)
        {
            if (n->n_candidates_remotes < WRTC_SDP_MAX_CANDIDATES) n->candidates_remotes[n->n_candidates_remotes++] = m->candidates[k];
            else n->candidates_remotes_ignored++;
        }
        if (m->end_of_candidates) n->remote_end_of_candidates = 1;
    }
    return WRTC_OK;
}

static void le_ssrc_remote(WrtcNegTrack* t, const WrtcSdpMedia* m)
{
    t->ssrc_remote = t->ssrc_rtx_remote = 0;
    for (int g = 0; g < m->n_groups; g++)
        if (!strcmp(m->groups[g].semantics, "FID") && m->groups[g].n >= 2)
        {
            t->ssrc_remote = m->groups[g].ssrcs[0];
            t->ssrc_rtx_remote = m->groups[g].ssrcs[1];
            return;
        }
    if (m->n_ssrc) t->ssrc_remote = m->ssrc[0].ssrc;
}

static uint8_t ext_id(const WrtcSdpMedia* m, const char* uri)
{
    for (int i = 0; i < m->n_ext; i++) if (!strcmp(m->ext[i].uri, uri)) return m->ext[i].id;
    return 0;
}

/* Um codec oferecido que aceitamos? 'so_cb': no H.264, so o Constrained Baseline. */
static int accepts(const WrtcSdpCodec* c, WrtcFormat f, int so_cb)
{
    if (wrtc_neg_format(c->name) != f) return 0;
    switch (f)
    {
        case WRTC_FMT_H264:
        {
            WrtcH264Profile p;
            if (wrtc_sdp_h264_profile(c->fmtp, &p) != WRTC_OK || p.packetization_mode != 1) return 0;
            return !so_cb || wrtc_h264_constrained_baseline(&p);
        }
        case WRTC_FMT_VP9:
        {
            char v[16];
            return wrtc_sdp_fmtp_value(c->fmtp, "profile-id", v, sizeof v) != WRTC_OK || !strcmp(v, "0");
        }
        case WRTC_FMT_OPUS: return c->clock_rate == 48000 && c->channels == 2;
        case WRTC_FMT_G711: return c->clock_rate == 8000;
        default: return c->clock_rate == 90000;
    }
}

static void codec_do_sdp(const WrtcSdpMedia* m, const WrtcSdpCodec* c, WrtcCodecNeg* k)
{
    memset(k, 0, sizeof *k);
    k->format = wrtc_neg_format(c->name);
    copy(k->name, sizeof k->name, c->name);
    k->pt = c->pt;
    k->clock_rate = c->clock_rate;
    k->channels = c->channels;
    copy(k->fmtp, sizeof k->fmtp, c->fmtp);
    k->nack = wrtc_sdp_codec_has_fb(c, "nack");
    k->pli = wrtc_sdp_codec_has_fb(c, "nack pli");
    k->fir = wrtc_sdp_codec_has_fb(c, "ccm fir");
    k->twcc = wrtc_sdp_codec_has_fb(c, "transport-cc");
    k->remb = wrtc_sdp_codec_has_fb(c, "goog-remb");
    int rtx = wrtc_format_video(k->format) ? wrtc_sdp_rtx_for(m, c->pt) : -1;
    k->pt_rtx = rtx >= 0 ? (uint8_t)rtx : 0;
}

/* O codec da trilha entre os oferecidos: pela preferencia dela, ou pela ordem de quem ofereceu. */
static int choose_codec(const WrtcNegTrack* t, const WrtcSdpMedia* m, WrtcCodecNeg* k)
{
    int n_pref = t->n_formats;
    const WrtcFormat* pref = t->formats;
    if (!n_pref)
    {
        /* sem preferencia: o primeiro oferecido que aceitamos */
        for (int so_cb = 1; so_cb >= 0; so_cb--)
            for (int i = 0; i < m->n_codecs; i++)
            {
                WrtcFormat f = wrtc_neg_format(m->codecs[i].name);
                if (format_do_type(t->type, f) && accepts(&m->codecs[i], f, so_cb && f == WRTC_FMT_H264)) { codec_do_sdp(m, &m->codecs[i], k); apply_variant(t, k, 0); return 1; }
            }
        return 0;
    }
    for (int p = 0; p < n_pref; p++)
    {
        /* primeiro a variante pedida (perfil do H.264, PCMA), depois o resto */
        for (int i = 0; i < m->n_codecs; i++)
            if (accepts(&m->codecs[i], pref[p], 0) && (t->h264_profile || t->g711_lei_a) && da_variant(t, &m->codecs[i], pref[p]))
            { codec_do_sdp(m, &m->codecs[i], k); apply_variant(t, k, 0); return 1; }
        for (int so_cb = 1; so_cb >= 0; so_cb--)
            for (int i = 0; i < m->n_codecs; i++)
                if (accepts(&m->codecs[i], pref[p], so_cb && pref[p] == WRTC_FMT_H264)) { codec_do_sdp(m, &m->codecs[i], k); apply_variant(t, k, 0); return 1; }
    }
    return 0;
}

/* Os parametros fmtp nao tem ordem significativa. Ignora espacos ao redor dos itens. */
static int fmtp_equal(const char* a, const char* b)
{
    char texts[2][160];
    char* items[2][80];
    int n[2] = { 0, 0 };
    for (int side = 0; side < 2; side++)
    {
        const char* src = side ? b : a;
        size_t pos = 0;
        for (; *src && pos + 1 < sizeof texts[side]; src++)
            if (*src != ' ' && *src != '\t') texts[side][pos++] = *src;
        texts[side][pos] = 0;
        char* p = texts[side];
        while (*p)
        {
            if (n[side] == 80) return 0;
            items[side][n[side]++] = p;
            char* end = strchr(p, ';');
            if (!end) break;
            *end = 0;
            p = end + 1;
        }
    }
    if (n[0] != n[1]) return 0;
    unsigned char used[80] = { 0 };
    for (int i = 0; i < n[0]; i++)
    {
        int j;
        for (j = 0; j < n[1]; j++) if (!used[j] && strcmp(items[0][i], items[1][j]) == 0) break;
        if (j == n[1]) return 0;
        used[j] = 1;
    }
    return 1;
}

/* Em um reinicio do ICE, as secoes, os codecs combinados e o certificado DTLS nao mudam. */
static int check_restart_remote(const WrtcNegotiation* n, const WrtcSdp* s, int eh_offer)
{
    if (s->n_medias != n->n_sections) return WRTC_ERROR_FORMAT;
    const WrtcSdpMedia* tr = NULL;
    for (int i = 0; i < s->n_medias; i++)
    {
        const WrtcSdpMedia* m = &s->medias[i];
        const WrtcNegSection* x = &n->sections[i];
        if (strcmp(m->mid, x->mid) != 0 || m->type != x->type) return WRTC_ERROR_FORMAT;
        if ((x->track == -1) != (m->port == 0)) return eh_offer ? WRTC_ERROR_STATE : WRTC_ERROR_FORMAT;
        if (m->port && !tr) tr = m;
        if (x->track >= 0)
        {
            const WrtcNegTrack* t = &n->tracks[x->track];
            WrtcNegTrack direction = *t;
            combine_direction(&direction, m->direction);
            if (!m->rtcp_mux || direction.do_send != t->do_send || direction.receive != t->receive ||
                ext_id(m, WRTC_EXT_MID) != t->ext_mid ||
                ext_id(m, WRTC_EXT_TWCC) != t->ext_twcc)
                return eh_offer ? WRTC_ERROR_STATE : WRTC_ERROR_FORMAT;
            int found = 0;
            for (int k = 0; k < m->n_codecs && !found; k++)
            {
                const WrtcSdpCodec* c = &m->codecs[k];
                if (c->pt != t->codec.pt || !equal_ci(c->name, t->codec.name) ||
                    c->clock_rate != t->codec.clock_rate || c->channels != t->codec.channels ||
                    !fmtp_equal(c->fmtp, t->codec.fmtp)) continue;
                WrtcCodecNeg codec;
                codec_do_sdp(m, c, &codec);
                found = codec.pt_rtx == t->codec.pt_rtx && codec.nack == t->codec.nack &&
                    codec.pli == t->codec.pli && codec.fir == t->codec.fir &&
                    codec.twcc == t->codec.twcc && codec.remb == t->codec.remb;
            }
            if (!found) return eh_offer ? WRTC_ERROR_STATE : WRTC_ERROR_FORMAT;
        }
        else if (x->track == -2 && ((m->sctp_port ? m->sctp_port : SCTP_PORT) != n->sctp_port_remote ||
                 m->max_message != n->max_message_remote || strcmp(m->format_app, "webrtc-datachannel")))
            return eh_offer ? WRTC_ERROR_STATE : WRTC_ERROR_FORMAT;
    }
    if (!tr || !tr->ice_ufrag[0] || !tr->ice_pwd[0] || !tr->fp[0]) return WRTC_ERROR_FORMAT;
    const char* alg = tr->fp_alg[0] ? tr->fp_alg : "sha-256";
    if (!equal_ci(alg, n->fp_alg_remote) || !equal_ci(tr->fp, n->fp_remote)) return WRTC_ERROR_FORMAT;
    if (eh_offer)
    {
        if (tr->setup == WRTC_SDP_SETUP_NONE) return WRTC_ERROR_FORMAT;
        if ((tr->setup == WRTC_SDP_ACTIVE && n->dtls_client) || (tr->setup == WRTC_SDP_PASSIVE && !n->dtls_client)) return WRTC_ERROR_FORMAT;
    }
    else if (tr->setup != (n->dtls_client ? WRTC_SDP_PASSIVE : WRTC_SDP_ACTIVE)) return WRTC_ERROR_FORMAT;
    if (strlen(tr->ice_ufrag) < 4 || strlen(tr->ice_pwd) < 22 || strlen(tr->ice_pwd) > 128) return WRTC_ERROR_FORMAT;
    if (!strcmp(tr->ice_ufrag, n->ufrag_remote) || !strcmp(tr->ice_pwd, n->pwd_remote))
        return eh_offer ? WRTC_ERROR_STATE : WRTC_ERROR_FORMAT;
    return WRTC_OK;
}

int wrtc_neg_remote_offer(WrtcNegotiation* n, const WrtcSdp* s)
{
    if (!n || !s) return WRTC_ERROR_ARGUMENT;
    if (n->state != WRTC_JSEP_STABLE) return WRTC_ERROR_STATE;
    if (!s->n_medias) return WRTC_ERROR_FORMAT;
    if (n->negotiated)
    {
        int r = check_restart_remote(n, s, 1);
        if (r != WRTC_OK) return r;
        r = le_transport(n, s);
        if (r != WRTC_OK) return r;
        n->missing_local_cred = !n->restart_ice;
        n->restart_ice = 0;
        n->state = WRTC_JSEP_REMOTE_OFFER;
        return WRTC_OK;
    }
    int r = le_transport(n, s);
    if (r != WRTC_OK) return r;
    if (n->setup_remote == WRTC_SDP_SETUP_NONE) return WRTC_ERROR_FORMAT;
    int used_flags[WRTC_NEG_MAX_TRACKS] = { 0 };
    n->data = 0;
    n->n_sections = 0;
    for (int i = 0; i < s->n_medias; i++)
    {
        const WrtcSdpMedia* m = &s->medias[i];
        register_section(n, m, -1);
        WrtcNegSection* x = &n->sections[n->n_sections - 1];
        if (!m->port || !m->mid[0]) continue;
        if (m->type == WRTC_SDP_APPLICATION)
        {
            if (strcmp(m->format_app, "webrtc-datachannel") != 0 || n->data) continue;
            n->data = 1;
            x->track = -2;
            copy(n->mid_data, sizeof n->mid_data, m->mid);
            n->sctp_port_remote = m->sctp_port ? m->sctp_port : SCTP_PORT;
            n->max_message_remote = m->max_message;
            continue;
        }
        if (m->type != WRTC_SDP_AUDIO && m->type != WRTC_SDP_VIDEO) continue;
        /* uma trilha nossa do mesmo tipo, ainda livre; senao uma nova so de recepcao */
        int k = -1;
        for (int j = 0; j < n->n_tracks && k < 0; j++) if (!used_flags[j] && !n->tracks[j].is_new && n->tracks[j].type == m->type) k = j;
        if (k < 0)
        {
            if (n->n_tracks == WRTC_NEG_MAX_TRACKS) continue;
            k = n->n_tracks++;
            WrtcNegTrack* t = &n->tracks[k];
            memset(t, 0, sizeof *t);
            t->type = m->type;
            t->is_new = 1;
            t->wanted = WRTC_SDP_RECVONLY;
            t->ssrc = ssrc_new(n);                              /* remetente do RTCP de recepcao */
            copy(t->stream, sizeof t->stream, "wrtc");
            snprintf(t->id, sizeof t->id, "trilha%d", k);
        }
        used_flags[k] = 1;
        WrtcNegTrack* t = &n->tracks[k];
        copy(t->mid, sizeof t->mid, m->mid);
        t->refused = !choose_codec(t, m, &t->codec);
        x->track = t->refused ? -1 : k;
        t->ext_mid = ext_id(m, WRTC_EXT_MID);
        t->ext_twcc = t->codec.twcc ? ext_id(m, WRTC_EXT_TWCC) : 0;
        le_ssrc_remote(t, m);
        combine_direction(t, m->direction);
        if (t->refused) { t->do_send = t->receive = 0; t->direction = WRTC_SDP_INACTIVE; }
    }
    /* trilhas nossas que a oferta nao trouxe ficam sem secao (sem renegociacao, nao saem) */
    for (int j = 0; j < n->n_tracks; j++) if (!used_flags[j]) { n->tracks[j].mid[0] = 0; n->tracks[j].do_send = n->tracks[j].receive = 0; }
    n->state = WRTC_JSEP_REMOTE_OFFER;
    n->controlando = 0;
    return WRTC_OK;
}

int wrtc_neg_answer(WrtcNegotiation* n, const WrtcSdpCandidate* cand, int n_cand, int end, WrtcSdp* s)
{
    if (!n || !s || (n_cand && !cand)) return WRTC_ERROR_ARGUMENT;
    if (n->state != WRTC_JSEP_REMOTE_OFFER || n->missing_local_cred) return WRTC_ERROR_STATE;
    /* papel DTLS: na 1a troca, quem responde e cliente (active) salvo oferta active; num reinicio
     * do ICE a sessao DTLS segue viva, entao mantemos o papel que ja tinhamos (RFC 8829 5.3.1) */
    WrtcSdpSetup setup = n->negotiated ? (n->dtls_client ? WRTC_SDP_ACTIVE : WRTC_SDP_PASSIVE)
                                      : (n->setup_remote == WRTC_SDP_ACTIVE ? WRTC_SDP_PASSIVE : WRTC_SDP_ACTIVE);
    int r = build_sections(n, setup, cand, n_cand, end, s);
    if (r != WRTC_OK) return r;
    n->dtls_client = setup == WRTC_SDP_ACTIVE;
    n->state = WRTC_JSEP_STABLE;
    n->negotiated = 1;
    n->restart_ice = 0;
    return WRTC_OK;
}

int wrtc_neg_remote_answer(WrtcNegotiation* n, const WrtcSdp* s)
{
    if (!n || !s) return WRTC_ERROR_ARGUMENT;
    if (n->state != WRTC_JSEP_LOCAL_OFFER) return WRTC_ERROR_STATE;
    if (n->negotiated)
    {
        int r = check_restart_remote(n, s, 0);
        if (r != WRTC_OK) return r;
        r = le_transport(n, s);
        if (r != WRTC_OK) return r;
        n->state = WRTC_JSEP_STABLE;
        n->restart_ice = 0;
        return WRTC_OK;
    }
    if (s->n_medias != n->n_sections) return WRTC_ERROR_FORMAT;            /* a resposta repete as secoes da oferta */
    for (int i = 0; i < s->n_medias; i++) if (strcmp(s->medias[i].mid, n->sections[i].mid) != 0) return WRTC_ERROR_FORMAT;
    int r = le_transport(n, s);
    if (r != WRTC_OK) return r;
    if (n->setup_remote != WRTC_SDP_ACTIVE && n->setup_remote != WRTC_SDP_PASSIVE) return WRTC_ERROR_FORMAT;
    n->data = 0;
    for (int i = 0; i < s->n_medias; i++)
    {
        const WrtcSdpMedia* m = &s->medias[i];
        WrtcNegSection* x = &n->sections[i];
        if (x->track == -2)
        {
            n->data = m->port != 0;
            n->sctp_port_remote = m->sctp_port ? m->sctp_port : SCTP_PORT;
            n->max_message_remote = m->max_message;
            if (!n->data) x->track = -1;
            continue;
        }
        if (x->track < 0) continue;
        WrtcNegTrack* t = &n->tracks[x->track];
        t->refused = 1;
        /* a variante pedida primeiro (a resposta pode nao seguir a nossa ordem), depois o resto */
        for (int exact = 1; m->port && exact >= 0 && t->refused; exact--)
            for (int k = 0; k < m->n_codecs && t->refused; k++)
            {
                WrtcFormat f = wrtc_neg_format(m->codecs[k].name);
                if (!format_do_type(t->type, f) || !accepts(&m->codecs[k], f, 0)) continue;
                if (exact && !((t->h264_profile || t->g711_lei_a) && da_variant(t, &m->codecs[k], f))) continue;
                /* a resposta usa os nossos tipos de carga: o codec tem de ser um dos que oferecemos */
                int i_offered = 0;
                for (int c = 0; c < N_CAPS && !i_offered; c++) i_offered = CAPS[c].pt == m->codecs[k].pt && CAPS[c].f == f;
                if (!i_offered) continue;
                codec_do_sdp(m, &m->codecs[k], &t->codec);
                t->refused = 0;
            }
        if (t->refused) { x->track = -1; t->do_send = t->receive = 0; t->direction = WRTC_SDP_INACTIVE; continue; }
        t->ext_mid = ext_id(m, WRTC_EXT_MID);
        t->ext_twcc = t->codec.twcc ? ext_id(m, WRTC_EXT_TWCC) : 0;
        le_ssrc_remote(t, m);
        combine_direction(t, m->direction);
        if (!t->codec.pt_rtx) t->ssrc_rtx = 0;                /* sem RTX combinado, o reenvio repete o original */
    }
    n->dtls_client = n->setup_remote == WRTC_SDP_PASSIVE;
    n->state = WRTC_JSEP_STABLE;
    n->negotiated = 1;
    return WRTC_OK;
}
