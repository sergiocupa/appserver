#pragma once

#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

// SINGLE input configuration route:
//   GET /api/media/devices            -> every camera + its combinations
//   GET /api/media/devices/<session>  -> the same, plus the session file as a "device" of kind
//                                        "file" (read-only fields)
//
// One query returns the whole tree (device -> stream -> resolution -> fps), because the options
// are NOT independent: a camera may give 1080p at 30 fps in MJPG and only 5 fps in YUY2. Separate
// routes per parameter would deliver invalid combinations.
Element* appmedia_device_route(Message* message);

#ifdef __cplusplus
}
#endif
