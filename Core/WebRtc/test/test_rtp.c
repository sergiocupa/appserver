//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Rtp (etapa 2.7): pacote RTP com extensoes e RTCP composto com o feedback do WebRTC.
//
//  Fixtura real: test/data/rtp/chrome155_capture.bin, gravada pelo capture_rtp.py com o
//  Chrome 155 de verdade do outro lado da NOSSA pilha (ICE, DTLS-SRTP, SRTP): o RTP e o RTCP
//  que o Chrome mandou, ja em claro. A nossa ponta mandou ao Chrome um video sintetico com
//  SEQ de 1000 em diante e transport-cc de 0 em diante, sem os pacotes de SEQ terminado em 7:
//  e por isso que o feedback dele (NACK, TWCC, RR, PLI) pode ser conferido contra o que se sabe.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "test_util.h"
#include "rtp/wrtc_rtp.h"
#include "rtp/wrtc_rtcp.h"
#include "sdp/wrtc_sdp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OUR_SSRC 0x5EED0001u
#define MAX_REG    4096

typedef struct Registry { char type; const uint8_t* d; size_t n; } Registry;

typedef struct Capture
{
    char*    bruto;
    Registry r[MAX_REG];
    int      n;
    WrtcSdp* offer;
} Capture;

static void capture_free(Capture* c)
{
    if (!c) return;
    free(c->bruto);
    wrtc_sdp_destroy(c->offer);
    free(c);
}

static Capture* capture_read(void)
{
    size_t n = 0, ns = 0;
    Capture* c = (Capture*)calloc(1, sizeof(Capture));
    if (!c) return NULL;
    c->bruto = wrtc_test_read_data("rtp/chrome155_capture.bin", &n);
    char* sdp = wrtc_test_read_data("rtp/chrome155_offer.sdp", &ns);
    c->offer = wrtc_sdp_create();
    int ok = c->bruto && sdp && c->offer && wrtc_sdp_read(c->offer, sdp, ns) == WRTC_OK;
    free(sdp);
    if (!ok) { capture_free(c); return NULL; }
    const uint8_t* b = (const uint8_t*)c->bruto;
    for (size_t i = 0; i + 3 <= n && c->n < MAX_REG;)
    {
        size_t t = ((size_t)b[i + 1] << 8) | b[i + 2];
        if (i + 3 + t > n) break;
        c->r[c->n].type = (char)b[i];
        c->r[c->n].d = b + i + 3;
        c->r[c->n].n = t;
        c->n++;
        i += 3 + t;
    }
    return c;
}

typedef void (*BodyCapture)(TestResult* r, Capture* c);

static void with_capture(TestResult* r, BodyCapture body)
{
    t_start(r);
    Capture* c = capture_read();
    T_ASSERT(r, c != NULL, "fixture test/data/rtp/chrome155_capture.bin and _offer.sdp (generate with capture_rtp.py)");
    body(r, c);
    capture_free(c);
}

static int ext_id(const WrtcSdpMedia* m, const char* uri)
{
    for (int i = 0; i < m->n_ext; i++) if (strcmp(m->ext[i].uri, uri) == 0) return m->ext[i].id;
    return 0;
}

/* ------------------------------------------------------------------ Chrome: regravacao */

static void body_rtp_chrome(TestResult* r, Capture* c)
{
    static uint8_t out[2048];
    int lidos = 0, audio = 0, video = 0, rtx = 0, fill = 0, ext2 = 0;
    for (int i = 0; i < c->n; i++)
    {
        if (c->r[i].type != 'R') continue;
        WrtcRtp p;
        int e = wrtc_rtp_read(&p, c->r[i].d, c->r[i].n);
        T_ASSERT(r, e == WRTC_OK, "Chrome RTP %d cannot be read (%d)", i, e);
        int n = wrtc_rtp_write(&p, out, sizeof out);
        T_ASSERT(r, n == (int)c->r[i].n && memcmp(out, c->r[i].d, c->r[i].n) == 0, "RTP %d (pt %d, %zu bytes) rewritten differently (%d)", i, p.pt, c->r[i].n, n);
        T_ASSERT(r, !wrtc_rtp_e_rtcp(c->r[i].d, c->r[i].n), "RTP %d classified as RTCP", i);
        lidos++;
        if (p.pt == 111) audio++;
        else if (p.pt == 97 || p.pt == 123) rtx++;
        else video++;
        if (p.n_padding) fill++;
        if ((p.profile_ext & 0xFFF0) == WRTC_RTP_TWO_BYTES) ext2++;
    }
    T_ASSERT(r, lidos >= 300 && audio > 100 && video > 100, "Chrome RTP: %d (audio %d, video %d, rtx %d)", lidos, audio, video, rtx);
    T_ASSERT(r, fill > 0, "some packet with padding (Chrome bandwidth probe): %d", fill);
    (void)ext2;
}

void test_rtp_chrome_rtp_rerecorded(TestResult* r) { with_capture(r, body_rtp_chrome); }

static void body_rtcp_chrome(TestResult* r, Capture* c)
{
    static uint8_t out[4096];
    int types[256][32];
    int composed = 0;
    memset(types, 0, sizeof types);
    for (int i = 0; i < c->n; i++)
    {
        if (c->r[i].type != 'C') continue;
        WrtcRtcpReader l;
        WrtcRtcpPacket p;
        WrtcRtcpWriter w;
        int k, e;
        wrtc_rtcp_reader(&l, c->r[i].d, c->r[i].n);
        wrtc_rtcp_writer(&w, out, sizeof out);
        for (k = 0; (e = wrtc_rtcp_next(&l, &p)) == 1; k++)
        {
            types[p.type][p.fmt]++;
            T_ASSERT(r, wrtc_rtcp_rewrite(&w, &p) == WRTC_OK, "compound %d packet %d (type %d fmt %d): rewrite", i, k, p.type, p.fmt);
        }
        T_ASSERT(r, e == 0 && k > 0, "Chrome compound %d malformed (%d) at packet %d", i, e, k);
        size_t dif = 0;
        while (dif < w.n && dif < c->r[i].n && out[dif] == c->r[i].d[dif]) dif++;
        T_ASSERT(r, w.n == c->r[i].n && dif == w.n, "compound %d rewritten differently: %zu x %zu bytes, first difference at byte %zu", i, w.n, c->r[i].n, dif);
        T_ASSERT(r, wrtc_rtp_e_rtcp(c->r[i].d, c->r[i].n), "RTCP %d not classified as RTCP", i);
        composed++;
    }
    T_ASSERT(r, types[WRTC_RTCP_SR][0] && types[WRTC_RTCP_RR][1] && types[WRTC_RTCP_SDES][1], "SR, RR and SDES present");
    T_ASSERT(r, types[WRTC_RTCP_RTPFB][1] && types[WRTC_RTCP_RTPFB][15] && types[WRTC_RTCP_PSFB][1], "NACK, TWCC and PLI present (%d, %d, %d)",
             types[WRTC_RTCP_RTPFB][1], types[WRTC_RTCP_RTPFB][15], types[WRTC_RTCP_PSFB][1]);
    T_ASSERT(r, composed >= 100, "%d compound", composed);
}

void test_rtp_chrome_rtcp_rerecorded(TestResult* r) { with_capture(r, body_rtcp_chrome); }

/* ------------------------------------------------------------------ Chrome: extensoes */

static void body_extensions(TestResult* r, Capture* c)
{
    const WrtcSdpMedia* ma = &c->offer->medias[0];
    const WrtcSdpMedia* mv = &c->offer->medias[1];
    T_ASSERT(r, ma->type == WRTC_SDP_AUDIO && mv->type == WRTC_SDP_VIDEO && ma->n_ssrc && mv->n_ssrc, "offer with audio and video");
    int id_mid = ext_id(ma, "urn:ietf:params:rtp-hdrext:sdes:mid");
    int id_twcc = ext_id(ma, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01");
    int id_abs = ext_id(ma, "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time");
    int id_level = ext_id(ma, "urn:ietf:params:rtp-hdrext:ssrc-audio-level");
    T_ASSERT(r, id_mid && id_twcc && id_abs && id_level, "extension ids in the offer");
    T_ASSERT(r, ext_id(mv, "urn:ietf:params:rtp-hdrext:sdes:mid") == id_mid, "mid with the same id on video (BUNDLE)");
    uint32_t ssrc_a = ma->ssrc[0].ssrc, ssrc_v = mv->ssrc[0].ssrc;
    int with_mid = 0, with_level = 0, passos = 0, saltos = 0, with_abs = 0;
    uint32_t ant = 0;
    int has_ant = 0;
    for (int i = 0; i < c->n; i++)
    {
        if (c->r[i].type != 'R') continue;
        WrtcRtp p;
        wrtc_rtp_read(&p, c->r[i].d, c->r[i].n);
        T_ASSERT(r, p.profile_ext == WRTC_RTP_ONE_BYTE || p.profile_ext == 0 || (p.profile_ext & 0xFFF0) == WRTC_RTP_TWO_BYTES, "extension profile %04x", p.profile_ext);
        const WrtcRtpExt* e = wrtc_rtp_ext(&p, (uint8_t)id_mid);
        if (e)
        {
            const char* expected = p.ssrc == ssrc_a ? ma->mid : mv->mid;
            T_ASSERT(r, e->n == strlen(expected) && memcmp(e->data, expected, e->n) == 0, "mid of packet %d (ssrc %u) differs from the SDP", i, p.ssrc);
            with_mid++;
        }
        if (p.ssrc == ssrc_a)
        {
            const WrtcRtpExt* nv = wrtc_rtp_ext(&p, (uint8_t)id_level);
            if (nv) { T_ASSERT(r, nv->n == 1, "1-byte audio level"); with_level++; }
        }
        const WrtcRtpExt* ab = wrtc_rtp_ext(&p, (uint8_t)id_abs);
        if (ab) { T_ASSERT(r, ab->n == 3, "3-byte abs-send-time"); with_abs++; }
        uint32_t t;
        if (wrtc_rtp_ext_value(&p, (uint8_t)id_twcc, &t) == WRTC_OK)
        {
            if (has_ant) { passos++; if (((ant + 1) & 0xFFFF) != t) saltos++; }
            ant = t;
            has_ant = 1;
        }
        (void)ssrc_v;
    }
    T_ASSERT(r, with_mid > 0 && with_level > 100 && with_abs > 100, "extensions seen: mid %d, level %d, abs %d", with_mid, with_level, with_abs);
    T_ASSERT(r, passos > 300 && saltos == 0, "transport-cc goes up 1 by 1 across the transport (audio and video): %d steps, %d jumps", passos, saltos);
}

void test_rtp_chrome_extensions(TestResult* r) { with_capture(r, body_extensions); }

/* ------------------------------------------------------------------ Chrome: feedback */

static void body_feedback(TestResult* r, Capture* c)
{
    static WrtcTwccPacket v[8192];
    uint16_t seqs[512];
    int nacks = 0, nack_bad = 0, twcc = 0, lost_count = 0, lost_bad = 0, received_bad = 0, pli = 0, rr = 0, sr = 0, sdes = 0;
    const char* cname = c->offer->medias[0].ssrc[0].cname;
    uint32_t ssrc_a = c->offer->medias[0].ssrc[0].ssrc, ssrc_v = c->offer->medias[1].ssrc[0].ssrc;
    for (int i = 0; i < c->n; i++)
    {
        if (c->r[i].type != 'C') continue;
        WrtcRtcpReader l;
        WrtcRtcpPacket p;
        wrtc_rtcp_reader(&l, c->r[i].d, c->r[i].n);
        while (wrtc_rtcp_next(&l, &p) == 1)
        {
            if (p.type == WRTC_RTCP_RTPFB && p.fmt == 1)
            {
                T_ASSERT(r, p.ssrc_media == OUR_SSRC, "NACK for our SSRC");
                int k = wrtc_rtcp_nack(&p, seqs, 512);
                for (int j = 0; j < k; j++) { nacks++; if (seqs[j] % 10 != 7) nack_bad++; }
            }
            else if (p.type == WRTC_RTCP_RTPFB && p.fmt == 15)
            {
                WrtcTwcc cab;
                int k = wrtc_rtcp_twcc(&p, &cab, v, 8192);
                T_ASSERT(r, k > 0, "TWCC decodes (%d)", k);
                twcc++;
                for (int j = 0; j < k; j++)
                {
                    int taken = v[j].seq % 10 == 7;   /* transport-cc da nossa ponta comeca em 0 junto com SEQ 1000 */
                    if (v[j].symbol == 0) { lost_count++; if (!taken) lost_bad++; }
                    else if (taken) received_bad++;
                }
            }
            else if (p.type == WRTC_RTCP_PSFB && p.fmt == 1) { T_ASSERT(r, p.ssrc_media == OUR_SSRC, "PLI for our SSRC"); pli++; }
            else if (p.type == WRTC_RTCP_RR)
            {
                for (int b = 0; b < p.n_blocks; b++)
                {
                    const WrtcRtcpBlock* bl = &p.blocks[b];
                    T_ASSERT(r, bl->ssrc == OUR_SSRC, "RR block about our SSRC");
                    T_ASSERT(r, bl->lost_count >= 0 && (bl->largest_seq & 0xFFFF) >= 1000, "lost %d, max seq %u", bl->lost_count, bl->largest_seq);
                }
                rr++;
            }
            else if (p.type == WRTC_RTCP_SR)
            {
                T_ASSERT(r, (p.ssrc == ssrc_a || p.ssrc == ssrc_v) && p.ntp && p.packets, "Chrome SR with the SDP SSRC and NTP");
                sr++;
            }
            else if (p.type == WRTC_RTCP_SDES)
            {
                T_ASSERT(r, p.n_chunks >= 1 && p.chunks[0].n_items >= 1 && p.chunks[0].items[0].type == 1, "SDES with CNAME");
                T_ASSERT(r, p.chunks[0].items[0].n == strlen(cname) && memcmp(p.chunks[0].items[0].text, cname, strlen(cname)) == 0, "CNAME equal to the SDP one");
                sdes++;
            }
        }
    }
    T_ASSERT(r, nacks > 0 && nack_bad == 0, "NACK only for the SEQs our side removed (%d requested, %d wrong)", nacks, nack_bad);
    T_ASSERT(r, twcc > 0 && lost_count > 0 && lost_bad == 0 && received_bad == 0,
             "TWCC: lost exactly the removed ones (%d reports, %d lost, %d wrong lost, %d wrong received)", twcc, lost_count, lost_bad, received_bad);
    T_ASSERT(r, pli > 0 && rr > 0 && sr > 0 && sdes > 0, "PLI %d, RR %d, SR %d, SDES %d", pli, rr, sr, sdes);
}

void test_rtp_chrome_feedback(TestResult* r) { with_capture(r, body_feedback); }

/* ------------------------------------------------------------------ cabecalho RTP montado */

void test_rtp_header_there_e_return(TestResult* r)
{
    uint8_t buf[600], out[600], e1[1] = { 0x5A }, e16[16], e255[255];
    WrtcRtp p, q;
    t_start(r);
    /* o mais simples, conferido a mao */
    memset(&p, 0, sizeof p);
    p.pt = 96; p.seq = 1; p.ts = 2; p.ssrc = 3;
    p.payload = (const uint8_t*)"ab"; p.n_payload = 2;
    int n = wrtc_rtp_write(&p, buf, sizeof buf);
    static const uint8_t simple[14] = { 0x80, 0x60, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 'a', 'b' };
    T_ASSERT(r, n == 14 && memcmp(buf, simple, 14) == 0, "minimal packet");
    /* CSRC, marcador, extensao de 1 byte (1 e 16 bytes), preenchimento */
    for (int i = 0; i < 16; i++) e16[i] = (uint8_t)(0xA0 + i);
    memset(&p, 0, sizeof p);
    p.marker = 1; p.pt = 111; p.seq = 65535; p.ts = 0xFFFFFFFF; p.ssrc = 0xCAFEBABE;
    p.n_csrc = 2; p.csrc[0] = 0x11111111; p.csrc[1] = 0x22222222;
    wrtc_rtp_put_ext(&p, 1, e1, 1);
    wrtc_rtp_put_ext(&p, 14, e16, 16);
    p.payload = (const uint8_t*)"bytes"; p.n_payload = 5;
    p.n_padding = 3;
    n = wrtc_rtp_write(&p, buf, sizeof buf);
    T_ASSERT(r, n == 12 + 8 + 4 + 20 + 5 + 3, "tamanho %d", n);
    T_ASSERT(r, buf[0] == (0x80 | 0x20 | 0x10 | 2) && buf[1] == (0x80 | 111), "bits V, P, X, CC, M and PT");
    T_ASSERT(r, buf[20] == 0xBE && buf[21] == 0xDE && buf[22] == 0 && buf[23] == 5, "profile 0xBEDE and 5 words (1+1 + 1+16 = 19 -> 20)");
    T_ASSERT(r, buf[24] == 0x10 && buf[25] == 0x5A && buf[26] == 0xEF, "elementos: id 1 len 0 | id 14 len 15");
    T_ASSERT(r, buf[n - 1] == 3 && buf[n - 2] == 0 && buf[n - 3] == 0, "padding: zeros and the count");
    T_ASSERT(r, wrtc_rtp_read(&q, buf, (size_t)n) == WRTC_OK, "reads back");
    T_ASSERT(r, q.marker && q.pt == 111 && q.seq == 65535 && q.ts == 0xFFFFFFFF && q.ssrc == 0xCAFEBABE && q.n_csrc == 2 && q.csrc[1] == 0x22222222,
             "fields back");
    T_ASSERT(r, q.n_ext == 2 && q.ext[1].id == 14 && q.ext[1].n == 16 && memcmp(q.ext[1].data, e16, 16) == 0, "extensions back");
    T_ASSERT(r, q.n_payload == 5 && memcmp(q.payload, "bytes", 5) == 0 && q.n_padding == 3, "payload and padding");
    T_ASSERT(r, wrtc_rtp_write(&q, out, sizeof out) == n && memcmp(out, buf, (size_t)n) == 0, "rewritten equal");
    /* 2 bytes: escolhido sozinho para id 15+, tamanho 0 ou maior que 16 */
    memset(e255, 0x77, sizeof e255);
    memset(&p, 0, sizeof p);
    p.pt = 100; p.ssrc = 9;
    wrtc_rtp_put_ext(&p, 200, e255, 255);
    wrtc_rtp_put_ext(&p, 3, NULL, 0);
    n = wrtc_rtp_write(&p, buf, sizeof buf);
    T_ASSERT(r, n > 0 && buf[12] == 0x10 && buf[13] == 0x00, "profile 0x1000 chosen alone");
    T_ASSERT(r, wrtc_rtp_read(&q, buf, (size_t)n) == WRTC_OK && q.n_ext == 2 && q.ext[0].id == 200 && q.ext[0].n == 255 && q.ext[1].n == 0,
             "2 bytes: id 200 with 255 bytes and an empty one");
    T_ASSERT(r, wrtc_rtp_write(&q, out, sizeof out) == n && memcmp(out, buf, (size_t)n) == 0, "2 bytes rewritten identical");
    /* perfil desconhecido: bloco cru preservado */
    static const uint8_t raw[] = { 0x80 | 0x10, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0x12, 0x34, 0, 1, 0xDE, 0xAD, 0xBE, 0xEF, 'x' };
    T_ASSERT(r, wrtc_rtp_read(&q, raw, sizeof raw) == WRTC_OK && q.profile_ext == 0x1234 && q.n_ext == 0 && q.n_ext_block == 4 && q.n_payload == 1, "profile 0x1234 raw");
    T_ASSERT(r, wrtc_rtp_write(&q, out, sizeof out) == (int)sizeof raw && memcmp(out, raw, sizeof raw) == 0, "raw rewritten equal");
    /* id 15 no formato de 1 byte encerra a leitura dos elementos */
    static const uint8_t to[] = { 0x90, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0xBE, 0xDE, 0, 1, 0x10, 0x01, 0xF0, 0x22 };
    T_ASSERT(r, wrtc_rtp_read(&q, to, sizeof to) == WRTC_OK && q.n_ext == 1 && q.ext[0].data[0] == 0x01, "id 15 for reading");
    /* ID 0 com L diferente de zero e preenchimento (RFC 8285 4.2), nao um elemento de id 0 */
    static const uint8_t id0[] = { 0x90, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0xBE, 0xDE, 0, 1, 0x05, 0x10, 0x07, 0x00 };
    T_ASSERT(r, wrtc_rtp_read(&q, id0, sizeof id0) == WRTC_OK && q.n_ext == 1 && q.ext[0].id == 1 && q.ext[0].data[0] == 0x07,
             "ID 0 (0x05) skipped as padding; the next element is read");
    T_ASSERT(r, wrtc_rtp_write(&q, out, sizeof out) > 0, "and what was read can be written");
    uint32_t val;
    uint8_t t16[2] = { 0x12, 0x34 };
    memset(&p, 0, sizeof p);
    wrtc_rtp_put_ext(&p, 3, t16, 2);
    T_ASSERT(r, wrtc_rtp_ext_value(&p, 3, &val) == WRTC_OK && val == 0x1234, "extension value (transport-cc)");
}

void test_rtp_refuses_malformed(TestResult* r)
{
    WrtcRtp p;
    t_start(r);
    static const uint8_t ok[] = { 0x80, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 'x' };
    uint8_t b[64];
    T_ASSERT(r, wrtc_rtp_read(&p, ok, sizeof ok) == WRTC_OK, "base valida");
    memcpy(b, ok, sizeof ok); b[0] = 0x40;
    T_ASSERT(r, wrtc_rtp_read(&p, b, sizeof ok) == WRTC_ERROR_FORMAT, "version 1");
    T_ASSERT(r, wrtc_rtp_read(&p, ok, 11) == WRTC_ERROR_SHORT, "less than 12 bytes");
    memcpy(b, ok, sizeof ok); b[0] = 0x82;
    T_ASSERT(r, wrtc_rtp_read(&p, b, sizeof ok) == WRTC_ERROR_SHORT, "CSRC past the packet");
    static const uint8_t ext_long[] = { 0x90, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0xBE, 0xDE, 0, 9, 0x10, 0 };
    T_ASSERT(r, wrtc_rtp_read(&p, ext_long, sizeof ext_long) == WRTC_ERROR_SHORT, "extension past the packet");
    static const uint8_t elem_long[] = { 0x90, 96, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0xBE, 0xDE, 0, 1, 0x1F, 0, 0, 0 };
    T_ASSERT(r, wrtc_rtp_read(&p, elem_long, sizeof elem_long) == WRTC_ERROR_FORMAT, "element past the block");
    memcpy(b, ok, sizeof ok); b[0] = 0xA0; b[12] = 0;
    T_ASSERT(r, wrtc_rtp_read(&p, b, sizeof ok) == WRTC_ERROR_FORMAT, "padding with count 0");
    memcpy(b, ok, sizeof ok); b[0] = 0xA0; b[12] = 2;
    T_ASSERT(r, wrtc_rtp_read(&p, b, sizeof ok) == WRTC_ERROR_FORMAT, "padding larger than the payload");
    T_ASSERT(r, wrtc_rtp_read(&p, NULL, 20) == WRTC_ERROR_ARGUMENT, "null");
    memset(&p, 0, sizeof p);
    p.n_csrc = 16;
    T_ASSERT(r, wrtc_rtp_write(&p, b, sizeof b) == WRTC_ERROR_ARGUMENT, "16 CSRC on write");
    memset(&p, 0, sizeof p);
    p.payload = ok; p.n_payload = 60;
    T_ASSERT(r, wrtc_rtp_write(&p, b, sizeof b) == WRTC_ERROR_SHORT, "does not fit");
}

/* ------------------------------------------------------------------ RTCP montado */

void test_rtcp_each_type_there_e_return(TestResult* r)
{
    static uint8_t buf[2048], out[2048];
    WrtcRtcpWriter w;
    WrtcRtcpBlock bl[2] = { { 0x1111, 25, -3, (2u << 16) | 1000, 77, 0xAABBCCDD, 0x00010000 },
                            { 0x2222, 255, 8388607, 65535, 0, 0, 0 } };
    WrtcRtcpSdesChunk pd[2];
    WrtcRtcpFir fir[2] = { { 0x3333, 7 }, { 0x4444, 250 } };
    uint16_t nack[6] = { 65534, 65535, 0, 5, 100, 101 };
    uint32_t remb_ssrcs[2] = { 0x5555, 0x6666 }, bye[2] = { 0x7777, 0x8888 };
    t_start(r);
    memset(pd, 0, sizeof pd);
    pd[0].ssrc = 0xA; pd[0].n_items = 2;
    pd[0].items[0].type = 1; pd[0].items[0].n = 5; pd[0].items[0].text = (const uint8_t*)"cname";
    pd[0].items[1].type = 2; pd[0].items[1].n = 4; pd[0].items[1].text = (const uint8_t*)"name";
    pd[1].ssrc = 0xB; pd[1].n_items = 1;
    pd[1].items[0].type = 1; pd[1].items[0].n = 3; pd[1].items[0].text = (const uint8_t*)"abc";
    WrtcTwcc cab = { 0xC, 0xD, 65530, 0, -5, 3 };
    WrtcTwccPacket tv[12];
    for (int i = 0; i < 12; i++) { tv[i].seq = (uint16_t)(65530 + i); tv[i].symbol = (uint8_t)(i % 3 == 2 ? 0 : 1); tv[i].delta = (int16_t)(i * 4); }
    tv[4].symbol = 2; tv[4].delta = -40;
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    T_ASSERT(r, wrtc_rtcp_put_sr(&w, 0x99, 0x0123456789ABCDEFULL, 90000, 10, 1000, bl, 2) == WRTC_OK, "SR");
    T_ASSERT(r, wrtc_rtcp_put_rr(&w, 0x98, NULL, 0) == WRTC_OK, "empty RR");
    T_ASSERT(r, wrtc_rtcp_put_sdes(&w, pd, 2) == WRTC_OK, "SDES");
    T_ASSERT(r, wrtc_rtcp_put_nack(&w, 0x97, 0x96, nack, 6) == WRTC_OK, "NACK");
    T_ASSERT(r, wrtc_rtcp_put_pli(&w, 0x95, 0x94) == WRTC_OK, "PLI");
    T_ASSERT(r, wrtc_rtcp_put_fir(&w, 0x93, fir, 2) == WRTC_OK, "FIR");
    T_ASSERT(r, wrtc_rtcp_put_remb(&w, 0x92, 1500000, remb_ssrcs, 2) == WRTC_OK, "REMB");
    T_ASSERT(r, wrtc_rtcp_put_twcc(&w, &cab, tv, 12) == WRTC_OK, "TWCC");
    T_ASSERT(r, wrtc_rtcp_put_bye(&w, bye, 2, "end", 3) == WRTC_OK, "BYE");
    T_ASSERT(r, wrtc_rtcp_validate(buf, w.n) == 9, "9 valid packets in the compound");

    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    WrtcRtcpWriter w2;
    wrtc_rtcp_reader(&l, buf, w.n);
    wrtc_rtcp_writer(&w2, out, sizeof out);
    int k = 0;
    while (wrtc_rtcp_next(&l, &p) == 1)
    {
        switch (k)
        {
            case 0:
                T_ASSERT(r, p.type == WRTC_RTCP_SR && p.ssrc == 0x99 && p.ntp == 0x0123456789ABCDEFULL && p.rtp_ts == 90000 && p.packets == 10 && p.octets == 1000, "SR fields");
                T_ASSERT(r, p.n_blocks == 2 && p.blocks[0].lost_count == -3 && p.blocks[0].fraction == 25 && p.blocks[0].largest_seq == ((2u << 16) | 1000) &&
                         p.blocks[0].lsr == 0xAABBCCDD && p.blocks[1].lost_count == 8388607, "blocks (lost with 24-bit sign)");
                break;
            case 1: T_ASSERT(r, p.type == WRTC_RTCP_RR && p.n_blocks == 0 && p.n == 8, "empty 8-byte RR"); break;
            case 2:
                T_ASSERT(r, p.type == WRTC_RTCP_SDES && p.n_chunks == 2 && p.chunks[0].n_items == 2 && p.chunks[0].items[1].n == 4 &&
                         memcmp(p.chunks[0].items[1].text, "name", 4) == 0 && p.chunks[1].ssrc == 0xB, "SDES fields");
                break;
            case 3:
            {
                uint16_t s[16];
                int m = wrtc_rtcp_nack(&p, s, 16);
                T_ASSERT(r, m == 6 && s[0] == 65534 && s[1] == 65535 && s[2] == 0 && s[3] == 5 && s[4] == 100 && s[5] == 101, "NACK across the wrap (%d)", m);
                T_ASSERT(r, p.n_fci == 8, "two PID/BLP pairs: 65534 covers up to 5; 100 covers 101");
                break;
            }
            case 4: T_ASSERT(r, p.type == WRTC_RTCP_PSFB && p.fmt == 1 && p.ssrc == 0x95 && p.ssrc_media == 0x94 && p.n_fci == 0, "PLI"); break;
            case 5:
            {
                WrtcRtcpFir f[4];
                T_ASSERT(r, wrtc_rtcp_fir(&p, f, 4) == 2 && f[0].ssrc == 0x3333 && f[1].seq == 250, "FIR");
                break;
            }
            case 6:
            {
                uint64_t bps = 0;
                uint32_t ss[4];
                T_ASSERT(r, wrtc_rtcp_remb(&p, &bps, ss, 4) == 2 && bps == 1500000 && ss[1] == 0x6666, "REMB 1,5 Mbps (expoente 3)");
                break;
            }
            case 7:
            {
                WrtcTwcc c2;
                WrtcTwccPacket v[32];
                T_ASSERT(r, wrtc_rtcp_twcc(&p, &c2, v, 32) == 12 && c2.base_seq == 65530 && c2.ref_time == -5 && c2.fb_count == 3, "TWCC cabecalho");
                for (int i = 0; i < 12; i++)
                    T_ASSERT(r, v[i].seq == tv[i].seq && v[i].symbol == tv[i].symbol && (tv[i].symbol == 0 || v[i].delta == tv[i].delta), "TWCC packet %d", i);
                T_ASSERT(r, p.n_padding > 0 || p.n % 4 == 0, "TWCC alinhado");
                break;
            }
            case 8: T_ASSERT(r, p.type == WRTC_RTCP_BYE && p.n_bye == 2 && p.bye[1] == 0x8888 && p.n_reason == 3 && memcmp(p.reason, "end", 3) == 0, "BYE"); break;
            default: break;
        }
        T_ASSERT(r, wrtc_rtcp_rewrite(&w2, &p) == WRTC_OK, "regrava %d", k);
        k++;
    }
    T_ASSERT(r, k == 9 && w2.n == w.n && memcmp(out, buf, w.n) == 0, "the whole compound rewritten identical");
    /* bytes conferidos a mao */
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    wrtc_rtcp_put_pli(&w, 0x01020304, 0x05060708);
    static const uint8_t pli[] = { 0x81, 206, 0, 2, 1, 2, 3, 4, 5, 6, 7, 8 };
    T_ASSERT(r, w.n == 12 && memcmp(buf, pli, 12) == 0, "PLI byte by byte");
    /* SDES com o pedaco fechando em 4 bytes antes do terminador (CNAME de 2): o nulo exige uma
     * palavra inteira (RFC 3550 6.5: ao menos um octeto nulo) */
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    wrtc_rtcp_put_cname(&w, 0x42, "ab");
    static const uint8_t sdes2[] = { 0x81, 202, 0, 3, 0, 0, 0, 0x42, 1, 2, 'a', 'b', 0, 0, 0, 0 };
    T_ASSERT(r, w.n == 16 && memcmp(buf, sdes2, 16) == 0, "SDES with a 2-char CNAME: a whole null word at the end (%zu bytes)", w.n);
    T_ASSERT(r, wrtc_rtcp_validate(buf, w.n) == 1, "and reads back");
    /* REMB no limite: 524287 = 2 x 0x3FFFF + 1 -> o libwebrtc usa expoente 2 e mantissa 131071 */
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    wrtc_rtcp_put_remb(&w, 1, 524287, NULL, 0);
    T_ASSERT(r, w.n == 20 && buf[17] == 0x09 && buf[18] == 0xFF && buf[19] == 0xFF, "REMB 524287: expoente 2, mantissa 0x1FFFF (%02x %02x %02x)", buf[17], buf[18], buf[19]);
    uint16_t ns[3] = { 100, 101, 105 };
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    wrtc_rtcp_put_nack(&w, 1, 2, ns, 3);
    static const uint8_t nk[] = { 0x81, 205, 0, 3, 0, 0, 0, 1, 0, 0, 0, 2, 0, 100, 0x00, 0x11 };
    T_ASSERT(r, w.n == 16 && memcmp(buf, nk, 16) == 0, "NACK byte by byte (PID 100, BLP 0x0011)");
}

void test_rtcp_twcc_encoding(TestResult* r)
{
    uint8_t buf[256];
    WrtcRtcpWriter w;
    WrtcTwcc cab = { 1, 2, 1000, 0, 0x123, 9 };
    WrtcTwccPacket v[20];
    t_start(r);
    /* 20 recebidos com delta pequeno: um bloco de corrida (0 01 0000000010100) */
    for (int i = 0; i < 20; i++) { v[i].seq = (uint16_t)(1000 + i); v[i].symbol = 1; v[i].delta = 132; }
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    T_ASSERT(r, wrtc_rtcp_put_twcc(&w, &cab, v, 20) == WRTC_OK, "escrever");
    T_ASSERT(r, buf[20] == 0x20 && buf[21] == 0x14, "run block 0x2014 (%02x%02x)", buf[20], buf[21]);
    T_ASSERT(r, w.n == 44 && (buf[0] & 0x20) && buf[43] == 2 && buf[42] == 0, "42 bytes + 2 of padding with the P bit (like libwebrtc)");
    T_ASSERT(r, buf[16] == 0x00 && buf[17] == 0x01 && buf[18] == 0x23 && buf[19] == 9, "reference time (24 bits) and count");
    /* 14 alternados: vetor de 1 bit (1 0 10101010101010 = 0xAAAA) */
    for (int i = 0; i < 14; i++) v[i].symbol = (uint8_t)(i % 2 == 0);
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    wrtc_rtcp_put_twcc(&w, &cab, v, 14);
    T_ASSERT(r, buf[20] == 0xAA && buf[21] == 0xAA, "1-bit vector 0xAAAA (%02x%02x)", buf[20], buf[21]);
    /* com delta grande: vetor de 2 bits (1 1 01 10 01 00 01 01 01 = 0xD915) */
    static const uint8_t s7[7] = { 1, 2, 1, 0, 1, 1, 1 };
    for (int i = 0; i < 7; i++) { v[i].symbol = s7[i]; v[i].delta = (int16_t)(s7[i] == 2 ? -300 : 10); }
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    wrtc_rtcp_put_twcc(&w, &cab, v, 7);
    T_ASSERT(r, buf[20] == 0xD9 && buf[21] == 0x15, "2-bit vector 0xD915 (%02x%02x)", buf[20], buf[21]);
    T_ASSERT(r, buf[22] == 10 && buf[23] == 0xFE && buf[24] == 0xD4 && buf[25] == 10, "deltas: 10, -300 in 2 bytes, 10...");
    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    WrtcTwccPacket d[8];
    wrtc_rtcp_reader(&l, buf, w.n);
    T_ASSERT(r, wrtc_rtcp_next(&l, &p) == 1 && wrtc_rtcp_twcc(&p, NULL, d, 8) == 7 && d[1].symbol == 2 && d[1].delta == -300 && d[3].symbol == 0,
             "reads back the 2-bit vector");
    /* delta pequeno fora de 0..255 e recusado na escrita */
    v[0].symbol = 1; v[0].delta = 256;
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    T_ASSERT(r, wrtc_rtcp_put_twcc(&w, &cab, v, 1) == WRTC_ERROR_ARGUMENT, "small delta of 256");
}

/* NACK grande (8.4): depois de uma queda de 1,5 s o Chrome pediu ~470 SEQs num NACK so, e a conexao,
 * com wrtc_rtcp_nack num vetor de 256, recusava o NACK inteiro: nenhum reenvio, e o Chrome so pedia
 * quadro-chave pelo proprio relogio (3 s). wrtc_rtcp_nack_from percorre o NACK em pedacos. */
void test_rtcp_nack_big(TestResult* r)
{
    static uint8_t buf[8192];
    static uint16_t requests[1000], lidos[1100];
    uint16_t chunk_at[256];
    int n = 0;
    t_start(r);
    /* 500 seguidos e 500 alternados, atravessando a volta do SEQ */
    for (int i = 0; i < 500; i++) requests[n++] = (uint16_t)(65000 + i);
    for (int i = 0; i < 500; i++) requests[n++] = (uint16_t)(65500 + 2 * i);
    WrtcRtcpWriter w;
    wrtc_rtcp_writer(&w, buf, sizeof buf);
    T_ASSERT(r, wrtc_rtcp_put_nack(&w, 1, 2, requests, n) == WRTC_OK, "NACK of %d SEQs written", n);
    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    wrtc_rtcp_reader(&l, buf, w.n);
    T_ASSERT(r, wrtc_rtcp_next(&l, &p) == 1 && p.type == WRTC_RTCP_RTPFB && p.fmt == 1, "NACK read");
    T_ASSERT(r, wrtc_rtcp_nack(&p, chunk_at, 256) == WRTC_ERROR_SUPPORT, "wrtc_rtcp_nack with 256 refuses the whole NACK (the reason _de exists)");
    size_t pos = 0;
    int k, total = 0, chunks = 0, largest = 0;
    while ((k = wrtc_rtcp_nack_from(&p, &pos, chunk_at, 256)) > 0)
    {
        T_ASSERT(r, total + k <= (int)(sizeof lidos / sizeof lidos[0]), "SEQs demais");
        memcpy(lidos + total, chunk_at, (size_t)k * sizeof chunk_at[0]);
        total += k;
        chunks++;
        if (k > largest) largest = k;
    }
    T_ASSERT(r, k == 0 && pos == p.n_fci, "ended at the end of the FCI (%d, %u of %u)", k, (unsigned)pos, (unsigned)p.n_fci);
    T_ASSERT(r, total == n && memcmp(lidos, requests, (size_t)n * sizeof requests[0]) == 0, "the %d SEQs, in order (read %d)", n, total);
    T_ASSERT(r, chunks >= 4 && largest <= 256, "in %d chunks of up to 256 (largest %d)", chunks, largest);
    pos = 0;
    T_ASSERT(r, wrtc_rtcp_nack_from(&p, &pos, chunk_at, 16) == WRTC_ERROR_ARGUMENT, "max < 17 does not fit a PID/BLP pair");
}

void test_rtcp_refuses_malformed(TestResult* r)
{
    uint8_t b[128];
    t_start(r);
    static const uint8_t pli[] = { 0x81, 206, 0, 2, 0, 0, 0, 1, 0, 0, 0, 2 };
    T_ASSERT(r, wrtc_rtcp_validate(pli, sizeof pli) == 1, "PLI alone is valid (reduced RTCP, RFC 5506)");
    T_ASSERT(r, wrtc_rtcp_validate(pli, 11) == WRTC_ERROR_SHORT, "size larger than the datagram");
    memcpy(b, pli, 12); b[0] = 0x41;
    T_ASSERT(r, wrtc_rtcp_validate(b, 12) == WRTC_ERROR_FORMAT, "version 1");
    static const uint8_t rr2[] = { 0x82, 201, 0, 1, 0, 0, 0, 1 };
    T_ASSERT(r, wrtc_rtcp_validate(rr2, sizeof rr2) == WRTC_ERROR_FORMAT, "RR with 2 blocks and no room for them");
    static const uint8_t pli_fci[] = { 0x81, 206, 0, 3, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 0 };
    T_ASSERT(r, wrtc_rtcp_validate(pli_fci, sizeof pli_fci) == WRTC_ERROR_FORMAT, "PLI with FCI");
    static const uint8_t nack0[] = { 0x81, 205, 0, 2, 0, 0, 0, 1, 0, 0, 0, 2 };
    T_ASSERT(r, wrtc_rtcp_validate(nack0, sizeof nack0) == WRTC_ERROR_FORMAT, "NACK without pair");
    static const uint8_t fir4[] = { 0x84, 206, 0, 3, 0, 0, 0, 1, 0, 0, 0, 0, 1, 2, 3, 4 };
    T_ASSERT(r, wrtc_rtcp_validate(fir4, sizeof fir4) == WRTC_ERROR_FORMAT, "FIR with a 4-byte entry");
    static const uint8_t sdes_without_end[] = { 0x81, 202, 0, 2, 0, 0, 0, 1, 1, 2, 'a', 'b' };
    T_ASSERT(r, wrtc_rtcp_validate(sdes_without_end, sizeof sdes_without_end) == WRTC_ERROR_FORMAT, "SDES without the final item");
    static const uint8_t sdes_long[] = { 0x81, 202, 0, 2, 0, 0, 0, 1, 1, 9, 'a', 'b' };
    T_ASSERT(r, wrtc_rtcp_validate(sdes_long, sizeof sdes_long) == WRTC_ERROR_FORMAT, "SDES item past the packet");
    static const uint8_t bye3[] = { 0x83, 203, 0, 2, 0, 0, 0, 1, 0, 0, 0, 2 };
    T_ASSERT(r, wrtc_rtcp_validate(bye3, sizeof bye3) == WRTC_ERROR_FORMAT, "BYE with 3 SSRC and room for 2");
    static const uint8_t remb[] = { 0x8F, 206, 0, 4, 0, 0, 0, 1, 0, 0, 0, 0, 'R', 'E', 'M', 'B', 5, 0, 0, 1 };
    T_ASSERT(r, wrtc_rtcp_validate(remb, sizeof remb) == WRTC_ERROR_FORMAT, "REMB announcing 5 SSRC without room");
    static const uint8_t twcc_run[] = { 0x8F, 205, 0, 5, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 0, 0x20, 0x05, 1, 1 };
    T_ASSERT(r, wrtc_rtcp_validate(twcc_run, sizeof twcc_run) == WRTC_ERROR_FORMAT, "TWCC: run of 5 with count 3");
    static const uint8_t twcc_delta[] = { 0x8F, 205, 0, 5, 0, 0, 0, 1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 0, 0x20, 0x03, 1, 0 };
    T_ASSERT(r, wrtc_rtcp_validate(twcc_delta, sizeof twcc_delta) == WRTC_ERROR_SHORT, "TWCC: missing deltas");
    static const uint8_t pad0[] = { 0xA1, 206, 0, 2, 0, 0, 0, 1, 0, 0, 0, 0 };
    T_ASSERT(r, wrtc_rtcp_validate(pad0, sizeof pad0) == WRTC_ERROR_FORMAT, "padding with count 0");
    /* malformado no meio do composto: o leitor para e nao le o resto */
    uint8_t comp[24];
    memcpy(comp, pli, 12);
    memcpy(comp + 12, pli_fci, 12);
    comp[15] = 2;
    WrtcRtcpReader l;
    WrtcRtcpPacket p;
    wrtc_rtcp_reader(&l, comp, 24);
    T_ASSERT(r, wrtc_rtcp_next(&l, &p) == 1, "first good");
    comp[12 + 3] = 9;
    wrtc_rtcp_reader(&l, comp, 24);
    wrtc_rtcp_next(&l, &p);
    T_ASSERT(r, wrtc_rtcp_next(&l, &p) < 0 && wrtc_rtcp_next(&l, &p) == 0, "the second malformed one stops the reader");
}

/* ------------------------------------------------------------------ robustez sobre a captura */

static uint32_t g_junk = 0x77A1u;
static uint32_t garbage(void) { g_junk = g_junk * 1103515245u + 12345u; return g_junk >> 8; }

static void body_corrupted(TestResult* r, Capture* c)
{
    static uint8_t b[2048], out[4096];
    int lidos = 0, refused_count = 0;
    for (int i = 0; i < c->n; i++)
    {
        size_t n = c->r[i].n;
        for (int rodada = 0; rodada < 12; rodada++)
        {
            size_t m = rodada == 0 ? garbage() % (n + 1) : n;     /* um corte e varias adulteracoes */
            memcpy(b, c->r[i].d, m);
            for (int t = 0; rodada && t < 1 + (int)(garbage() % 3); t++) b[garbage() % m] ^= (uint8_t)(1 + garbage() % 255);
            if (c->r[i].type == 'R')
            {
                WrtcRtp p;
                if (wrtc_rtp_read(&p, b, m) == WRTC_OK)
                {
                    lidos++;
                    int k = wrtc_rtp_write(&p, out, sizeof out);
                    T_ASSERT(r, k > 0 && k <= (int)sizeof out, "what it read, it writes: record %d round %d wrote %d (profile %04x, %d ext, csrc %d, payload %zu, padding %d)",
                             i, rodada, k, p.profile_ext, p.n_ext, p.n_csrc, p.n_payload, p.n_padding);
                }
                else refused_count++;
            }
            else
            {
                WrtcRtcpReader l;
                WrtcRtcpPacket p;
                WrtcRtcpWriter w;
                int e;
                wrtc_rtcp_reader(&l, b, m);
                wrtc_rtcp_writer(&w, out, sizeof out);
                while ((e = wrtc_rtcp_next(&l, &p)) == 1) wrtc_rtcp_rewrite(&w, &p);
                if (e < 0) refused_count++;
                else lidos++;
            }
        }
    }
    T_ASSERT(r, lidos > 0 && refused_count > 0, "cuts and tampering: %d read, %d refused, no crash", lidos, refused_count);
}

void test_rtp_corrupted_not_split(TestResult* r) { with_capture(r, body_corrupted); }
