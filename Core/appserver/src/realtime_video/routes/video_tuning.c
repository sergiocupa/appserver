//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Live video settings. See video_tuning.h.

#include "video_tuning.h"
#include <string.h>

#define FPS_LIMIT     60
#define BITRATE_LIMIT 50000000u
#define BITRATE_FLOOR 150000u

void rtv_tuning_merge(const RtvVideoConfig* server, const RtvVideoConfig* request, RtvVideoConfig* out)
{
    RtvVideoConfig s, q;
    memset(&s, 0, sizeof s);
    memset(&q, 0, sizeof q);
    if (server) s = *server;
    if (request) q = *request;
    *out = s;

    if (q.Width > 0 && q.Height > 0)
    {
        int over = s.Width > 0 && s.Height > 0 && (long long)q.Width * q.Height > (long long)s.Width * s.Height;
        if (!over) { out->Width = q.Width; out->Height = q.Height; }
    }
    if (q.Fps > 0)
    {
        int limit = s.Fps > 0 ? s.Fps : FPS_LIMIT;
        out->Fps = q.Fps < limit ? q.Fps : limit;
    }
    if (q.BitrateMax > 0)
    {
        unsigned limit = s.BitrateMax > 0 ? s.BitrateMax : BITRATE_LIMIT;
        out->BitrateMax = q.BitrateMax < limit ? q.BitrateMax : limit;
        if (q.BitrateStart == 0) out->BitrateStart = out->BitrateMax;   /* an explicit bitrate is used from the start */
    }
    if (q.BitrateStart > 0) out->BitrateStart = q.BitrateStart;
}

void rtv_tuning_rates(RtvVideoConfig* c, int default_bps)
{
    unsigned d = default_bps > 0 ? (unsigned)default_bps : 2000000u;
    if (c->BitrateMax == 0)   c->BitrateMax = d / 2 * 3 > 1000000u ? d / 2 * 3 : 1000000u;
    if (c->BitrateMax > BITRATE_LIMIT) c->BitrateMax = BITRATE_LIMIT;
    if (c->BitrateMin == 0)   c->BitrateMin = BITRATE_FLOOR;
    if (c->BitrateMax < c->BitrateMin) c->BitrateMax = c->BitrateMin;
    if (c->BitrateStart == 0) c->BitrateStart = d / 3 * 2;
    if (c->BitrateStart > c->BitrateMax) c->BitrateStart = c->BitrateMax;
    if (c->BitrateStart < c->BitrateMin) c->BitrateStart = c->BitrateMin;
}
