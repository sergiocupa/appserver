//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Public API of the real-time video part (see appserver_realtime_video.h).

#include "appserver_realtime_video.h"
#include "routes/room_controller.h"
#include "routes/realtime_controller.h"
#include "routes/direct_controller.h"
#include <string.h>

static struct { int rooms, realtime, direct; } g_on;

RtvConfig rtv_config_default(void)
{
    RtvConfig c;
    memset(&c, 0, sizeof c);
    c.EnableRooms = 1;
    c.EnableRealtime = 1;
    return c;
}

int rtv_attach(FunctionBindList* bind, const RtvConfig* cfg)
{
    RtvConfig c = cfg ? *cfg : rtv_config_default();
    int started = 0;
    if (bind)
    {
        if (c.EnableRooms)    app_add_receiver(bind, "rooms", rtv_rooms_route, true);
        if (c.EnableRealtime) app_add_receiver(bind, "realtime", rtv_realtime_route, true);
        if (c.DirectPort > 0) app_add_receiver(bind, "direct", rtv_direct_route, true);
    }
    if (c.EnableRooms && !g_on.rooms && rtv_rooms_start()) g_on.rooms = 1;
    if (c.EnableRealtime && !g_on.realtime && rtv_realtime_start(c.LibraryPath, c.Acceleration, &c.Video)) g_on.realtime = 1;
    if (c.DirectPort > 0 && !g_on.direct && rtv_direct_start(c.LibraryPath, c.DirectPort, c.DirectTls, c.DirectVideo, c.Acceleration, &c.Video)) g_on.direct = 1;
    started = g_on.rooms + g_on.realtime + g_on.direct;
    return started;
}

void rtv_detach(void)
{
    if (g_on.direct)   { rtv_direct_stop();   g_on.direct = 0; }
    if (g_on.realtime) { rtv_realtime_stop(); g_on.realtime = 0; }
    if (g_on.rooms)    { rtv_rooms_stop();    g_on.rooms = 0; }
}
