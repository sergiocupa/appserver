#pragma once

#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

// Fragmentation session routes. The appserver does not forward the verb nor the query string, so
// the action goes in the path:
//   POST /api/session/create        (optional body: {"name":"..."})
//   GET  /api/session/list
//   GET  /api/session/get/<id>
//   POST /api/session/config/<id>   (body: {"input":{...},"output":{...},"cutFiles":"..."})
//   GET  /api/session/cancel/<id>
//   GET  /api/session/delete/<id>
Element* appmedia_session_route(Message* message);

#ifdef __cplusplus
}
#endif
