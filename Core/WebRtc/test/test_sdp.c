//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Sdp (etapa 2.1): leitura e escrita do SDP contra ofertas e respostas REAIS do
//  Chrome 155 (test/data/sdp, capturadas por test/tools/capture_sdp.py), montagem
//  de uma resposta do servidor, candidatos, perfis H.264, recusa de entrada malformada e
//  robustez com o texto cortado e corrompido em todos os pontos.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "sdp/wrtc_sdp.h"
#include "crypto/wrtc_crypto.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char* FIXTURES[] = {
    "sdp/chrome155_offer_av_dc.sdp", "sdp/chrome155_offer_av_dc_candidates.sdp", "sdp/chrome155_answer_av_dc.sdp",
    "sdp/chrome155_offer_dc_only.sdp", "sdp/chrome155_offer_receives_video.sdp" };
#define NFIX ((int)(sizeof FIXTURES / sizeof FIXTURES[0]))

/* Modelos iguais (mesmo processo, tudo zerado antes de preencher: memcmp vale). */
static int models_equal(const WrtcSdp* a, const WrtcSdp* b)
{
    WrtcSdp x = *a, y = *b;
    x.medias = y.medias = NULL;
    return memcmp(&x, &y, sizeof x) == 0 && a->n_medias == b->n_medias &&
           memcmp(a->medias, b->medias, sizeof(WrtcSdpMedia) * (size_t)a->n_medias) == 0;
}

void test_sdp_read_offer_real_of_chrome(TestResult* r)
{
    size_t n = 0;
    char v[32];
    WrtcH264Profile p;
    t_start(r);
    char* txt = wrtc_test_read_data("sdp/chrome155_offer_av_dc_candidates.sdp", &n);
    T_ASSERT(r, txt != NULL, "fixture not found");
    WrtcSdp* s = wrtc_sdp_create();
    int rc = wrtc_sdp_read(s, txt, n);
    free(txt);
    if (rc != WRTC_OK) { wrtc_sdp_destroy(s); T_ASSERT(r, 0, "read failed: %s", wrtc_error_text(rc)); }

    int ok = s->n_medias == 3 && s->n_bundle == 3 && strcmp(s->bundle[0], "0") == 0 && strcmp(s->bundle[2], "2") == 0 &&
             s->session_id == 2204709338771491612ULL && s->session_version == 2 && s->extmap_allow_mixed;
    const WrtcSdpMedia* a = &s->medias[0];
    const WrtcSdpMedia* vd = &s->medias[1];
    const WrtcSdpMedia* ap = &s->medias[2];
    char msg[200] = "";
    #define CHECK(c, m) do { if (ok && !(c)) { ok = 0; snprintf(msg, sizeof msg, "%s", m); } } while (0)
    CHECK(ok, "session: 3 media, BUNDLE 0 1 2, id and version");
    CHECK(a->type == WRTC_SDP_AUDIO && strcmp(a->mid, "0") == 0 && a->port == 9 && strcmp(a->protocol, "UDP/TLS/RTP/SAVPF") == 0, "audio: type, mid, port, protocol");
    CHECK(strcmp(a->ice_ufrag, "XqYq") == 0 && strcmp(a->ice_pwd, "81ErbThZEhIqvIgusVIsy4w9") == 0 && a->ice_trickle, "audio: ICE");
    CHECK(strcmp(a->fp_alg, "sha-256") == 0 && strncmp(a->fp, "DE:D2:8D:52", 11) == 0 && strlen(a->fp) == 95 && a->setup == WRTC_SDP_ACTPASS, "audio: fingerprint and setup");
    CHECK(a->rtcp_mux && a->rtcp_rsize && a->direction == WRTC_SDP_SENDRECV, "audio: rtcp-mux, rsize, direcao");
    CHECK(a->n_codecs == 8 && a->codecs[0].pt == 111 && strcmp(a->codecs[0].name, "opus") == 0 && a->codecs[0].clock_rate == 48000 && a->codecs[0].channels == 2, "audio: opus/48000/2 first of 8");
    CHECK(strcmp(a->codecs[0].fmtp, "minptime=10;useinbandfec=1") == 0 && wrtc_sdp_codec_has_fb(&a->codecs[0], "transport-cc"), "audio: opus fmtp and rtcp-fb");
    CHECK(a->n_ext == 4 && a->ext[0].id == 1 && strcmp(a->ext[0].uri, "urn:ietf:params:rtp-hdrext:ssrc-audio-level") == 0, "audio: extmap");
    CHECK(a->n_ssrc == 1 && a->ssrc[0].ssrc == 1502651124u && strcmp(a->ssrc[0].cname, "N7lzdpgVj7zsxsfA") == 0, "audio: ssrc and cname");
    CHECK(a->n_candidates == 1 && strcmp(a->candidates[0].type, "host") == 0 && a->candidates[0].port == 59025 &&
            a->candidates[0].priority == 2113937151u && strstr(a->candidates[0].address, ".local") != NULL && a->candidates[0].generation == 0, "audio: mDNS candidate");
    CHECK(vd->type == WRTC_SDP_VIDEO && strcmp(vd->mid, "1") == 0 && vd->n_codecs == 25 && vd->n_ext == 11, "video: 25 formats and 11 extmap");
    const WrtcSdpCodec* vp8 = wrtc_sdp_codec_by_pt(vd, 96);
    CHECK(vp8 && strcmp(vp8->name, "VP8") == 0 && vp8->clock_rate == 90000 && vp8->n_fb == 5 && wrtc_sdp_codec_has_fb(vp8, "nack pli") && wrtc_sdp_codec_has_fb(vp8, "ccm fir"), "video: VP8 with 5 rtcp-fb");
    CHECK(wrtc_sdp_rtx_for(vd, 96) == 97 && wrtc_sdp_rtx_for(vd, 102) == 103 && wrtc_sdp_rtx_for(vd, 45) == 46 && wrtc_sdp_rtx_for(vd, 124) == -1, "video: RTX pairs (apt)");
    const WrtcSdpCodec* h = wrtc_sdp_codec_by_pt(vd, 108);
    CHECK(h && strcmp(h->name, "H264") == 0 && wrtc_sdp_h264_profile(h->fmtp, &p) == WRTC_OK && wrtc_h264_constrained_baseline(&p) && p.packetization_mode == 1 && p.level_idc == 0x1f, "video: H264 108 = Constrained Baseline 3.1, mode 1");
    CHECK(wrtc_sdp_fmtp_value(wrtc_sdp_codec_by_pt(vd, 45)->fmtp, "profile", v, sizeof v) == WRTC_OK && strcmp(v, "0") == 0, "video: AV1 profile=0");
    CHECK(vd->n_groups == 1 && strcmp(vd->groups[0].semantics, "FID") == 0 && vd->groups[0].n == 2 && vd->groups[0].ssrcs[0] == 4098025031u && vd->groups[0].ssrcs[1] == 88954270u, "video: ssrc-group FID");
    CHECK(ap->type == WRTC_SDP_APPLICATION && strcmp(ap->protocol, "UDP/DTLS/SCTP") == 0 && strcmp(ap->format_app, "webrtc-datachannel") == 0 &&
            ap->sctp_port == 5000 && ap->max_message == 262144 && strcmp(ap->mid, "2") == 0, "aplicacao: SCTP 5000, 262144, mid 2");
    #undef CHECK
    wrtc_sdp_destroy(s);
    T_ASSERT(r, ok, "Chrome offer read wrong: %s", msg);
}

void test_sdp_there_e_return_stable(TestResult* r)
{
    static char buf1[65536], buf2[65536];
    t_start(r);
    WrtcSdp* s1 = wrtc_sdp_create();
    WrtcSdp* s2 = wrtc_sdp_create();
    T_ASSERT(r, s1 && s2, "create");
    for (int i = 0; i < NFIX; i++)
    {
        size_t n = 0;
        char* txt = wrtc_test_read_data(FIXTURES[i], &n);
        int ok = txt != NULL;
        int rc1 = ok ? wrtc_sdp_read(s1, txt, n) : -1;
        free(txt);
        int n1 = rc1 == WRTC_OK ? wrtc_sdp_write(s1, buf1, sizeof buf1) : -1;
        int rc2 = n1 > 0 ? wrtc_sdp_read(s2, buf1, (size_t)n1) : -1;
        int n2 = rc2 == WRTC_OK ? wrtc_sdp_write(s2, buf2, sizeof buf2) : -1;
        int equal = n2 > 0 && models_equal(s1, s2) && n1 == n2 && memcmp(buf1, buf2, (size_t)n1) == 0;
        if (!equal) { wrtc_sdp_destroy(s1); wrtc_sdp_destroy(s2); }
        T_ASSERT(r, equal, "%s: the round trip changed the model (read=%d write=%d read2=%d write2=%d)", FIXTURES[i], rc1, n1, rc2, n2);
    }
    wrtc_sdp_destroy(s1);
    wrtc_sdp_destroy(s2);
}

void test_sdp_response_of_chrome(TestResult* r)
{
    size_t n = 0;
    t_start(r);
    char* txt = wrtc_test_read_data("sdp/chrome155_answer_av_dc.sdp", &n);
    T_ASSERT(r, txt != NULL, "fixture");
    WrtcSdp* s = wrtc_sdp_create();
    int rc = wrtc_sdp_read(s, txt, n);
    free(txt);
    int ok = rc == WRTC_OK && s->n_medias == 3 &&
             s->medias[0].setup == WRTC_SDP_ACTIVE && s->medias[0].direction == WRTC_SDP_RECVONLY &&
             s->medias[1].direction == WRTC_SDP_RECVONLY && s->medias[1].n_codecs == 25 && s->medias[0].n_ssrc == 0 &&
             s->medias[2].sctp_port == 5000 && s->medias[0].n_candidates == 0;
    wrtc_sdp_destroy(s);
    T_ASSERT(r, ok, "Chrome answer: setup active, recvonly, without ssrc and candidates (rc=%d)", rc);
}

void test_sdp_build_response_of_server(TestResult* r)
{
    static char buf[16384];
    t_start(r);
    WrtcCertificate* cert = wrtc_certificate_generate();
    WrtcSdp* s = wrtc_sdp_create();
    WrtcSdp* l = wrtc_sdp_create();
    T_ASSERT(r, cert && s && l, "create");
    s->session_id = 4611686018427387904ULL; s->session_version = 1;
    s->n_bundle = 2; strcpy(s->bundle[0], "0"); strcpy(s->bundle[1], "1");
    WrtcSdpMedia* v = wrtc_sdp_new_media(s, WRTC_SDP_VIDEO);
    strcpy(v->mid, "0"); strcpy(v->ice_ufrag, "srv1"); strcpy(v->ice_pwd, "password-of-the-server-22c");
    strcpy(v->fp_alg, "sha-256"); strcpy(v->fp, wrtc_certificate_fingerprint(cert)); v->setup = WRTC_SDP_PASSIVE;
    v->direction = WRTC_SDP_SENDONLY; v->rtcp_mux = v->rtcp_rsize = 1;
    WrtcSdpCodec* c = wrtc_sdp_new_codec(v, 102, "H264", 90000, 0);
    strcpy(c->fmtp, "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f");
    strcpy(c->fb[c->n_fb++], "nack"); strcpy(c->fb[c->n_fb++], "nack pli"); strcpy(c->fb[c->n_fb++], "transport-cc");
    c = wrtc_sdp_new_codec(v, 103, "rtx", 90000, 0);
    strcpy(c->fmtp, "apt=102");
    v->n_ext = 1; v->ext[0].id = 3; strcpy(v->ext[0].uri, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01");
    v->n_ssrc = 2; v->ssrc[0].ssrc = 11111; strcpy(v->ssrc[0].cname, "server"); v->ssrc[1].ssrc = 22222; strcpy(v->ssrc[1].cname, "server");
    v->n_groups = 1; strcpy(v->groups[0].semantics, "FID"); v->groups[0].n = 2; v->groups[0].ssrcs[0] = 11111; v->groups[0].ssrcs[1] = 22222;
    v->n_candidates = 1; strcpy(v->candidates[0].foundation, "1"); v->candidates[0].component = 1; strcpy(v->candidates[0].transport, "udp");
    v->candidates[0].priority = 2130706431u; strcpy(v->candidates[0].address, "192.168.0.50"); v->candidates[0].port = 50000;
    strcpy(v->candidates[0].type, "host"); v->candidates[0].generation = -1; v->end_of_candidates = 1;
    WrtcSdpMedia* a = wrtc_sdp_new_media(s, WRTC_SDP_APPLICATION);
    strcpy(a->mid, "1"); strcpy(a->ice_ufrag, "srv1"); strcpy(a->ice_pwd, "password-of-the-server-22c");
    strcpy(a->fp_alg, "sha-256"); strcpy(a->fp, v->fp); a->setup = WRTC_SDP_PASSIVE; a->sctp_port = 5000; a->max_message = 262144;

    int n = wrtc_sdp_write(s, buf, sizeof buf);
    int ok = n > 0 && strstr(buf, "m=video 9 UDP/TLS/RTP/SAVPF 102 103\r\n") && strstr(buf, "a=setup:passive\r\n") &&
             strstr(buf, "a=rtpmap:102 H264/90000\r\n") && strstr(buf, "a=fmtp:103 apt=102\r\n") && strstr(buf, "a=ssrc-group:FID 11111 22222\r\n") &&
             strstr(buf, "a=candidate:1 1 udp 2130706431 192.168.0.50 50000 typ host\r\n") && strstr(buf, "a=end-of-candidates\r\n") &&
             strstr(buf, "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n") && strstr(buf, "a=sctp-port:5000\r\n") && strstr(buf, "a=sendonly\r\n");
    int rc = n > 0 ? wrtc_sdp_read(l, buf, (size_t)n) : -1;
    int equal = rc == WRTC_OK && models_equal(s, l);
    int fits = wrtc_sdp_write(s, buf, 100);
    wrtc_sdp_destroy(s); wrtc_sdp_destroy(l); wrtc_certificate_destroy(cert);
    T_ASSERT(r, ok, "answer built without the expected lines:\n%.400s", buf);
    T_ASSERT(r, equal, "the answer written and read back does not give the same model (rc=%d)", rc);
    T_ASSERT(r, fits == WRTC_ERROR_SHORT, "a small buffer must give WRTC_ERROR_SHORT, gave %d", fits);
}

void test_sdp_candidate_there_e_return(TestResult* r)
{
    static const char* good[] = {
        "candidate:842163049 1 udp 1677729535 203.0.113.7 46154 typ srflx raddr 192.168.1.10 rport 46154 generation 0 ufrag abcd network-cost 10",
        "a=candidate:3710381253 1 udp 2113937151 93ef6932-d28c-4e6e-b54c-cd47680141d3.local 59025 typ host generation 0 network-cost 999\r\n",
        "candidate:1 1 UDP 2130706431 2001:db8::1 3478 typ host",
        "candidate:5 1 udp 16777215 198.51.100.4 3478 typ relay raddr 0.0.0.0 rport 0" };
    static const char* bad[] = {
        "candidate:1 1 udp 2130706431 1.2.3.4 3478 host", "candidate:1 1 udp 2130706431 1.2.3.4 70000 typ host",
        "candidate:1 1 udp abc 1.2.3.4 3478 typ host", "cand:1 1 udp 1 1.2.3.4 1 typ host", "candidate:1 1 udp 1 1.2.3.4 1 typ host raddr",
        "candidate:", "" };
    char buf[512];
    WrtcSdpCandidate a, b;
    t_start(r);
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++)
    {
        T_ASSERT(r, wrtc_sdp_candidate_read(good[i], &a) == WRTC_OK, "valid candidate refused: %s", good[i]);
        T_ASSERT(r, wrtc_sdp_candidate_write(&a, buf, sizeof buf) > 0 && wrtc_sdp_candidate_read(buf, &b) == WRTC_OK && memcmp(&a, &b, sizeof a) == 0, "the round trip changed: %s -> %s", good[i], buf);
    }
    wrtc_sdp_candidate_read(good[0], &a);
    T_ASSERT(r, strcmp(a.type, "srflx") == 0 && strcmp(a.raddr, "192.168.1.10") == 0 && a.rport == 46154 && a.port == 46154 && a.priority == 1677729535u, "srflx fields");
    wrtc_sdp_candidate_read(good[2], &a);
    T_ASSERT(r, strcmp(a.transport, "udp") == 0 && strcmp(a.address, "2001:db8::1") == 0, "lowercase transport and IPv6");
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        T_ASSERT(r, wrtc_sdp_candidate_read(bad[i], &a) != WRTC_OK, "malformed candidate accepted: \"%s\"", bad[i]);
}

void test_sdp_profiles_h264(TestResult* r)
{
    WrtcH264Profile a, b;
    t_start(r);
    T_ASSERT(r, wrtc_sdp_h264_profile("profile-level-id=42e01f;packetization-mode=1", &a) == WRTC_OK && wrtc_h264_constrained_baseline(&a), "42e01f is Constrained Baseline");
    T_ASSERT(r, wrtc_sdp_h264_profile("profile-level-id=42001f;packetization-mode=1", &b) == WRTC_OK && !wrtc_h264_constrained_baseline(&b), "42001f is Baseline (not Constrained)");
    T_ASSERT(r, !wrtc_h264_compatible(&a, &b), "Baseline x Constrained Baseline are not the same profile");
    wrtc_sdp_h264_profile("profile-level-id=42e034;packetization-mode=1", &b);
    T_ASSERT(r, wrtc_h264_compatible(&a, &b) && b.level_idc == 0x34, "the same profile with a different level is compatible");
    wrtc_sdp_h264_profile("profile-level-id=42e01f;packetization-mode=0", &b);
    T_ASSERT(r, !wrtc_h264_compatible(&a, &b), "a different packetization-mode is not compatible");
    wrtc_sdp_h264_profile("profile-level-id=4de01f;packetization-mode=1", &b);
    T_ASSERT(r, wrtc_h264_compatible(&a, &b), "4de01f (Main with constraint_set1) is Constrained Baseline");
    wrtc_sdp_h264_profile("profile-level-id=4d001f;packetization-mode=1", &b);
    T_ASSERT(r, !wrtc_h264_constrained_baseline(&b) && !wrtc_h264_compatible(&a, &b), "4d001f is Main");
    T_ASSERT(r, wrtc_sdp_h264_profile("packetization-mode=1", &b) == WRTC_OK && b.profile_idc == 0x42 && b.level_idc == 0x0a, "without profile-level-id it means 42000a (RFC 6184)");
    T_ASSERT(r, wrtc_sdp_h264_profile("profile-level-id=42e0", &b) != WRTC_OK && wrtc_sdp_h264_profile("profile-level-id=zz001f", &b) != WRTC_OK, "profile-level-id invalido recusado");
    T_ASSERT(r, wrtc_sdp_h264_profile("level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=64001f", &b) == WRTC_OK && b.level_asymmetry && b.profile_idc == 0x64, "High with level-asymmetry");
}

void test_sdp_fmtp_value(TestResult* r)
{
    char v[32];
    t_start(r);
    T_ASSERT(r, wrtc_sdp_fmtp_value("minptime=10;useinbandfec=1", "useinbandfec", v, sizeof v) == WRTC_OK && strcmp(v, "1") == 0, "useinbandfec");
    T_ASSERT(r, wrtc_sdp_fmtp_value("minptime=10; useinbandfec=1", "useinbandfec", v, sizeof v) == WRTC_OK && strcmp(v, "1") == 0, "space after the ;");
    T_ASSERT(r, wrtc_sdp_fmtp_value("apt=96", "apt", v, sizeof v) == WRTC_OK && strcmp(v, "96") == 0, "apt");
    T_ASSERT(r, wrtc_sdp_fmtp_value("xapt=96", "apt", v, sizeof v) != WRTC_OK, "a partial name does not match");
    T_ASSERT(r, wrtc_sdp_fmtp_value("a=1", "b", v, sizeof v) != WRTC_OK && v[0] == '\0', "missing");
    T_ASSERT(r, wrtc_sdp_fmtp_value("a=12345678901234567890", "a", v, 8) == WRTC_ERROR_SUPPORT, "a value that does not fit is not truncated");
}

void test_sdp_refuses_malformed(TestResult* r)
{
    static const char* bad[] = {
        "", "\r\n\r\n", "x=0\r\n", "v=1\r\n", "s=-\r\nv=0\r\n", "v=0\r\nm=audio abc UDP/TLS/RTP/SAVPF 111\r\n",
        "v=0\r\nm=audio 70000 UDP/TLS/RTP/SAVPF 111\r\n", "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 200\r\n",
        "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111 111\r\n", "v=0\r\nno equals\r\n", "v=0\r\nA=uppercase\r\n",
        "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=fingerprint:sha-256\r\n", "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=setup:whatever\r\n",
        "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=rtpmap:111 opus\r\n", "v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=candidate:1 1 udp 1 1.2.3.4 1 host\r\n",
        "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=extmap:0 urn:x\r\n", "v=0\r\no=- abc 2 IN IP4 127.0.0.1\r\n" };
    static char large[6000];
    t_start(r);
    WrtcSdp* s = wrtc_sdp_create();
    T_ASSERT(r, s != NULL, "create");
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
    {
        int rc = wrtc_sdp_read(s, bad[i], strlen(bad[i]));
        if (rc >= 0) { wrtc_sdp_destroy(s); T_ASSERT(r, 0, "malformed SDP accepted (case %zu): %s", i, bad[i]); }
    }
    /* linha longa demais */
    strcpy(large, "v=0\r\na=x:");
    memset(large + 9, 'y', sizeof large - 12);
    large[sizeof large - 3] = '\r'; large[sizeof large - 2] = '\n'; large[sizeof large - 1] = '\0';
    int rc = wrtc_sdp_read(s, large, strlen(large));
    wrtc_sdp_destroy(s);
    T_ASSERT(r, rc == WRTC_ERROR_SUPPORT, "a 6000-byte line had to give WRTC_ERROR_SUPPORT, gave %d", rc);
}

void test_sdp_limits_explicit(TestResult* r)
{
    static char t[8192];
    int n;
    t_start(r);
    WrtcSdp* s = wrtc_sdp_create();
    /* 49 formatos numa linha m= (limite 48) */
    n = sprintf(t, "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF");
    for (int i = 0; i < 49; i++) n += sprintf(t + n, " %d", 50 + i);
    strcpy(t + n, "\r\n");
    int rc1 = wrtc_sdp_read(s, t, strlen(t));
    /* 17 midias (limite 16) */
    n = sprintf(t, "v=0\r\n");
    for (int i = 0; i < 17; i++) n += sprintf(t + n, "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=mid:%d\r\n", i);
    int rc2 = wrtc_sdp_read(s, t, strlen(t));
    /* 11 rtcp-fb para o mesmo PT (limite 10) */
    n = sprintf(t, "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=rtpmap:96 VP8/90000\r\n");
    for (int i = 0; i < 11; i++) n += sprintf(t + n, "a=rtcp-fb:96 fb%d\r\n", i);
    int rc3 = wrtc_sdp_read(s, t, strlen(t));
    wrtc_sdp_destroy(s);
    T_ASSERT(r, rc1 == WRTC_ERROR_SUPPORT && rc2 == WRTC_ERROR_SUPPORT && rc3 == WRTC_ERROR_SUPPORT,
             "exceeding the limits must give WRTC_ERROR_SUPPORT (formats=%d media=%d rtcp-fb=%d)", rc1, rc2, rc3);
}

/* Mais candidatos que WRTC_SDP_MAX_CANDIDATES numa midia: os validos alem do limite sao contados
 * e descartados, sem recusar a oferta (11/11: com o WSL ligado o Chrome ofereceu 42 candidatos e o
 * SDP inteiro era recusado). Candidato malformado depois do limite continua recusando. */
void test_sdp_candidates_beyond_of_limit(TestResult* r)
{
    static char t[16384];
    t_start(r);
    WrtcSdp* s = wrtc_sdp_create();
    T_ASSERT(r, s != NULL, "create");
    int n = sprintf(t, "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:0\r\na=rtpmap:96 VP8/90000\r\n");
    for (int i = 0; i < 40; i++)
        n += sprintf(t + n, "a=candidate:%d 1 udp %u 10.0.%d.%d %d typ host generation 0\r\n",
                     1000 + i, 2122260223u - (unsigned)i, i / 200, 1 + i % 200, 50000 + i);
    int rc1 = wrtc_sdp_read(s, t, (size_t)n);
    int stored = s->n_medias ? s->medias[0].n_candidates : -1, ignored = s->n_medias ? s->medias[0].candidates_ignored : -1;
    int port0 = stored > 0 ? s->medias[0].candidates[0].port : 0, last_value = stored > 0 ? s->medias[0].candidates[stored - 1].port : 0;
    sprintf(t + n, "a=candidate:9 1 udp 1 10.9.9.9 typ host\r\n");   /* sem a porta */
    int rc2 = wrtc_sdp_read(s, t, strlen(t));
    wrtc_sdp_destroy(s);
    T_ASSERT(r, rc1 == WRTC_OK, "40 valid candidates made the SDP be refused: %d", rc1);
    T_ASSERT(r, stored == WRTC_SDP_MAX_CANDIDATES && ignored == 40 - WRTC_SDP_MAX_CANDIDATES,
             "kept %d (expected %d) and ignored %d (expected %d)", stored, WRTC_SDP_MAX_CANDIDATES, ignored, 40 - WRTC_SDP_MAX_CANDIDATES);
    T_ASSERT(r, port0 == 50000 && last_value == 50000 + WRTC_SDP_MAX_CANDIDATES - 1, "the first ones remain, in order (ports %d..%d)", port0, last_value);
    T_ASSERT(r, rc2 == WRTC_ERROR_FORMAT, "a malformed candidate after the limit must refuse: %d", rc2);
}

void test_sdp_cut_e_corrupted_not_split(TestResult* r)
{
    size_t n = 0;
    t_start(r);
    char* original = wrtc_test_read_data("sdp/chrome155_offer_av_dc_candidates.sdp", &n);
    T_ASSERT(r, original != NULL, "fixture");
    char* copy = (char*)malloc(n + 1);
    WrtcSdp* s = wrtc_sdp_create();
    int accepted = 0, refused_count = 0;
    /* cortado em cada byte: cada prefixo e lido sem estourar nada (aceito ou recusado) */
    for (size_t k = 0; k <= n; k++)
    {
        memcpy(copy, original, k);
        if (wrtc_sdp_read(s, copy, k) == WRTC_OK) accepted++; else refused_count++;
    }
    /* 3000 corrupcoes aleatorias de 1 a 8 bytes (semente fixa: reproduzivel) */
    srand(20261020);
    for (int i = 0; i < 3000; i++)
    {
        memcpy(copy, original, n);
        int nblocks = 1 + rand() % 8;
        for (int j = 0; j < nblocks; j++) copy[(size_t)rand() % n] = (char)(rand() & 0xFF);
        if (wrtc_sdp_read(s, copy, n) == WRTC_OK) accepted++; else refused_count++;
    }
    /* o original continua sendo lido depois de tudo */
    int rc = wrtc_sdp_read(s, original, n);
    wrtc_sdp_destroy(s);
    free(copy); free(original);
    T_ASSERT(r, rc == WRTC_OK, "the same object stopped reading the valid SDP after the corruptions");
    T_ASSERT(r, accepted > 0 && refused_count > 0, "expected accepted and refused ones (accepted=%d refused=%d)", accepted, refused_count);
}

void test_sdp_fmtp_long_remove_only_o_codec(TestResult* r)
{
    /* A14 (pendencia 4.3): fmtp maior que o campo recusava o SDP inteiro. Agora so aquele codec sai
     * da lista (contado em codecs_ignorados); os outros seguem, e na escrita ele nao aparece. No
     * limite: 159 bytes cabem, 160 nao (o campo tem 160 com o terminador). */
    static char t[8192], fmtp_fits[200], fmtp_long[400], output[16384];
    t_start(r);
    memset(fmtp_fits, 0, sizeof fmtp_fits); memset(fmtp_long, 0, sizeof fmtp_long);
    int k = sprintf(fmtp_fits, "profile-level-id=42e01f;x=");
    while (k < (int)sizeof(((WrtcSdpCodec*)0)->fmtp) - 1) fmtp_fits[k++] = 'a';
    k = sprintf(fmtp_long, "profile-level-id=42e01f;sprop-parameter-sets=");
    while (k < (int)sizeof(((WrtcSdpCodec*)0)->fmtp)) fmtp_long[k++] = 'b';
    int n = sprintf(t, "v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96 102 103 104\r\na=mid:0\r\n"
                       "a=rtpmap:96 VP8/90000\r\na=rtpmap:102 H264/90000\r\na=fmtp:102 %s\r\n"
                       "a=rtpmap:103 rtx/90000\r\na=fmtp:103 apt=102\r\n"
                       "a=rtpmap:104 H264/90000\r\na=fmtp:104 %s\r\na=rtcp-fb:102 nack\r\n", fmtp_long, fmtp_fits);
    WrtcSdp* s = wrtc_sdp_create();
    T_ASSERT(r, s != NULL, "create");
    int rc = wrtc_sdp_read(s, t, (size_t)n);
    const WrtcSdpMedia* m = s->n_medias ? &s->medias[0] : NULL;
    int ncod = m ? m->n_codecs : -1, ign = m ? m->codecs_ignored : -1;
    const WrtcSdpCodec* c96 = m ? wrtc_sdp_codec_by_pt(m, 96) : NULL;
    const WrtcSdpCodec* c102 = m ? wrtc_sdp_codec_by_pt(m, 102) : NULL;
    const WrtcSdpCodec* c104 = m ? wrtc_sdp_codec_by_pt(m, 104) : NULL;
    int fits_whole = c104 && strlen(c104->fmtp) == sizeof(c104->fmtp) - 1 && strcmp(c104->fmtp, fmtp_fits) == 0;
    int w = rc == WRTC_OK ? wrtc_sdp_write(s, output, sizeof output) : -1;
    int without_102 = w > 0 && !strstr(output, "a=rtpmap:102") && !strstr(output, "a=fmtp:102") && strstr(output, "a=rtpmap:96 VP8");
    wrtc_sdp_destroy(s);
    T_ASSERT(r, rc == WRTC_OK, "the long fmtp of one codec refused the whole SDP: %d", rc);
    T_ASSERT(r, !c102 && c96 && ncod == 3 && ign == 1, "only the long-fmtp codec should be removed (102 %p, 96 %p, %d codecs, %d ignored)", (void*)c102, (void*)c96, ncod, ign);
    T_ASSERT(r, fits_whole, "the %d-byte fmtp (the maximum) should fit whole", (int)sizeof(((WrtcSdpCodec*)0)->fmtp) - 1);
    T_ASSERT(r, without_102, "the write should come out without the removed codec (%d)", w);
}
