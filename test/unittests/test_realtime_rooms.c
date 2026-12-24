#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif
//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Tests of the appserver's real-time video coordination, without HTTP and without a browser:
//    RealtimeVideo.RoomCoordinatorLifecycle   rooms, admission and moderation through the coordinator
//                                             (routes/room_controller.h), the same calls the
//                                             /api/rooms route makes
//    RealtimeVideo.AttachAndDetach            rtv_attach registers and starts, rtv_detach stops and
//                                             frees, three times in a row, with no leak
//    RealtimeVideo.ConfigFromCallerNotEnvironment  the library folder comes from the configuration
//                                             the caller passes, not from an environment variable

#include "tests.h"
#include "appserver_realtime_video.h"
#include "realtime_video/routes/room_controller.h"
#include "realtime_video/routes/realtime_controller.h"
#include "memory_pool.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef _WIN32
  static void set_env(const char* n, const char* v) { _putenv_s(n, v); }
#else
  static void set_env(const char* n, const char* v) { setenv(n, v, 1); }
#endif

static long long live_blocks(void)
{
    MemPoolStats s;
    memop_get_stats(&s);
    return (long long)s.alloc_count - (long long)s.free_count;
}

void test_room_coordinator_lifecycle(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, rtv_rooms_start(), "the rooms did not start (WebRtc engine)");
    int created = 0, closed = -1;
    ParticipantAdmissionStatus st;
    ParticipantRole role;

    /* a room with a lobby and a publisher token */
    T_ASSERT(r, rtv_rooms_create("r1", 1, "tok-p", "p", ROLE_PUBLISHER, &created) == RTV_ROOM_OK && created, "room created");
    T_ASSERT(r, rtv_rooms_create("r1", 1, NULL, NULL, ROLE_NONE, &created) == RTV_ROOM_OK && !created, "the same room again is found, not created");
    T_ASSERT(r, rtv_rooms_create("bad name!", 0, NULL, NULL, ROLE_NONE, NULL) == RTV_ROOM_BAD_ARGUMENT, "an invalid room name is refused");
    T_ASSERT(r, rtv_rooms_create("r1", 0, "tok-x", "x", ROLE_NONE, NULL) == RTV_ROOM_BAD_ARGUMENT, "a token without a role is refused");

    /* admission: the token enters at once as publisher; a guest goes to the lobby */
    T_ASSERT(r, rtv_rooms_join("r1", "p", "tok-p", &st, &role) == RTV_ROOM_OK && st == ADMISSION_GRANTED_AUTO && role == ROLE_PUBLISHER,
             "publisher with token: %s / %s", rtv_admission_text(st), rtv_role_text(role));
    T_ASSERT(r, rtv_rooms_join("r1", "g", NULL, &st, &role) == RTV_ROOM_OK && st == ADMISSION_WAITING_LOBBY && role == ROLE_NONE,
             "guest without token: %s", rtv_admission_text(st));
    T_ASSERT(r, rtv_rooms_can_subscribe("r1", "g") == 0, "a guest in the lobby cannot subscribe");
    T_ASSERT(r, rtv_rooms_join("nowhere", "g", NULL, &st, &role) == RTV_ROOM_UNKNOWN, "unknown room");

    /* moderation: admit, mute, demote, promote */
    T_ASSERT(r, rtv_rooms_moderate("r1", "g", "admit", NULL, NULL) == RTV_ROOM_OK && rtv_rooms_can_subscribe("r1", "g") == 1, "admitted from the lobby");
    T_ASSERT(r, rtv_rooms_can_publish("r1", "g") == 0, "an admitted guest subscribes but does not publish");
    T_ASSERT(r, rtv_rooms_can_publish("r1", "p") == 1, "the publisher publishes");
    T_ASSERT(r, rtv_rooms_moderate("r1", "p", "mute-video", NULL, NULL) == RTV_ROOM_OK && rtv_rooms_can_publish("r1", "p") == 0, "muted video");
    T_ASSERT(r, rtv_rooms_moderate("r1", "p", "unmute-video", NULL, NULL) == RTV_ROOM_OK && rtv_rooms_can_publish("r1", "p") == 1, "video back");
    T_ASSERT(r, rtv_rooms_moderate("r1", "p", "demote", NULL, NULL) == RTV_ROOM_OK && rtv_rooms_can_publish("r1", "p") == 0
             && rtv_rooms_can_subscribe("r1", "p") == 1, "demoted: subscribes only");
    T_ASSERT(r, rtv_rooms_moderate("r1", "p", "promote", NULL, NULL) == RTV_ROOM_OK && rtv_rooms_can_publish("r1", "p") == 1, "promoted again");
    T_ASSERT(r, rtv_rooms_moderate("r1", "p", "dance", NULL, NULL) == RTV_ROOM_UNKNOWN_ACTION, "unknown action");
    T_ASSERT(r, rtv_rooms_moderate("r1", "nobody", "kick", NULL, NULL) == RTV_ROOM_REFUSED, "kicking someone unknown is refused");

    /* kick: no connections to close here; the kicked one does not come back, not even with the token */
    T_ASSERT(r, rtv_rooms_moderate("r1", "p", "kick", "test", &closed) == RTV_ROOM_OK && closed == 0, "kicked (%d connections closed)", closed);
    T_ASSERT(r, rtv_rooms_can_publish("r1", "p") == 0 && rtv_rooms_can_subscribe("r1", "p") == 0, "the kicked one neither publishes nor subscribes");
    T_ASSERT(r, rtv_rooms_join("r1", "p", "tok-p", &st, &role) == RTV_ROOM_OK && st == ADMISSION_REJECTED, "the kicked one is rejected: %s", rtv_admission_text(st));

    /* leave: whoever leaves can come back */
    T_ASSERT(r, rtv_rooms_leave("r1", "g", &closed) == RTV_ROOM_OK, "g leaves");
    T_ASSERT(r, rtv_rooms_can_subscribe("r1", "g") == 0, "after leaving, no permission");
    T_ASSERT(r, rtv_rooms_join("r1", "g", NULL, &st, &role) == RTV_ROOM_OK && st == ADMISSION_WAITING_LOBBY, "g can come back (to the lobby)");

    /* room table limit */
    T_ASSERT(r, rtv_rooms_create("r2", 0, NULL, NULL, ROLE_NONE, NULL) == RTV_ROOM_OK
             && rtv_rooms_create("r3", 0, NULL, NULL, ROLE_NONE, NULL) == RTV_ROOM_OK
             && rtv_rooms_create("r4", 0, NULL, NULL, ROLE_NONE, NULL) == RTV_ROOM_OK, "four rooms");
    T_ASSERT(r, rtv_rooms_count() == 4, "four rooms in use: %d", rtv_rooms_count());
    T_ASSERT(r, rtv_rooms_create("r5", 0, NULL, NULL, ROLE_NONE, NULL) == RTV_ROOM_FULL, "a fifth room is refused (table full)");

    rtv_rooms_stop();
    T_ASSERT(r, rtv_rooms_create("r6", 0, NULL, NULL, ROLE_NONE, NULL) == RTV_ROOM_BAD_ARGUMENT, "after stopping, nothing works");
}

void test_attach_and_detach(TestResult* r)
{
    t_start(r);
    RtvConfig c = rtv_config_default();
    c.LibraryPath = ".";
    /* a first cycle warms up what is allocated once per process (network, counters) */
    FunctionBindList* b0 = bind_list_create();
    T_ASSERT(r, rtv_attach(b0, &c) == 2, "rooms and realtime started");
    rtv_detach();
    bind_list_release(b0);
    long long before = live_blocks();
    for (int i = 0; i < 3; i++)
    {
        FunctionBindList* b = bind_list_create();
        int started = rtv_attach(b, &c);
        T_ASSERT(r, started == 2, "cycle %d: %d parts started (expected 2: rooms and realtime)", i, started);
        T_ASSERT(r, rtv_rooms_create("cycle", 0, NULL, NULL, ROLE_NONE, NULL) == RTV_ROOM_OK, "cycle %d: a room works", i);
        rtv_detach();
        T_ASSERT(r, rtv_rooms_count() == 0, "cycle %d: after detach, no room", i);
        rtv_detach();                                          /* twice is harmless */
        bind_list_release(b);
    }
    long long after = live_blocks();
    T_ASSERT(r, after - before <= 0, "%lld pool blocks left alive after 3 attach/detach cycles", after - before);
}

void test_config_from_caller_not_environment(TestResult* r)
{
    t_start(r);
    set_env("REALTIME_VIDEO_LIBRARY", "Z:/from-the-environment");
    RtvConfig c = rtv_config_default();
    c.EnableRooms = 0;
    c.LibraryPath = "from-the-config";
    FunctionBindList* b = bind_list_create();
    T_ASSERT(r, rtv_attach(b, &c) == 1, "realtime started");
    const char* lib = rtv_realtime_library();
    int ok = lib && !strcmp(lib, "from-the-config");
    rtv_detach();
    bind_list_release(b);
    set_env("REALTIME_VIDEO_LIBRARY", "");
    T_ASSERT(r, ok, "the library folder is '%s'; expected the caller's 'from-the-config'", lib ? lib : "(none)");
}
