//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Negociacao (etapa 3.1): oferta e resposta (connection/wrtc_negotiation), sem threads e sem
//  rede. O SDP passa sempre por texto (escreve e le), como na sinalizacao de verdade. As ofertas
//  do Chrome sao as fixturas de test/data/sdp.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "connection/wrtc_negotiation.h"
#include "sdp/wrtc_sdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* O SDP 'de' vira texto e volta lido em 'para' (o caminho da signaling). */
static int per_text(const WrtcSdp* from, WrtcSdp* to, char* text, size_t cap)
{
    int n = wrtc_sdp_write(from, text, cap);
    if (n <= 0) return n ? n : WRTC_ERROR;
    wrtc_sdp_clear(to);
    return wrtc_sdp_read(to, text, (size_t)n);
}

static WrtcSdp* read_fixture(const char* name)
{
    size_t n = 0;
    char* txt = wrtc_test_read_data(name, &n);
    if (!txt) return NULL;
    WrtcSdp* s = wrtc_sdp_create();
    int rc = s ? wrtc_sdp_read(s, txt, n) : WRTC_ERROR;
    free(txt);
    if (rc != WRTC_OK) { wrtc_sdp_destroy(s); return NULL; }
    return s;
}

static void init(WrtcNegotiation* n, const char* letter)
{
    char ufrag[16], pwd[40], fp[100], cname[16];
    snprintf(ufrag, sizeof ufrag, "uf%s", letter);
    snprintf(pwd, sizeof pwd, "password-of-%s-with-22-characters", letter);
    snprintf(fp, sizeof fp, "AA:BB:CC:%s%s", letter, letter);
    snprintf(cname, sizeof cname, "cname-%s", letter);
    wrtc_neg_init(n, ufrag, pwd, fp, cname);
}

static const WrtcSdpMedia* media_type(const WrtcSdp* s, WrtcSdpType t)
{
    for (int i = 0; i < s->n_medias; i++) if (s->medias[i].type == t) return &s->medias[i];
    return NULL;
}

/* ================================================================== entre nos */

void test_neg_between_nodes(TestResult* r)
{
    /* A oferece video (envia e recebe), audio (so envia) e dados; B tem video e nao tem audio:
     * o audio vira trilha nova so de recepcao em B. Os dois lados terminam com o mesmo codec,
     * os SSRC cruzados, papeis ICE e DTLS complementares e o canal de dados combinado */
    static WrtcNegotiation a, b;
    static char text[64 * 1024];
    t_start(r);
    init(&a, "A");
    init(&b, "B");
    int va = wrtc_neg_track(&a, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, "fluxoA", "videoA");
    int aa = wrtc_neg_track(&a, WRTC_SDP_AUDIO, WRTC_SDP_SENDONLY, NULL, 0, "fluxoA", "audioA");
    wrtc_neg_data(&a);
    int vb = wrtc_neg_track(&b, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, "fluxoB", "videoB");
    WrtcSdp* s1 = wrtc_sdp_create();
    WrtcSdp* s2 = wrtc_sdp_create();
    WrtcSdpCandidate cand;
    memset(&cand, 0, sizeof cand);
    strcpy(cand.foundation, "1"); cand.component = 1; strcpy(cand.transport, "udp"); cand.priority = 2130706431u;
    strcpy(cand.address, "127.0.0.1"); cand.port = 40000; strcpy(cand.type, "host");
    int r1 = wrtc_neg_offer(&a, &cand, 1, 1, s1);
    int r2 = r1 == WRTC_OK ? per_text(s1, s2, text, sizeof text) : r1;
    int bundle_offer = s2->n_bundle, cand_offer = s2->n_medias ? s2->medias[0].n_candidates : 0;
    int r3 = r2 == WRTC_OK ? wrtc_neg_remote_offer(&b, s2) : r2;
    int r4 = r3 == WRTC_OK ? wrtc_neg_answer(&b, NULL, 0, 0, s1) : r3;
    int r5 = r4 == WRTC_OK ? per_text(s1, s2, text, sizeof text) : r4;
    int r6 = r5 == WRTC_OK ? wrtc_neg_remote_answer(&a, s2) : r5;
    int bundle_resp = s2->n_bundle;
    wrtc_sdp_destroy(s1);
    wrtc_sdp_destroy(s2);
    T_ASSERT(r, va == 0 && aa == 1 && vb == 0, "tracks %d %d %d", va, aa, vb);
    T_ASSERT(r, r1 == WRTC_OK && r2 == WRTC_OK && r3 == WRTC_OK && r4 == WRTC_OK && r5 == WRTC_OK && r6 == WRTC_OK,
             "steps: offer %d, text %d, remote offer %d, answer %d, text %d, remote answer %d", r1, r2, r3, r4, r5, r6);
    T_ASSERT(r, bundle_offer == 3 && bundle_resp == 3 && cand_offer == 1, "BUNDLE in the offer %d and in the answer %d; candidates in the 1st section %d", bundle_offer, bundle_resp, cand_offer);
    T_ASSERT(r, a.negotiated && b.negotiated && a.state == WRTC_JSEP_STABLE && b.state == WRTC_JSEP_STABLE, "states %d %d", a.state, b.state);
    T_ASSERT(r, a.controlando == 1 && b.controlando == 0 && a.dtls_client == 0 && b.dtls_client == 1, "roles: ICE %d/%d, DTLS client %d/%d", a.controlando, b.controlando, a.dtls_client, b.dtls_client);
    T_ASSERT(r, !strcmp(a.ufrag_remote, b.ufrag) && !strcmp(b.ufrag_remote, a.ufrag) && !strcmp(a.fp_remote, b.fp) && !strcmp(b.fp_remote, a.fp)
                && b.n_candidates_remotes == 1 && b.candidates_remotes[0].port == 40000, "ICE and fingerprint crossed; candidates on B %d", b.n_candidates_remotes);
    const WrtcNegTrack *tva = &a.tracks[0], *taa = &a.tracks[1], *tvb = &b.tracks[0];
    T_ASSERT(r, b.n_tracks == 2 && b.tracks[1].is_new && b.tracks[1].type == WRTC_SDP_AUDIO, "A's audio should become a new track on B (%d tracks)", b.n_tracks);
    const WrtcNegTrack* tab = &b.tracks[1];
    T_ASSERT(r, tva->codec.format == WRTC_FMT_H264 && tva->codec.pt == 102 && tva->codec.pt_rtx == 103 && tvb->codec.pt == 102 && tvb->codec.pt_rtx == 103
                && tva->codec.nack && tva->codec.pli && tva->codec.fir && tva->codec.twcc,
             "video: %s %u/%u and %u/%u (nack %d pli %d fir %d twcc %d)", tva->codec.name, tva->codec.pt, tva->codec.pt_rtx, tvb->codec.pt, tvb->codec.pt_rtx,
             tva->codec.nack, tva->codec.pli, tva->codec.fir, tva->codec.twcc);
    T_ASSERT(r, taa->codec.format == WRTC_FMT_OPUS && tab->codec.pt == 111 && tab->codec.channels == 2, "audio: %s %u", tab->codec.name, tab->codec.pt);
    T_ASSERT(r, tva->ssrc_remote == tvb->ssrc && tva->ssrc_rtx_remote == tvb->ssrc_rtx && tvb->ssrc_remote == tva->ssrc && tvb->ssrc_rtx_remote == tva->ssrc_rtx
                && tab->ssrc_remote == taa->ssrc && taa->ssrc_remote == 0,
             "SSRC cruzados: %u/%u x %u/%u; audio %u x %u", tva->ssrc_remote, tva->ssrc_rtx_remote, tvb->ssrc, tvb->ssrc_rtx, tab->ssrc_remote, taa->ssrc);
    T_ASSERT(r, tva->do_send && tva->receive && tvb->do_send && tvb->receive && taa->do_send && !taa->receive && !tab->do_send && tab->receive,
             "directions: video %d%d/%d%d, audio %d%d/%d%d", tva->do_send, tva->receive, tvb->do_send, tvb->receive, taa->do_send, taa->receive, tab->do_send, tab->receive);
    T_ASSERT(r, tva->ext_mid == 1 && tva->ext_twcc == 3 && tvb->ext_mid == 1 && tvb->ext_twcc == 3 && !strcmp(tva->mid, tvb->mid) && !strcmp(taa->mid, tab->mid),
             "extensions %u/%u and %u/%u; mids '%s'/'%s'", tva->ext_mid, tva->ext_twcc, tvb->ext_mid, tvb->ext_twcc, tva->mid, tvb->mid);
    T_ASSERT(r, a.data && b.data && !strcmp(a.mid_data, b.mid_data) && a.sctp_port_remote == 5000 && a.max_message_remote == 262144 && b.max_message_remote == 262144,
             "data: %d/%d, mid '%s'/'%s', port %u, size %u/%u", a.data, b.data, a.mid_data, b.mid_data, a.sctp_port_remote, a.max_message_remote, b.max_message_remote);
}

/* ================================================================== o Chrome oferece */

void test_neg_offer_of_chrome(TestResult* r)
{
    /* A oferta real do Chrome 155 (audio, video, dados): sem preferencia vale a ordem dele (VP8);
     * pedindo H.264, sai o Constrained Baseline com modo 1 (108), e nao o 102 (Baseline). A
     * resposta e valida, active, com BUNDLE das tres, e os SSRC do Chrome ficam anotados */
    static WrtcNegotiation b;
    static char text[64 * 1024];
    t_start(r);
    WrtcSdp* of = read_fixture("sdp/chrome155_offer_av_dc.sdp");
    T_ASSERT(r, of != NULL, "offer fixture");
    int pt_default = -1, pt_h264 = -1, rtx_h264 = -1, audio = -1, ok_resp = 0, setup = -1, bundle = -1, dc = -1, n_codecs_resp = -1;
    uint32_t ssrc_v = 0, ssrc_rtx = 0, ssrc_a = 0;
    for (int caso = 0; caso < 2; caso++)
    {
        init(&b, "B");
        WrtcFormat h264 = WRTC_FMT_H264;
        wrtc_neg_track(&b, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, caso ? &h264 : NULL, caso ? 1 : 0, NULL, NULL);
        wrtc_neg_track(&b, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
        if (wrtc_neg_remote_offer(&b, of) != WRTC_OK) break;
        WrtcSdp* resp = wrtc_sdp_create();
        WrtcSdp* parsed = wrtc_sdp_create();
        int rr = wrtc_neg_answer(&b, NULL, 0, 0, resp);
        if (rr == WRTC_OK && per_text(resp, parsed, text, sizeof text) == WRTC_OK)
        {
            const WrtcSdpMedia* v = media_type(parsed, WRTC_SDP_VIDEO);
            if (!caso) pt_default = b.tracks[0].codec.pt;
            else
            {
                pt_h264 = b.tracks[0].codec.pt;
                rtx_h264 = b.tracks[0].codec.pt_rtx;
                ok_resp = 1;
                setup = v ? (int)v->setup : -1;
                bundle = parsed->n_bundle;
                dc = media_type(parsed, WRTC_SDP_APPLICATION) && media_type(parsed, WRTC_SDP_APPLICATION)->sctp_port == 5000;
                n_codecs_resp = v ? v->n_codecs : -1;
                audio = b.tracks[1].codec.pt;
                ssrc_v = b.tracks[0].ssrc_remote;
                ssrc_rtx = b.tracks[0].ssrc_rtx_remote;
                ssrc_a = b.tracks[1].ssrc_remote;
            }
        }
        wrtc_sdp_destroy(resp);
        wrtc_sdp_destroy(parsed);
    }
    wrtc_sdp_destroy(of);
    T_ASSERT(r, pt_default == 96, "without preference VP8 (96), Chrome's first, should come out: came %d", pt_default);
    T_ASSERT(r, pt_h264 == 108 && rtx_h264 == 109, "asking for H.264 should give 108 (42e01f, mode 1) with RTX 109: came %d/%d", pt_h264, rtx_h264);
    T_ASSERT(r, ok_resp && setup == WRTC_SDP_ACTIVE && bundle == 3 && dc == 1 && n_codecs_resp == 2 && audio == 111,
             "answer: setup %d, BUNDLE %d, data %d, codecs in video %d, audio %d", setup, bundle, dc, n_codecs_resp, audio);
    T_ASSERT(r, ssrc_v == 4098025031u && ssrc_rtx == 88954270u && ssrc_a == 1502651124u, "Chrome SSRC: video %u/%u, audio %u", ssrc_v, ssrc_rtx, ssrc_a);
}

/* ================================================================== variantes (4.6) */

/* Responde a oferta do Chrome 155 com uma trilha de um formato e as variantes; devolve o pt
 * escolhido e o fmtp da resposta escrita (texto). */
static int reply_variant(const WrtcSdp* of, WrtcSdpType type, WrtcFormat f, uint8_t profile, uint8_t stereo, uint8_t law_a,
                             char* fmtp, size_t cap)
{
    static WrtcNegotiation b;
    static char text[64 * 1024];
    init(&b, "B");
    int k = wrtc_neg_track(&b, type, WRTC_SDP_SENDRECV, &f, 1, NULL, NULL);
    if (k < 0 || wrtc_neg_track_variant(&b, k, profile, stereo, law_a) != WRTC_OK || wrtc_neg_remote_offer(&b, of) != WRTC_OK) return -1;
    WrtcSdp* resp = wrtc_sdp_create();
    WrtcSdp* parsed = wrtc_sdp_create();
    int pt = -1;
    if (wrtc_neg_answer(&b, NULL, 0, 0, resp) == WRTC_OK && per_text(resp, parsed, text, sizeof text) == WRTC_OK)
    {
        const WrtcSdpMedia* m = media_type(parsed, type);
        if (m && m->n_codecs && m->port)
        {
            pt = m->codecs[0].pt;
            snprintf(fmtp, cap, "%s", m->codecs[0].fmtp);
        }
    }
    wrtc_sdp_destroy(resp);
    wrtc_sdp_destroy(parsed);
    return pt;
}

void test_neg_variants(TestResult* r)
{
    /* Variantes dentro do formato (matriz da 4.6). Respondendo a oferta real do Chrome 155: o
     * perfil do H.264 pedido (Baseline 102, Main 116, High 118; sem perfil, o Constrained
     * Baseline 108), PCMA com lei A e PCMU sem, Opus estereo com stereo=1;sprop-stereo=1. Na
     * nossa oferta: o profile-level-id do perfil, PCMA antes do PCMU, e a resposta lida escolhe
     * a variante mesmo vinda fora da nossa ordem. Perfil desconhecido e recusado */
    static WrtcNegotiation a, b;
    static char text[64 * 1024];
    char fm[160], fm_stereo[160] = "", fm_mono[160] = "";
    t_start(r);
    WrtcSdp* of = read_fixture("sdp/chrome155_offer_av_dc.sdp");
    T_ASSERT(r, of != NULL, "offer fixture");
    int cb = reply_variant(of, WRTC_SDP_VIDEO, WRTC_FMT_H264, 0, 0, 0, fm, sizeof fm);
    int base = reply_variant(of, WRTC_SDP_VIDEO, WRTC_FMT_H264, 0x42, 0, 0, fm, sizeof fm);
    int main_ = reply_variant(of, WRTC_SDP_VIDEO, WRTC_FMT_H264, 0x4D, 0, 0, fm, sizeof fm);
    int high = reply_variant(of, WRTC_SDP_VIDEO, WRTC_FMT_H264, 0x64, 0, 0, fm, sizeof fm);
    int pcmu = reply_variant(of, WRTC_SDP_AUDIO, WRTC_FMT_G711, 0, 0, 0, fm, sizeof fm);
    int pcma = reply_variant(of, WRTC_SDP_AUDIO, WRTC_FMT_G711, 0, 0, 1, fm, sizeof fm);
    int est = reply_variant(of, WRTC_SDP_AUDIO, WRTC_FMT_OPUS, 0, 1, 0, fm_stereo, sizeof fm_stereo);
    int mono = reply_variant(of, WRTC_SDP_AUDIO, WRTC_FMT_OPUS, 0, 0, 0, fm_mono, sizeof fm_mono);
    wrtc_sdp_destroy(of);
    T_ASSERT(r, cb == 108 && base == 102 && main_ == 116 && high == 118, "H.264: no profile %d (108), Baseline %d (102), Main %d (116), High %d (118)", cb, base, main_, high);
    T_ASSERT(r, pcmu == 0 && pcma == 8, "G.711: no A-law %d (0), A-law %d (8)", pcmu, pcma);
    T_ASSERT(r, est == 111 && strstr(fm_stereo, "stereo=1") && strstr(fm_stereo, "sprop-stereo=1") && mono == 111 && !strstr(fm_mono, "stereo"),
             "Opus: stereo %d '%s', mono %d '%s'", est, fm_stereo, mono, fm_mono);

    /* a nossa oferta, entre nos */
    init(&a, "A");
    init(&b, "B");
    WrtcFormat h264 = WRTC_FMT_H264, g711 = WRTC_FMT_G711, opus = WRTC_FMT_OPUS;
    int v = wrtc_neg_track(&a, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &h264, 1, NULL, NULL);
    int g = wrtc_neg_track(&a, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, &g711, 1, NULL, NULL);
    int o = wrtc_neg_track(&a, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, &opus, 1, NULL, NULL);
    int r1 = wrtc_neg_track_variant(&a, v, 0x64, 0, 0), r2 = wrtc_neg_track_variant(&a, g, 0, 0, 1), r3 = wrtc_neg_track_variant(&a, o, 0, 1, 0);
    int bad = wrtc_neg_track_variant(&a, v, 0x58, 0, 0);
    WrtcSdp* s1 = wrtc_sdp_create();
    WrtcSdp* s2 = wrtc_sdp_create();
    int ok = wrtc_neg_offer(&a, NULL, 0, 0, s1) == WRTC_OK && per_text(s1, s2, text, sizeof text) == WRTC_OK;
    const WrtcSdpMedia* mv = ok ? &s2->medias[v] : NULL;
    const WrtcSdpMedia* mg = ok ? &s2->medias[g] : NULL;
    const WrtcSdpMedia* mo = ok ? &s2->medias[o] : NULL;
    int profile_of = mv && mv->n_codecs && strstr(mv->codecs[0].fmtp, "profile-level-id=64001f") != NULL;
    int order_of = mg && mg->n_codecs == 2 && mg->codecs[0].pt == 8 && mg->codecs[1].pt == 0;
    int stereo_of = mo && mo->n_codecs && strstr(mo->codecs[0].fmtp, "sprop-stereo=1") != NULL;
    /* B responde sem variante; a resposta vem com o PCMU primeiro (fora da nossa ordem) */
    int ok_b = ok && wrtc_neg_track(&b, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &h264, 1, NULL, NULL) >= 0
               && wrtc_neg_remote_offer(&b, s2) == WRTC_OK && wrtc_neg_answer(&b, NULL, 0, 0, s1) == WRTC_OK
               && per_text(s1, s2, text, sizeof text) == WRTC_OK;
    if (ok_b && s2->medias[g].n_codecs == 2)
    {
        WrtcSdpCodec x = s2->medias[g].codecs[0];
        s2->medias[g].codecs[0] = s2->medias[g].codecs[1];
        s2->medias[g].codecs[1] = x;
    }
    int rr = ok_b ? wrtc_neg_remote_answer(&a, s2) : -1;
    int pt_g = a.tracks[g].codec.pt, pt_v_b = b.tracks[0].codec.pt;
    char fmtp_b[160];
    snprintf(fmtp_b, sizeof fmtp_b, "%s", b.tracks[0].codec.fmtp);
    wrtc_sdp_destroy(s1);
    wrtc_sdp_destroy(s2);
    T_ASSERT(r, v == 0 && g == 1 && o == 2 && r1 == WRTC_OK && r2 == WRTC_OK && r3 == WRTC_OK && bad == WRTC_ERROR_SUPPORT, "tracks %d %d %d; variants %d %d %d; profile 0x58 %d", v, g, o, r1, r2, r3, bad);
    T_ASSERT(r, ok && profile_of && order_of && stereo_of, "offer: High in profile-level-id %d, PCMA before PCMU %d, sprop-stereo %d", profile_of, order_of, stereo_of);
    T_ASSERT(r, rr == WRTC_OK && pt_g == 8 && pt_v_b == 102 && strstr(fmtp_b, "64001f"), "answer read: %d, G.711 combined %d (8), B's video %d with '%s'", rr, pt_g, pt_v_b, fmtp_b);
}

void test_neg_chrome_only_receive(TestResult* r)
{
    /* O Chrome so quer receber video: a nossa trilha que envia e recebe so envia; o SDP da
     * resposta diz sendonly e leva os nossos SSRC (e o FID do RTX) */
    static WrtcNegotiation b;
    static char text[64 * 1024];
    t_start(r);
    WrtcSdp* of = read_fixture("sdp/chrome155_offer_receives_video.sdp");
    T_ASSERT(r, of != NULL, "fixture");
    init(&b, "B");
    wrtc_neg_track(&b, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
    int r1 = wrtc_neg_remote_offer(&b, of);
    WrtcSdp* resp = wrtc_sdp_create();
    WrtcSdp* parsed = wrtc_sdp_create();
    int r2 = r1 == WRTC_OK ? wrtc_neg_answer(&b, NULL, 0, 0, resp) : r1;
    int r3 = r2 == WRTC_OK ? per_text(resp, parsed, text, sizeof text) : r2;
    const WrtcSdpMedia* v = r3 == WRTC_OK ? media_type(parsed, WRTC_SDP_VIDEO) : NULL;
    int dir = v ? (int)v->direction : -1, groups = v ? v->n_groups : -1, n_ssrc = v ? v->n_ssrc : -1;
    uint32_t s0 = v && v->n_ssrc ? v->ssrc[0].ssrc : 0;
    wrtc_sdp_destroy(resp);
    wrtc_sdp_destroy(parsed);
    wrtc_sdp_destroy(of);
    T_ASSERT(r, r1 == WRTC_OK && r2 == WRTC_OK && r3 == WRTC_OK, "steps %d %d %d", r1, r2, r3);
    T_ASSERT(r, b.tracks[0].do_send && !b.tracks[0].receive && dir == WRTC_SDP_SENDONLY, "direction: sends %d receives %d, in the answer %d", b.tracks[0].do_send, b.tracks[0].receive, dir);
    T_ASSERT(r, n_ssrc == 2 && groups == 1 && s0 == b.tracks[0].ssrc, "SSRC in the answer: %d lines, %d groups", n_ssrc, groups);
}

/* ================================================================== erros e recusas */

void test_neg_outside_of_order(TestResult* r)
{
    /* JSEP: resposta sem oferta remota, resposta remota sem oferta local, oferta repetida, oferta
     * remota com a nossa pendente (glare), trilha depois de negociar: tudo recusado, nada muda */
    static WrtcNegotiation a, b;
    t_start(r);
    init(&a, "A");
    init(&b, "B");
    WrtcSdp* s = wrtc_sdp_create();
    WrtcSdp* t = wrtc_sdp_create();
    int empty = wrtc_neg_offer(&a, NULL, 0, 0, s);           /* sem trilha nem dados */
    wrtc_neg_track(&a, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
    wrtc_neg_track(&b, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
    int resp_without = wrtc_neg_answer(&a, NULL, 0, 0, s);
    int remote_without = wrtc_neg_remote_answer(&a, s);
    int format_wrong = wrtc_neg_track(&a, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, (const WrtcFormat[]){ WRTC_FMT_VP8 }, 1, NULL, NULL);
    int of1 = wrtc_neg_offer(&a, NULL, 0, 0, s);
    int of2 = wrtc_neg_offer(&a, NULL, 0, 0, t);
    int ofb = wrtc_neg_offer(&b, NULL, 0, 0, t);
    int glare = wrtc_neg_remote_offer(&a, t);                /* A esta esperando resposta */
    int track_in_middle = wrtc_neg_track(&a, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
    WrtcJsep state_a = a.state;
    /* termina direito e tenta de novo */
    static WrtcNegotiation c;
    init(&c, "C");
    wrtc_neg_track(&c, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
    int rc1 = wrtc_neg_remote_offer(&c, s), rc2 = wrtc_neg_answer(&c, NULL, 0, 0, t);
    /* uma resposta que nao repete as secoes da oferta (mid trocado) e recusada, e a oferta segue esperando */
    WrtcSdp* skewed = wrtc_sdp_create();
    static char text[64 * 1024];
    int tr = per_text(t, skewed, text, sizeof text);
    if (skewed->n_medias) strcpy(skewed->medias[0].mid, "other");
    int mid_swapped = tr == WRTC_OK ? wrtc_neg_remote_answer(&a, skewed) : tr;
    WrtcJsep still = a.state;
    wrtc_sdp_destroy(skewed);
    int rc3 = wrtc_neg_remote_answer(&a, t);
    int after = wrtc_neg_track(&a, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
    int of_new = wrtc_neg_offer(&a, NULL, 0, 0, s);
    int resp_double = wrtc_neg_remote_answer(&a, t);
    wrtc_sdp_destroy(s);
    wrtc_sdp_destroy(t);
    T_ASSERT(r, empty == WRTC_ERROR_STATE && resp_without == WRTC_ERROR_STATE && remote_without == WRTC_ERROR_STATE && format_wrong == WRTC_ERROR_ARGUMENT,
             "nothing %d; answer without offer %d; remote answer without offer %d; video format in audio %d", empty, resp_without, remote_without, format_wrong);
    T_ASSERT(r, of1 == WRTC_OK && of2 == WRTC_ERROR_STATE && ofb == WRTC_OK && glare == WRTC_ERROR_STATE && track_in_middle == WRTC_ERROR_STATE && state_a == WRTC_JSEP_LOCAL_OFFER,
             "offer %d, repeated %d, glare %d, track in between %d, state %d", of1, of2, glare, track_in_middle, state_a);
    T_ASSERT(r, mid_swapped == WRTC_ERROR_FORMAT && still == WRTC_JSEP_LOCAL_OFFER, "answer with swapped mid gave %d (state after %d)", mid_swapped, still);
    T_ASSERT(r, rc1 == WRTC_OK && rc2 == WRTC_OK && rc3 == WRTC_OK && after == WRTC_ERROR_STATE && of_new == WRTC_ERROR_STATE && resp_double == WRTC_ERROR_STATE,
             "switch %d %d %d; track after %d; offer again %d; answer twice %d", rc1, rc2, rc3, after, of_new, resp_double);
}

void test_neg_without_codec_refuses(TestResult* r)
{
    /* Uma secao de video so com um codec que nao temos sai recusada (porta 0, mid mantido, fora
     * do BUNDLE); o audio ao lado segue. Oferta com setup:active faz a resposta ser passive
     * (servidor DTLS); passive faz active */
    static WrtcNegotiation b;
    static char text[64 * 1024];
    t_start(r);
    static const char* OFFER =
        "v=0\r\no=- 1 1 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\na=group:BUNDLE a v\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\nc=IN IP4 0.0.0.0\r\na=ice-ufrag:abcd\r\na=ice-pwd:0123456789012345678901\r\n"
        "a=fingerprint:sha-256 AA:BB\r\na=setup:%s\r\na=mid:a\r\na=sendrecv\r\na=rtcp-mux\r\na=rtpmap:111 opus/48000/2\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 120\r\nc=IN IP4 0.0.0.0\r\na=ice-ufrag:abcd\r\na=ice-pwd:0123456789012345678901\r\n"
        "a=fingerprint:sha-256 AA:BB\r\na=setup:%s\r\na=mid:v\r\na=sendrecv\r\na=rtcp-mux\r\na=rtpmap:120 MP4V-ES/90000\r\n";
    static const char* SETUP[3] = { "actpass", "active", "passive" };
    int client[3], port_v = -1, mid_v = 0, bundle = -1, audio_ok = 0, refused = 0;
    for (int k = 0; k < 3; k++)
    {
        char of[2048];
        snprintf(of, sizeof of, OFFER, SETUP[k], SETUP[k]);
        WrtcSdp* s = wrtc_sdp_create();
        WrtcSdp* resp = wrtc_sdp_create();
        client[k] = -9;
        if (wrtc_sdp_read(s, of, strlen(of)) == WRTC_OK)
        {
            init(&b, "B");
            wrtc_neg_track(&b, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
            wrtc_neg_track(&b, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, NULL, 0, NULL, NULL);
            if (wrtc_neg_remote_offer(&b, s) == WRTC_OK && wrtc_neg_answer(&b, NULL, 0, 0, resp) == WRTC_OK && per_text(resp, s, text, sizeof text) == WRTC_OK)
            {
                client[k] = b.dtls_client;
                if (!k)
                {
                    const WrtcSdpMedia* v = media_type(s, WRTC_SDP_VIDEO);
                    port_v = v ? v->port : -1;
                    mid_v = v && !strcmp(v->mid, "v");
                    bundle = s->n_bundle;
                    audio_ok = b.tracks[0].codec.pt == 111 && b.tracks[0].do_send && b.tracks[0].receive;
                    refused = b.tracks[1].refused && !b.tracks[1].do_send && !b.tracks[1].receive;
                }
            }
        }
        wrtc_sdp_destroy(s);
        wrtc_sdp_destroy(resp);
    }
    T_ASSERT(r, port_v == 0 && mid_v && bundle == 1 && refused, "video without a common codec: port %d, mid %d, BUNDLE %d, refused %d", port_v, mid_v, bundle, refused);
    T_ASSERT(r, audio_ok, "the audio beside it should go on");
    T_ASSERT(r, client[0] == 1 && client[1] == 0 && client[2] == 1, "DTLS role (client) by offer actpass/active/passive: %d %d %d", client[0], client[1], client[2]);
}

void test_neg_restart_ice(TestResult* r)
{
    /* Reinicio do ICE em sessao negociada: renova ufrag/pwd nos dois sentidos, rejeita mudanca de
     * trilhas/fingerprint/credenciais repetidas, e preserva o papel DTLS mesmo quando quem
     * respondeu na 1a troca passa a oferecer na 2a (RFC 8829 5.3.1). */
    static WrtcNegotiation a, b;
    static char text[64 * 1024];
    t_start(r);
    wrtc_neg_init(&a, "ufragA0", "initial-password-of-A-24c", "AA:BB:CC:01", "cname-a");
    wrtc_neg_init(&b, "ufragB0", "initial-password-of-B-24c", "AA:BB:CC:02", "cname-b");
    WrtcFormat h264 = WRTC_FMT_H264, opus = WRTC_FMT_OPUS;
    wrtc_neg_track(&a, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &h264, 1, "f", "v");
    wrtc_neg_track(&a, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, &opus, 1, "f", "a");
    wrtc_neg_data(&a);
    wrtc_neg_track(&b, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &h264, 1, "f", "v");
    wrtc_neg_track(&b, WRTC_SDP_AUDIO, WRTC_SDP_SENDRECV, &opus, 1, "f", "a");
    wrtc_neg_data(&b);

    WrtcSdp* s = wrtc_sdp_create();
    WrtcSdp* t = wrtc_sdp_create();
    T_ASSERT(r, s && t, "sdp");

    /* 1a troca normal: A oferece (servidor DTLS), B responde (cliente DTLS). */
    int ok0 = wrtc_neg_offer(&a, NULL, 0, 1, s) == WRTC_OK && per_text(s, t, text, sizeof text) == WRTC_OK &&
              wrtc_neg_remote_offer(&b, t) == WRTC_OK && wrtc_neg_answer(&b, NULL, 0, 1, s) == WRTC_OK &&
              per_text(s, t, text, sizeof text) == WRTC_OK && wrtc_neg_remote_answer(&a, t) == WRTC_OK;
    uint64_t session_a = a.session, version_a1 = a.version;
    uint32_t ssrc_a0 = a.tracks[0].ssrc;

    /* Validacoes de erro antes e durante reinicio. */
    int without_restart = wrtc_neg_offer(&a, NULL, 0, 1, s);
    int curta = wrtc_neg_restart_ice(&a, "cur", "new-password-of-A-with-24c");
    int repeated = wrtc_neg_restart_ice(&a, "ufragA0", "initial-password-of-A-24c");
    /* Oferta remota identica (mesmas credenciais ICE): recusada como renegociacao sem reinicio. */
    WrtcSdp* of_equal = wrtc_sdp_create();
    int r_equal = WRTC_ERROR;
    if (of_equal && wrtc_neg_restart_ice(&a, "ufragA1", "new-password-of-A-1-with-24c") == WRTC_OK &&
        wrtc_neg_offer(&a, NULL, 0, 1, s) == WRTC_OK && per_text(s, of_equal, text, sizeof text) == WRTC_OK)
    {
        for (int i = 0; i < of_equal->n_medias; i++)
        {
            strcpy(of_equal->medias[i].ice_ufrag, "ufragA0");
            strcpy(of_equal->medias[i].ice_pwd, "initial-password-of-A-24c");
        }
        r_equal = wrtc_neg_remote_offer(&b, of_equal);
    }
    /* Oferta remota com fingerprint alterado: recusada. */
    int r_fp = WRTC_ERROR;
    if (of_equal && per_text(s, of_equal, text, sizeof text) == WRTC_OK)
    {
        strcpy(of_equal->medias[0].fp, "FF:EE:DD:99");
        r_fp = wrtc_neg_remote_offer(&b, of_equal);
    }
    wrtc_sdp_destroy(of_equal);

    /* Rodada 1 de reinicio: A oferece -> B precisa renovar credenciais locais antes de responder. */
    int r1_of = per_text(s, t, text, sizeof text) == WRTC_OK ? wrtc_neg_remote_offer(&b, t) : WRTC_ERROR;
    int without_cred_b = wrtc_neg_answer(&b, NULL, 0, 1, s);
    int cred_b1 = wrtc_neg_restart_ice(&b, "ufragB1", "new-password-of-B-1-with-24c");
    int r1_ans = wrtc_neg_answer(&b, NULL, 0, 1, s);
    int r1_rem = r1_ans == WRTC_OK && per_text(s, t, text, sizeof text) == WRTC_OK ? wrtc_neg_remote_answer(&a, t) : WRTC_ERROR;
    int dtls_r1 = a.dtls_client == 0 && b.dtls_client == 1;

    /* Rodada 2 de reinicio: agora B (que era cliente DTLS!) inicia a oferta; A responde passive. */
    int cred_b2 = wrtc_neg_restart_ice(&b, "ufragB2", "new-password-of-B-2-with-24c");
    int r2_of = wrtc_neg_offer(&b, NULL, 0, 1, s);
    int r2_rem_of = r2_of == WRTC_OK && per_text(s, t, text, sizeof text) == WRTC_OK ? wrtc_neg_remote_offer(&a, t) : WRTC_ERROR;
    int cred_a2 = wrtc_neg_restart_ice(&a, "ufragA2", "new-password-of-A-2-with-24c");
    int r2_ans = wrtc_neg_answer(&a, NULL, 0, 1, s);
    WrtcSdpSetup setup_resp_a = WRTC_SDP_SETUP_NONE;
    int r2_rem_ans = WRTC_ERROR;
    if (r2_ans == WRTC_OK && per_text(s, t, text, sizeof text) == WRTC_OK)
    {
        setup_resp_a = t->medias[0].setup;
        r2_rem_ans = wrtc_neg_remote_answer(&b, t);
    }
    int dtls_r2 = a.dtls_client == 0 && b.dtls_client == 1;
    int preserved = a.session == session_a && a.version > version_a1 && a.tracks[0].ssrc == ssrc_a0 && a.controlando && !b.controlando;

    wrtc_sdp_destroy(s);
    wrtc_sdp_destroy(t);

    T_ASSERT(r, ok0, "1st swap");
    T_ASSERT(r, without_restart == WRTC_ERROR_STATE && curta == WRTC_ERROR_FORMAT && repeated == WRTC_ERROR_ARGUMENT,
             "local errors: without_restart %d, short %d, repeated %d", without_restart, curta, repeated);
    T_ASSERT(r, r_equal == WRTC_ERROR_STATE && r_fp == WRTC_ERROR_FORMAT, "remote refusals: equal %d, fp %d", r_equal, r_fp);
    T_ASSERT(r, r1_of == WRTC_OK && without_cred_b == WRTC_ERROR_STATE && cred_b1 == WRTC_OK && r1_ans == WRTC_OK && r1_rem == WRTC_OK && dtls_r1,
             "round 1: %d %d %d %d %d, dtls %d", r1_of, without_cred_b, cred_b1, r1_ans, r1_rem, dtls_r1);
    T_ASSERT(r, cred_b2 == WRTC_OK && r2_of == WRTC_OK && r2_rem_of == WRTC_OK && cred_a2 == WRTC_OK && r2_ans == WRTC_OK && r2_rem_ans == WRTC_OK,
             "round 2: %d %d %d %d %d %d", cred_b2, r2_of, r2_rem_of, cred_a2, r2_ans, r2_rem_ans);
    T_ASSERT(r, setup_resp_a == WRTC_SDP_PASSIVE && dtls_r2 && preserved,
             "A's setup=%d (expected PASSIVE), dtls %d, session/ssrc/ICE role %d", (int)setup_resp_a, dtls_r2, preserved);
}

/* Auditoria 3.3: variacoes de SDP que o reinicio exclusivo de ICE nao suporta. */
static void audit33_neg(TestResult* r, int variant)
{
    static WrtcNegotiation a, b, before;
    static char text[64 * 1024];
    t_start(r);
    init(&a, "A"); init(&b, "B");
    WrtcFormat f = WRTC_FMT_H264;
    wrtc_neg_track(&a, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &f, 1, "f", "v");
    wrtc_neg_track(&b, WRTC_SDP_VIDEO, WRTC_SDP_SENDRECV, &f, 1, "f", "v");
    WrtcSdp* s = wrtc_sdp_create();
    WrtcSdp* t = wrtc_sdp_create();
    int initial = s && t && wrtc_neg_offer(&a, NULL, 0, 1, s) == WRTC_OK;
    if (initial && variant == 10) strcat(s->medias[0].codecs[0].fmtp, ";sprop-parameter-sets=AbCd");
    if (initial) initial =
        per_text(s, t, text, sizeof text) == WRTC_OK && wrtc_neg_remote_offer(&b, t) == WRTC_OK &&
        wrtc_neg_answer(&b, NULL, 0, 1, s) == WRTC_OK && per_text(s, t, text, sizeof text) == WRTC_OK &&
        wrtc_neg_remote_answer(&a, t) == WRTC_OK;
    int result = WRTC_ERROR, preserved = 0;
    if (initial && variant == 3)
    {
        int role = b.controlando;
        if (wrtc_neg_restart_ice(&b, "auditoriaB1", "new-audit-password-B-24-characters") == WRTC_OK)
            result = wrtc_neg_offer(&b, NULL, 0, 1, s);
        preserved = b.controlando == role;
    }
    else if (initial && variant == 9)
    {
        if (wrtc_neg_restart_ice(&a, "auditoriaA1", "new-audit-password-A-24-characters") == WRTC_OK &&
            wrtc_neg_offer(&a, NULL, 0, 1, s) == WRTC_OK && per_text(s, t, text, sizeof text) == WRTC_OK &&
            wrtc_neg_remote_offer(&b, t) == WRTC_OK &&
            wrtc_neg_restart_ice(&b, "auditoriaB1", "new-audit-password-B-24-characters") == WRTC_OK &&
            wrtc_neg_answer(&b, NULL, 0, 1, s) == WRTC_OK)
        {
            s->medias[0].codecs[0].pt = 120;
            before = a;
            if (per_text(s, t, text, sizeof text) == WRTC_OK) result = wrtc_neg_remote_answer(&a, t);
            preserved = memcmp(&a, &before, sizeof a) == 0;
        }
    }
    else if (initial && wrtc_neg_restart_ice(&a, "auditoriaA1", "new-audit-password-A-24-characters") == WRTC_OK &&
             wrtc_neg_offer(&a, NULL, 0, 1, s) == WRTC_OK)
    {
        if (variant == 0) { s->medias[0].codecs[0].pt = 120; s->medias[0].n_codecs = 1; }
        if (variant == 1) s->medias[0].direction = WRTC_SDP_INACTIVE;
        if (variant == 2) strcpy(s->medias[0].ice_pwd, b.pwd_remote);
        if (variant == 4) strcpy(s->medias[0].ice_ufrag, b.ufrag_remote);
        if (variant == 5) strcpy(s->medias[0].codecs[0].fmtp, "packetization-mode=1;profile-level-id=64001f");
        if (variant == 10)
        {
            char* value = strstr(s->medias[0].codecs[0].fmtp, "sprop-parameter-sets=AbCd");
            if (value) memcpy(value + strlen("sprop-parameter-sets="), "aBcD", 4);
        }
        if (variant == 6) s->medias[0].ext[0].id = 12;
        if (variant == 7) s->medias[0].n_codecs = 1;
        if (variant == 8)
        {
            char fmtp[160]; strcpy(fmtp, s->medias[0].codecs[0].fmtp);
            char* sep = strchr(fmtp, ';');
            if (sep) { *sep = 0; snprintf(s->medias[0].codecs[0].fmtp, sizeof fmtp, "%s; %s", sep + 1, fmtp); }
        }
        before = b;
        if (per_text(s, t, text, sizeof text) == WRTC_OK) result = wrtc_neg_remote_offer(&b, t);
        preserved = memcmp(&b, &before, sizeof b) == 0;
    }
    wrtc_sdp_destroy(s); wrtc_sdp_destroy(t);
    T_ASSERT(r, initial, "negociacao inicial");
    if (variant == 8) T_ASSERT(r, result == WRTC_OK, "an equivalent fmtp must be accepted: rc=%d", result);
    else if (variant == 3)
        T_ASSERT(r, result == WRTC_OK && preserved, "restart changed the ICE role without conflict: rc=%d kept=%d", result, preserved);
    else
        T_ASSERT(r, result < 0 && preserved, "restart accepted an unsupported change (variant %d): rc=%d state_kept=%d", variant, result, preserved);
}
void test_neg_restart_refuses_pt(TestResult* r) { audit33_neg(r, 0); }
void test_neg_restart_refuses_direction(TestResult* r) { audit33_neg(r, 1); }
void test_neg_restart_requires_both_credentials(TestResult* r) { audit33_neg(r, 2); }
void test_neg_restart_preserves_role(TestResult* r) { audit33_neg(r, 3); }

void test_neg_restart_ufrag_new(TestResult* r) { audit33_neg(r, 4); }
void test_neg_restart_refuses_fmtp(TestResult* r) { audit33_neg(r, 5); if (r->ok) audit33_neg(r, 10); }
void test_neg_restart_refuses_extension(TestResult* r) { audit33_neg(r, 6); }
void test_neg_restart_refuses_rtx(TestResult* r) { audit33_neg(r, 7); }
void test_neg_restart_fmtp_equivalent(TestResult* r) { audit33_neg(r, 8); }
void test_neg_restart_response_altered(TestResult* r) { audit33_neg(r, 9); }
