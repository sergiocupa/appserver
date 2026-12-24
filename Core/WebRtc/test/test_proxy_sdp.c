//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Proxy UDP dos testes: reescrita de candidatos e SDP do WebRTC (ver test_proxy_udp.h). Fica
//  fora do test_proxy_udp.c para as ferramentas da sessao direta usarem o proxy sem a camada sdp.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "test_proxy_udp.h"
#include "sdp/wrtc_sdp.h"
#include <string.h>

static int switch_candidate(ProxyUdp* p, int of_side, WrtcSdpCandidate* cd)
{
    WrtcAddress real;
    if (wrtc_address_from_text(&real, cd->address, cd->port) != WRTC_OK || real.family != 4) return 0;
    proxy_udp_destination(p, of_side, &real);
    const WrtcAddress* visible = proxy_udp_address(p, 1 - of_side);
    wrtc_address_ip_text(visible, cd->address, sizeof cd->address);
    cd->port = visible->port;
    return 1;
}

int proxy_udp_rewrite_candidate(ProxyUdp* p, int of_side, const char* line_in, char* line_out, size_t cap)
{
    if (!p || !line_out || !cap || (of_side != 0 && of_side != 1)) return WRTC_ERROR_ARGUMENT;
    if (!line_in || !*line_in) { line_out[0] = '\0'; return 1; }
    WrtcSdpCandidate cd;
    int r = wrtc_sdp_candidate_read(line_in, &cd);
    if (r != WRTC_OK) return r;
    if (!switch_candidate(p, of_side, &cd)) return 0;
    int n = wrtc_sdp_candidate_write(&cd, line_out, cap);
    return n < 0 ? n : n + 1;
}

int proxy_udp_rewrite_sdp(ProxyUdp* p, int of_side, const char* sdp_in, char* sdp_out, size_t cap)
{
    if (!p || !sdp_in || !sdp_out || !cap || (of_side != 0 && of_side != 1)) return WRTC_ERROR_ARGUMENT;
    WrtcSdp* s = wrtc_sdp_create();
    if (!s) return WRTC_ERROR_MEMORY;
    int r = wrtc_sdp_read(s, sdp_in, strlen(sdp_in));
    if (r != WRTC_OK) { wrtc_sdp_destroy(s); return r; }
    for (int i = 0; i < s->n_medias; i++)
    {
        WrtcSdpMedia* m = &s->medias[i];
        int k = 0;
        for (int j = 0; j < m->n_candidates; j++)
            if (switch_candidate(p, of_side, &m->candidates[j])) m->candidates[k++] = m->candidates[j];
        m->n_candidates = k;
    }
    int n = wrtc_sdp_write(s, sdp_out, cap);
    wrtc_sdp_destroy(s);
    if (n < 0) return n;
    if ((size_t)n + 1 > cap) return WRTC_ERROR_SHORT;
    return n + 1;
}
