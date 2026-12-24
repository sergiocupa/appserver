//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Default output settings: what the gateway uses when the caller chooses nothing.
//
//  Two levels, on purpose:
//    - a ZEROED MediaProfile keeps meaning "inherit everything from the input" (existing callers);
//    - media_profile_default() is the ready-to-use profile: MP4 file, the input's codec when MP4
//      carries it (H.264 otherwise, and always for raw sources), the input's resolution limited to
//      1080p, the input's frame rate, AAC audio, medium bitrate and the encoder chosen by the
//      selector (enc_select.h).

#pragma once
#include "gw_types.h"

#define GW_DEFAULT_WIDTH    1920
#define GW_DEFAULT_HEIGHT   1080
#define GW_DEFAULT_FPS      30
#define GW_DEFAULT_MAX_SIDE 1080   // smaller side: a portrait 1080x1920 video is also "1080p"

void media_profile_default(MediaProfile* p);

// Medium bitrate for a codec, resolution and frame rate: enough for motion without visible blocks.
// H.264: 1080p30 = 6 Mb/s, 720p30 = 3.5, 480p30 = 1.6; interpolated by area in between, up to 1.5x
// at 60 fps; VP9, AV1 and H.265 use 65% of it. fps <= 0 counts as 30.
int gw_default_bitrate(MediaCodec codec, int width, int height, double fps);

// Largest even size, same proportion, whose smaller side fits 'max_side'. Never enlarges.
void gw_fit_side(int* width, int* height, int max_side);

// Resolves every 0/NONE field of 'in' against the input stream. Used by gateway_run.
void gw_effective_profile(const MediaProfile* in, const MediaStreamInfo* vin, MediaProfile* eff);
