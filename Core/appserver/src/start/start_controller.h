#pragma once

#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

// First-use routes (see appserver_start.h).
//   POST /api/start/file            upload + open or reuse + prepare
//   GET  /api/start/state/<id>      read-only state
//   POST /api/start/prepare/<id>    explicit preparation (and retry)
void     appstart_controller_init(void);   // once, before the routes answer
Element* appstart_file_route(Message* message);
Element* appstart_route(Message* message);
Element* appstart_camera_route(Message* message);   // POST /api/start/camera {device?}
Element* appstart_direct_route(Message* message);
Element* appstart_room_route(Message* message);     // /api/start/room[/<id>[/<participant>|admit|reject|end]]   // GET/POST /api/start/direct {source?, video?, device?}

// The plans behind the routes, as JSON (the caller frees with yb_free), for appstream (one entry by
// URL): the same decisions and the same answers the routes give. *status = the HTTP status.
Element* appstart_file_plan(AppServerInfo* server, const char* ref, const char* prefix, int prepare, int* status);   // ref = library id or a path on the server
Element* appstart_camera_plan(const char* device, const char* prefix, int* status);
Element* appstart_direct_plan(const char* source, const char* video, const char* device, const char* host_header, int* status);
Element* appstart_room_plan(const char* id, const char* participant, int* status);

#ifdef __cplusplus
}
#endif
