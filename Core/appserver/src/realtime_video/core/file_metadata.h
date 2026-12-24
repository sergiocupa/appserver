//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Metadata of a library video (phase 8.8): subtitles and objects next to the file, which the
//  server sends over the DataChannel along with each frame (routes/realtime_controller). Logic and
//  text parsing only, like the rest of core/.
//
//    <folder>/subtitles.vtt  WebVTT: "hh:mm:ss.mmm --> hh:mm:ss.mmm" (or "mm:ss.mmm") and the text
//                            (one or more lines) up to the blank line; the WEBVTT header, the cue
//                            identifiers and the NOTE/STYLE blocks are skipped.
//    <folder>/objects.txt    one box per line: "t_ms x y width height [label]"; '#' starts a comment.
//
//  Time: the file's time (0 = start of the video). The items go to the phase 8.1 timeline
//  (video_datasync) a little at a time, a few seconds ahead of the current frame, with the session
//  offset and the loop epoch (each time the file loops back to the start the epoch goes up and what
//  was left from the previous loop is dropped). A subtitle is RELIABLE_ORDERED (sent once, on the
//  start frame, with its duration); an object is UNRELIABLE_TIMED (if its frame went by and nobody
//  took it, it expires after 1 s). The payload is a ready JSON fragment:
//  "type":"box","x":..,"y":..,"w":..,"h":..,"label":".." or "type":"subtitle","text":"..","dur":<us>
//  (text with quotes and backslashes escaped).
//
//  Tests: RealtimeVideo.FileMetadataOnTimeline (unittests); with Chrome,
//  Core/WebRtc/test/interop/realtime88.py.

#ifndef RTV_FILE_METADATA_H
#define RTV_FILE_METADATA_H

#ifdef __cplusplus
extern "C" {
#endif

#include "datachannel_sync.h"
#include <stdint.h>

#define META_TEXT_MAX       256
#define META_OBJECT_LIFE_US 1000000     /* us: an object whose frame went by expires after 1 s */

typedef struct VideoMetaItem
{
    int64_t T;                       /* us, file time */
    int64_t Dur;                     /* subtitle: duration in us */
    int     Subtitle;
    int     X, Y, W, H;
    char    Text[META_TEXT_MAX];     /* subtitle: the text; box: the label */
} VideoMetaItem;

typedef struct VideoMetaFile
{
    VideoMetaItem* Items;            /* in time order */
    int            N, Cap;
    int            Cursor;           /* next item to go to the timeline in this loop */
    int            Subtitles, Objects;
    int            BadLines;         /* lines that could not be understood (counted, ignored) */
} VideoMetaFile;

/* Reads the two files in the folder (whichever exist). Returns how many items (0 = no file or empty
 * files). Text in memory also works (video_meta_parse_vtt / video_meta_parse_objects). */
int  video_meta_load(VideoMetaFile* m, const char* folder);
int  video_meta_parse_vtt(VideoMetaFile* m, const char* text, size_t n);
int  video_meta_parse_objects(VideoMetaFile* m, const char* text, size_t n);
void video_meta_free(VideoMetaFile* m);

/* Back to the start of the file: the cursor restarts (the epoch belongs to the caller). */
void video_meta_restart(VideoMetaFile* m);

/* Puts on the timeline the items with file time <= until_us, each at offset_us + T, in 'epoch'.
 * Returns how many went in (-1 bad argument). */
int  video_meta_push_until(VideoMetaFile* m, VideoDataSyncManager* ds, int64_t until_us, int64_t offset_us, vepoch_t epoch);

#ifdef __cplusplus
}
#endif

#endif /* RTV_FILE_METADATA_H */
