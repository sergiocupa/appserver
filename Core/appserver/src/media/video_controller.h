#pragma once

#include "appserver.h"

#ifdef __cplusplus
extern "C" {
#endif

// Video routes. The sessions root, the public prefix and the default cut-file mode are configured
// in the MediaGateway (frag_session_init, frag_set_public_prefix, frag_set_default_cut_mode) by
// appmedia_attach, not here: this controller only handles HTTP and the uploaded source.
//   POST /api/video/prepare                         upload + plan
//   GET  /api/video/prepare-stream/<folder>         HLS (EventSource)
//   GET  /api/video/prepare-dash/<folder>[/<codec>] DASH VP9|AV1 (EventSource)
//   GET  /api/video/convert/<folder>/<codec>        single file (EventSource)
Element* appmedia_video_prepare(Message* message);
Element* appmedia_video_hls(Message* message);
Element* appmedia_video_dash(Message* message);
Element* appmedia_video_convert(Message* message);

// For the first-use coordination (src/start): the same upload write and the same DASH job as the
// routes above, so a page following /api/video/prepare-dash/<folder>/<codec> sees the same job.
// save_body: 1 = written; 0 = failed ('err' gets the reason).
int appmedia_video_save_body(Message* message, const char* path, char* err, size_t err_size);
// Topic (and job key) of the DASH preparation of 'folder'.
void appmedia_video_dash_topic(const char* folder, int av1, char* out, size_t out_size);
// Starts the DASH job of 'folder' unless one is already running. 1 = started; 0 = already running;
// -1 = out of memory.
int appmedia_video_dash_start(AppServerInfo* server, const char* folder, int av1);
// The same for the H.264 preparation (HLS + DASH manifests over the same segments), the job of
// /api/video/prepare-stream/<folder>.
void appmedia_video_h264_topic(const char* folder, char* out, size_t out_size);
int appmedia_video_h264_start(AppServerInfo* server, const char* folder);

#ifdef __cplusplus
}
#endif
