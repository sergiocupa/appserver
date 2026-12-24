//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  What the server and the media work say to each other (docs/plano-isolamento-midia.html, phase 2).
//  The server side is media_link; the working side is media_jobs, which runs in appserver-media or,
//  with one process only, inside the server: the messages are the same.
//
//  The structures travel as they are: both sides come from the same build (MEDIA_IPC_VERSION).
//  Times are microseconds. Capture times are of the machine's monotonic clock (wrtc_now_us), which
//  is the same in both processes.

#ifndef APPSERVER_MEDIA_LINK_PROTO_H
#define APPSERVER_MEDIA_LINK_PROTO_H

#include "media_supervisor.h"       /* MEDIA_MSG_LINK */
#include "frag_continuous.h"        /* FragContinuousCounters */
#include "frag_process.h"           /* FragWork, FragPlan */
#include "frag_live.h"              /* FragLiveWork */
#include "codec_loader.h"           /* CodecModuleInfo */
#include <stdint.h>

typedef enum MediaLinkMsg
{
    /* server -> work */
    LINK_SOURCE_OPEN = MEDIA_MSG_LINK,  /* MediaSourceParams */
    LINK_PLAY, LINK_PAUSE,
    LINK_SEEK,                          /* int64 position in the file */
    LINK_KEYFRAME,
    LINK_RATE,                          /* uint32 what the network carries, bit/s */
    LINK_RESIZE,                        /* int32 width, height */
    LINK_IMAGES,                        /* int32 decoded images per second (0 = none) */
    LINK_SINK_OPEN,                     /* MediaSinkParams */
    LINK_SINK_VIDEO,                    /* MediaSinkHead + Annex-B */
    LINK_SINK_AUDIO,                    /* MediaSinkHead + Opus */
    LINK_PREPARE,                       /* FragWork */
    LINK_PROBE,                         /* MediaProbeParams */
    LINK_DEVICES,                       /* int32: 1 = the codec backends too */
    LINK_LIVE,                          /* FragLiveWork */
    LINK_CODEC_BLOCK,                   /* MediaCodecAsk, On: whether it is blocked. No answer */
    LINK_CODEC_DEFAULT,                 /* int MediaCodec: load it now, before anyone asks. No answer */
    LINK_CODECS,                        /* MediaCodecAsk */
    LINK_CLOSE,                         /* a preparation: cancel it; a live HLS: stop it */
    /* work -> server */
    LINK_OPENED = MEDIA_MSG_LINK + 50,  /* MediaOpened */
    LINK_VIDEO,                         /* MediaVideoHead + encoded frame */
    LINK_AUDIO,                         /* MediaAudioHead + Opus */
    LINK_IMAGE,                         /* MediaImageHead + I420 without padding */
    LINK_SOURCE_STATUS,                 /* MediaSourceStatus */
    LINK_SINK_STATUS,                   /* MediaSinkStatus */
    LINK_WANTS_KEY,                     /* ask the sender for a key frame */
    LINK_CLOSED,                        /* the last message of a stream; sink: MediaSinkStatus */
    LINK_TASK_INFO,                     /* FragWorkInfo */
    LINK_TASK_EVENT,                    /* MediaTaskEvent */
    LINK_TASK_PROBED,                   /* MediaProbed */
    LINK_TASK_DEVICE,                   /* DevInfo, one each */
    LINK_TASK_BACKEND,                  /* MediaBackend, one each */
    LINK_TASK_LIVE_INIT,                /* MediaLiveInit + the fMP4 init */
    LINK_TASK_LIVE_SEGMENT,             /* MediaLiveSegment + a segment */
    LINK_TASK_CODEC,                    /* MediaCodecModule, one each */
    LINK_TASK_END                       /* MediaTaskEnd: the last one */
} MediaLinkMsg;

typedef enum { MEDIA_SOURCE_AUTO = 0,   /* copies the file's H.264 when a browser can take it as it is */
               MEDIA_SOURCE_ENCODE,
               MEDIA_SOURCE_COPY        /* the file's H.264 as it is, B frames too (sent in decoding order); refuses any other */ } MediaSourceMode;

typedef struct MediaSourceParams
{
    char     Tag[24];                   /* session name in the log */
    char     Path[700];                 /* file; "" = camera */
    char     Path2[700];                /* second file, side by side with the first ("" = none) */
    char     Device[400];               /* camera ("" = the first) */
    int      Camera;
    int      Mode;                      /* MediaSourceMode */
    int      Codec;                     /* MediaCodec of the encoder; 0 = H.264 */
    int      Width, Height, Fps;        /* camera: what to ask for; file: the output (0 = its own) */
    int      OutWidth, OutHeight;       /* size of the output over the above (0 = none asked) */
    uint32_t BitrateMin, BitrateStart, BitrateMax;   /* 0 = by size (video_tuning) */
    int      KeyframeSeconds;           /* 0 = 10 */
    int      Accel;                     /* MediaAccel */
    int      ForwardH264;               /* camera that sends H.264: send it on without re-encoding */
    int      Audio;                     /* 1 = the file's audio too, in Opus */
    int      Paused;                    /* 1 = opens and waits for LINK_PLAY */
    int      Once;                      /* 1 = stops at the end of the file; 0 = starts over */
    int      Unpaced;                   /* 1 = as fast as the receiver takes; 0 = at the file's pace */
    int      ImageFps;
    uint32_t NetworkBps;                /* last LINK_RATE (0 = none) */
    /* where to go on from after a restart of the media process */
    int64_t  StartUs;                   /* position in the file */
    int64_t  BaseUs;                    /* the session time of the first frame */
    int      Epoch;                     /* loops of the file so far */
    int      Silent;                    /* 1 = reopened: does not measure the encoder's profile again */
} MediaSourceParams;

typedef enum { MEDIA_OPEN_OK = 0, MEDIA_OPEN_NOT_FOUND, MEDIA_OPEN_EXISTS, MEDIA_OPEN_FAILED, MEDIA_OPEN_NO_ANSWER } MediaOpenResult;
typedef enum { MEDIA_WORK_ENCODE = 0, MEDIA_WORK_COPY, MEDIA_WORK_FORWARD } MediaWork;

typedef struct MediaOpened
{
    int      Result;                    /* MediaOpenResult */
    char     Error[200];
    int      Work;                      /* MediaWork */
    int      Width, Height, Fps;        /* of the output */
    int      SourceCodec;               /* MediaCodec; 0 = raw */
    int      Profile;                   /* H.264 profile_idc of what is sent */
    int      HasAudio;
    uint32_t BitrateMin, BitrateStart, BitrateMax;
    uint32_t SourceBps;                 /* average rate of the file's video (0 = unknown) */
    char     Backend[120];
} MediaOpened;

#define MEDIA_FRAME_KEY     1u
#define MEDIA_FRAME_BREAK   2u          /* the first one after opening, a seek or a change of size */
#define MEDIA_FRAME_ANSWER  4u          /* the key frame that was asked for */

typedef struct MediaVideoHead
{
    int64_t  PtsUs;                     /* session time: always goes forward */
    int64_t  SourceUs;                  /* position in the file */
    int64_t  CaptureUs;                 /* when it is due */
    uint32_t Flags;
    int      Epoch, Width, Height;
} MediaVideoHead;

/* Audio arrives before it is due. Break: the first one after opening or a seek -- what is still
 * waiting from before, with a time from this one on, is not to be played. */
typedef struct MediaAudioHead { int64_t PtsUs, CaptureUs, DurUs; int64_t Break; } MediaAudioHead;
typedef struct MediaImageHead { int64_t PtsUs, CaptureUs; uint64_t Number; int Width, Height; } MediaImageHead;

typedef enum { MEDIA_SRC_PAUSED = 0, MEDIA_SRC_PLAYING, MEDIA_SRC_RECOVERING, MEDIA_SRC_ENDED, MEDIA_SRC_FAILED } MediaSourceState;

/* Each second and when the state changes, always from the stream's own thread: a stream that says
 * nothing for SessionStallMs is stuck. */
typedef struct MediaSourceStatus
{
    int       State;                    /* MediaSourceState */
    char      Reason[160];
    int       Work;
    char      Backend[120];
    uint32_t  EncoderBps;
    int       Software, Reopens;
    long long Frames, KeyFrames, Bytes, Failures, Dropped, Loops;
    long long RateChanges, RateFailures, KeysServed, KeysPeriodic;
    int64_t   KeyLatencyMaxUs, KeyLatencySumUs;
    long long AudioPackets, AudioErrors, AudioGapsMs;
    long long Images, ImagesDropped;
} MediaSourceStatus;

typedef struct MediaSinkParams
{
    char Tag[24];
    char Folder[700];                   /* recording: must not exist; "" = no recording */
    int  Format;                        /* FragRecordFormat */
    int  Codec;                         /* MediaCodec; 0 = H.264 */
    int  PartMs, SegmentMs, RateBps;
    int  AudioChannels;                 /* Opus that comes with it (0 = none) */
    int  ImageFps;                      /* decoded images sent back (0 = none) */
    int  Falls;                         /* times the process fell during this recording: what it left is published
                                         * first; then it goes on in another part (frag_continuous_piece) */
    int  Pieces;                        /* folders it had when the process fell, as far as the server knows */
    int  RecoverOnly;                   /* and does not go on: the owner is closing */
} MediaSinkParams;

typedef struct MediaSinkHead
{
    uint32_t Timestamp;                 /* RTP: 90 kHz video, 48 kHz audio */
    int      Key;
    int64_t  CaptureUs;                 /* the sender's clock; -1 = not known yet */
} MediaSinkHead;

typedef struct MediaSinkStatus
{
    int       Published;                /* in LINK_CLOSED: the recording is in the library */
    int       Falls;                    /* MediaSinkParams */
    int       Recovered;                /* parts published after a fall */
    long long RecoveredFrames, RecoveredMs;
    long long CloseUs;
    long long Dropped, KeyRequests, Images, ImagesDropped, DecodeErrors;
    FragContinuousCounters Recording;
} MediaSinkStatus;

/* ---- tasks: a beginning and an end ---- */

typedef struct MediaTaskEvent           /* a GwEvent */
{
    int     Kind, TrackIndex, Width, Height, Bandwidth, Total;
    double  Progress, Duration;
    int64_t Pts;
    int     HasName, HasPlaylist, HasMessage;
    char    Name[160], Playlist[160], Message[500];
} MediaTaskEvent;

typedef struct MediaProbeParams { char Path[900]; int WithId; } MediaProbeParams;

typedef struct MediaProbed
{
    int      Ok;                        /* 0 = not a video the server can read */
    FragPlan Plan;                      /* the names of the tracks point to Names */
    char     Names[FRAG_MAX_TRACKS][16];
    int      HasId, ByMetadata;         /* frag_video_id */
    char     Id[32];
    Mp4Meta  Meta;
} MediaProbed;

typedef struct MediaBackend             /* an EncBackendInfo */
{
    int      Decoder, Codec, Tier, Available;
    unsigned Os, Arch;
    char     Name[40], Detail[96], Why[200];
} MediaBackend;

typedef enum { MEDIA_CODECS_LIST = 0, MEDIA_CODECS_LOAD /* Module, or "" = all there are in the folder */, MEDIA_CODECS_UNLOAD } MediaCodecsAction;
typedef struct MediaCodecAsk { int Action, On; char Module[32]; } MediaCodecAsk;        /* "codec_h265" */

#define MEDIA_CODEC_USERS 64
typedef struct MediaCodecModule
{
    CodecModuleInfo Info;
    int             Users;
    uint32_t        User[MEDIA_CODEC_USERS];    /* the streams and tasks that have it open */
} MediaCodecModule;

typedef struct MediaLiveInit { int Width, Height, Bitrate; } MediaLiveInit;
typedef struct MediaLiveSegment { double Duration; } MediaLiveSegment;

typedef struct MediaTaskEnd { int Rc; FragWorkMemory Memory; } MediaTaskEnd;    /* devices: Rc = how many, < 0 = no capture; codecs: codec_plugin_unload */

#endif /* APPSERVER_MEDIA_LINK_PROTO_H */
