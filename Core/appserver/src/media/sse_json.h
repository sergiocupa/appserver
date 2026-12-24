//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  JSON text of each processing event, in the page's protocol (SSE).
//
//  Kept apart from video_controller.c so it can be tested without starting the server
//  (test/unittests/test_sse_json.c; RELEASE.html, item 2.1.6).

#pragma once
#include <stddef.h>
#include "frag_process.h"   // FragRun, GwEvent

#ifdef __cplusplus
extern "C" {
#endif

// List of the tracks already done, accumulated for the HLS and DASH "done" event.
typedef struct { char json[2048]; int n; } SseTracks;

// Builds the event JSON in 'out'. 0 = nothing to publish; 1 = publish, accumulating on the topic;
// 2 = publish REPLACING the last one of the same 'slot' (progress: only the latest matters).
int sse_json_event(const FragRun* run, const GwEvent* ev, SseTracks* tracks,
                   char* out, size_t cap, char* slot, size_t slot_cap);

#ifdef __cplusplus
}
#endif
