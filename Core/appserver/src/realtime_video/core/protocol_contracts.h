//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Protocol and media contracts for continuous, bidirectional video streaming (step 02 of the
//  original plan). Plain C, compatible with xplatbase and MSVC/GCC/Clang.

#ifndef RTV_PROTOCOL_CONTRACTS_H
#define RTV_PROTOCOL_CONTRACTS_H

#ifdef __cplusplus
extern "C" {
#endif

#include "xplatbase.h"
#include <stdint.h>
#include <stddef.h>

typedef uint64_t vtime_us;
typedef uint64_t vepoch_t;
typedef uint64_t vframe_id_t;

/* ---- Flow direction (asymmetric and independent per connection) ---- */
typedef enum VideoDirection
{
    VIDEO_DIR_NONE    = 0,
    VIDEO_DIR_INGRESS = 1,  /* Client -> server (uplink / camera) */
    VIDEO_DIR_EGRESS  = 2,  /* Server -> client (downlink / return) */
    VIDEO_DIR_BIDIR   = 3   /* Both directions over the same WebRTC connection */
} VideoDirection;

/* ---- Supported media codecs ---- */
typedef enum VideoCodecType
{
    VCODEC_NONE    = 0,
    VCODEC_H264    = 1,
    VCODEC_H265    = 2,    /* HEVC */
    VCODEC_VP8     = 3,
    VCODEC_VP9     = 4,
    VCODEC_AV1     = 5,
    VCODEC_MJPEG   = 6,
    VCODEC_RAW     = 7     /* Uncompressed (RGB / YUV) */
} VideoCodecType;

typedef enum AudioCodecType
{
    ACODEC_NONE  = 0,
    ACODEC_OPUS  = 1,
    ACODEC_AAC   = 2,
    ACODEC_PCMU  = 3,    /* G.711 u-law */
    ACODEC_PCMA  = 4     /* G.711 a-law */
} AudioCodecType;

/* ---- Preparation and forwarding modes (zero-transcode first) ---- */
typedef enum VideoForwardMode
{
    FORWARD_DIRECT     = 0, /* No encode or decode on the server: the bitstream is passed through (RTP repacketization only) */
    FORWARD_REPACK     = 1, /* Container/NALU repackaging without touching the pixels */
    TRANSCODE_REQUIRED = 2, /* Decoding and re-encoding needed (a real codec/profile mismatch) */
    COMPOSITION_PIXELS = 3  /* Graphic composition and rendering of several sources */
} VideoForwardMode;

typedef enum VideoForwardReason
{
    REASON_MATCHING_CODEC_AND_PROFILE = 0, /* Codec and parameters compatible between source and receiver */
    REASON_CODEC_MISMATCH             = 1, /* The receiver does not support the source codec */
    REASON_PROFILE_INCOMPATIBLE       = 2, /* Same codec, but an incompatible profile/level */
    REASON_COMPOSITION_REQUESTED      = 3, /* Composition on the server was requested */
    REASON_SCALING_REQUIRED           = 4, /* Resolution scaling is mandatory */
    REASON_REPACK_REQUIRED            = 5  /* Same bitstream, other packaging (NAL format or out-of-band parameters) */
} VideoForwardReason;

/* ---- How the NALs arrive (8.11, finding PIPE-03 complete) ---- */
typedef enum VideoBitstreamFormat
{
    VFORMAT_ANY    = 0,  /* not stated: accepts any */
    VFORMAT_ANNEXB = 1,  /* start code 00 00 01 (RTP, .h264 files, encoder output) */
    VFORMAT_LENGTH = 2   /* length prefix (AVCC/HVCC: MP4, MKV) */
} VideoBitstreamFormat;

/* ---- Pixel formats for raw frames ---- */
typedef enum VideoPixelFormat
{
    VPIX_UNKNOWN = 0,
    VPIX_I420    = 1,
    VPIX_NV12    = 2,
    VPIX_YUY2    = 3,
    VPIX_RGBA    = 4,
    VPIX_RGB24   = 5
} VideoPixelFormat;

/* ---- Raw frame contract ---- */
typedef struct VideoRawFrame
{
    vepoch_t         Epoch;
    vframe_id_t      FrameId;
    vtime_us         PtsUs;
    vtime_us         DurationUs;
    int              Width;
    int              Height;
    int              Fps;
    VideoPixelFormat PixFmt;
    uint8_t*         Planes[4];
    int              Strides[4];
    size_t           TotalBytes;
    void*            UserContext;
} VideoRawFrame;

/* ---- Encoded bitstream contract ---- */
typedef struct VideoEncodedPacket
{
    vepoch_t           Epoch;
    vframe_id_t        FrameId;
    vtime_us           PtsUs;
    vtime_us           DtsUs;
    vtime_us           DurationUs;
    VideoCodecType     Codec;
    boolean            IsKeyFrame;
    const uint8_t*     Data;
    size_t             Size;

    /* Extra bitstream parameters when available (SPS/PPS for H.264, VPS/SPS/PPS for H.265) */
    const uint8_t*     ExtraData;
    size_t             ExtraDataSize;

    /* Classification decided by the pipeline */
    VideoForwardMode   ForwardMode;
    VideoForwardReason ForwardReason;
} VideoEncodedPacket;

/* ---- Data and object synchronization contract over the DataChannel ---- */
typedef enum VideoDataType
{
    VDATA_EPHEMERAL_FRAME_BOX = 1, /* Ephemeral metadata bound strictly to a frameId */
    VDATA_PERSISTENT_OBJECT   = 2, /* Persistent object with id and version */
    VDATA_SUBTITLE_TIMED      = 3, /* Subtitle with start and end PTS */
    VDATA_CONTROL_COMMAND     = 4, /* Idempotent control command */
    VDATA_HEARTBEAT           = 5  /* Liveness signal without active video */
} VideoDataType;

typedef struct VideoDataMessage
{
    vepoch_t      Epoch;
    vframe_id_t   FrameId;
    vtime_us      PtsStartUs;
    vtime_us      PtsEndUs;
    uint32_t      Version;
    VideoDataType Type;
    char          ObjectId[64];
    const uint8_t* Payload;
    size_t        PayloadSize;
} VideoDataMessage;

/* ---- Stream configuration per direction ---- */
typedef struct VideoStreamConfig
{
    VideoCodecType Codec;
    int            Width;
    int            Height;
    int            Fps;
    int            BitrateKbps;
    /* Codec profile and level (H.264: SPS profile_idc and level_idc; H.265: general_profile_idc
     * and general_level_idc; 0 = not stated, accepts any). Without them, direct forwarding sent a
     * receiver a profile or level it cannot decode (finding PIPE-03). */
    int            Profile;
    int            Level;
    /* Packaging (8.11, PIPE-03 complete): the NAL format and the parameters (SPS/PPS, and the VPS
     * on H.265) out of band -- on the source, "has the configuration record" (avcC/hvcC, the SDP
     * sprop-parameter-sets); on the receiver, "requires it" (MP4, a decoder that only takes the
     * record). A different format, or a receiver requiring what the source only sends inside the
     * keyframes: repackage (FORWARD_REPACK), without touching the pixels. */
    VideoBitstreamFormat Format;
    int            ParamsOutOfBand;
} VideoStreamConfig;

/* ---- Logical session lifecycle ---- */
typedef enum VideoSessionState
{
    VSESSION_CREATED     = 0,
    VSESSION_NEGOTIATING = 1,
    VSESSION_ACTIVE      = 2,
    VSESSION_PAUSED      = 3,
    VSESSION_CLOSING     = 4,
    VSESSION_CLOSED      = 5
} VideoSessionState;

/* ---- Logical session ---- */
typedef struct VideoLogicalSession
{
    char              SessionId[64];
    char              ParticipantId[64];
    VideoSessionState State;
    vepoch_t          CurrentEpoch;

    /* Configuration per direction: send (ingress) and return (egress) */
    VideoStreamConfig IngressConfig;
    VideoStreamConfig EgressConfig;

    /* Metrics and observability */
    uint64_t          FramesIngress;
    uint64_t          FramesEgress;
    uint64_t          BytesIngress;
    uint64_t          BytesEgress;
    uint32_t          EncodersActive;
    uint32_t          DecodersActive;

    /* WebRTC transport and DataChannel state */
    char              TransportConnectionId[64];
    boolean           DataChannelReady;
    boolean           MediaActiveIngress;
    boolean           MediaActiveEgress;
} VideoLogicalSession;

/* ============================================================================
 *  Contract functions and pipeline decision (zero-transcode)
 * ========================================================================== */

/* Evaluates whether the source can be forwarded directly to the receiver without transcoding.
 * Fills out_reason with the exact reason for the decision. */
VideoForwardMode video_forward_evaluate(const VideoStreamConfig* source,
                                        const VideoStreamConfig* receiver,
                                        VideoForwardReason* out_reason);

/* Profile and level from the SPS (the NAL with its header, without the start code): H.264
 * profile_idc/level_idc; H.265 general_profile_idc/general_level_idc (with the emulation prevention
 * bytes removed). 1 = filled Profile and Level of 'cfg'; 0 = not an SPS of this codec. */
int video_stream_config_from_sps(VideoStreamConfig* cfg, VideoCodecType codec, const uint8_t* nal, size_t n);

/* Readable text for the forwarding/transcoding reason */
const char* video_forward_reason_name(VideoForwardReason reason);

/* Friendly codec name */
const char* video_codec_name(VideoCodecType codec);

/* Initializes a logical session with default settings */
void video_session_init(VideoLogicalSession* session, const char* session_id, const char* participant_id);

/* Moves the logical session to another state */
boolean video_session_set_state(VideoLogicalSession* session, VideoSessionState new_state);

/* Source change or restart: increments the time epoch keeping the session identity */
vepoch_t video_session_bump_epoch(VideoLogicalSession* session);

/* Binds a new WebRTC connection to an existing logical session (transparent network recovery) */
void video_session_attach_transport(VideoLogicalSession* session, const char* connection_id);

#ifdef __cplusplus
}
#endif

#endif /* RTV_PROTOCOL_CONTRACTS_H */
