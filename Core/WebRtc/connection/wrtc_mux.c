//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 5 (conexao): separacao pelo primeiro byte. Ver o .h.

#include "connection/wrtc_mux.h"

WrtcMuxClass wrtc_mux_class(const uint8_t* d, size_t n)
{
    if (!d || !n) return WRTC_MUX_DROP;
    uint8_t b = d[0];
    if (b <= 3) return n >= 20 ? WRTC_MUX_STUN : WRTC_MUX_DROP;            /* cabecalho STUN */
    if (b >= 16 && b <= 19) return WRTC_MUX_ZRTP;
    if (b >= 20 && b <= 63) return n >= 13 ? WRTC_MUX_DTLS : WRTC_MUX_DROP; /* cabecalho de registro DTLS */
    if (b >= 64 && b <= 79) return n >= 4 ? WRTC_MUX_TURN_CHANNEL : WRTC_MUX_DROP;
    if (b >= 128 && b <= 191)
    {
        if (n < 2) return WRTC_MUX_DROP;
        uint8_t pt = d[1];
        if (pt >= 192 && pt <= 223) return n >= 8 ? WRTC_MUX_RTCP : WRTC_MUX_DROP;
        return n >= 12 ? WRTC_MUX_RTP : WRTC_MUX_DROP;
    }
    return WRTC_MUX_DROP;
}

const char* wrtc_mux_text(WrtcMuxClass c)
{
    switch (c)
    {
        case WRTC_MUX_STUN:       return "STUN";
        case WRTC_MUX_ZRTP:       return "ZRTP";
        case WRTC_MUX_DTLS:       return "DTLS";
        case WRTC_MUX_TURN_CHANNEL: return "TURN";
        case WRTC_MUX_RTP:        return "RTP";
        case WRTC_MUX_RTCP:       return "RTCP";
        default:                  return "discard";
    }
}
