//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  video_tuning: resolves the live video settings (RtvVideoConfig). The server's configuration is
//  the limit; a request may ask for less, never for more; whatever is 0 gets the default.
//  Logic only: no media, no transport.

#pragma once
#include "appserver_realtime_video.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What to ask the source for and the options: 'request' (may be NULL) inside the limits of 'server'. */
void rtv_tuning_merge(const RtvVideoConfig* server, const RtvVideoConfig* request, RtvVideoConfig* out);

/* The rates once the source is open. default_bps = the MediaGateway's default bitrate for the size
 * and frame rate that opened. Start: 2/3 of it; ceiling: 1.5 x; always min <= start <= max. */
void rtv_tuning_rates(RtvVideoConfig* cfg, int default_bps);

#ifdef __cplusplus
}
#endif
