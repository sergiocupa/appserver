//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Media and protocol contracts for continuous streaming.

#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "protocol_contracts.h"
#include <string.h>

const char* video_codec_name(VideoCodecType codec)
{
    switch (codec)
    {
        case VCODEC_H264:  return "H.264";
        case VCODEC_H265:  return "H.265";
        case VCODEC_VP8:   return "VP8";
        case VCODEC_VP9:   return "VP9";
        case VCODEC_AV1:   return "AV1";
        case VCODEC_MJPEG: return "MJPEG";
        case VCODEC_RAW:   return "RAW";
        default:           return "None";
    }
}

const char* video_forward_reason_name(VideoForwardReason reason)
{
    switch (reason)
    {
        case REASON_MATCHING_CODEC_AND_PROFILE: return "Codec and profile compatible (zero-transcode)";
        case REASON_CODEC_MISMATCH:             return "Codec mismatch";
        case REASON_PROFILE_INCOMPATIBLE:       return "Codec profile/level mismatch";
        case REASON_COMPOSITION_REQUESTED:      return "Pixel composition requested";
        case REASON_SCALING_REQUIRED:           return "Scaling required";
        case REASON_REPACK_REQUIRED:            return "Repackaging (NAL format or out-of-band parameters)";
        default:                                return "Unknown";
    }
}

VideoForwardMode video_forward_evaluate(const VideoStreamConfig* source,
                                        const VideoStreamConfig* receiver,
                                        VideoForwardReason* out_reason)
{
    VideoForwardReason dummy;
    if (!out_reason) out_reason = &dummy;

    if (!source || !receiver)
    {
        *out_reason = REASON_CODEC_MISMATCH;
        return TRANSCODE_REQUIRED;
    }

    /* A receiver with a stated codec different from the source requires transcoding */
    if (receiver->Codec != VCODEC_NONE && receiver->Codec != source->Codec)
    {
        *out_reason = REASON_CODEC_MISMATCH;
        return TRANSCODE_REQUIRED;
    }

    /* Different profile (both stated) or a level above what the receiver decodes: the bitstream
     * cannot be used as it is */
    if ((receiver->Profile > 0 && source->Profile > 0 && receiver->Profile != source->Profile) ||
        (receiver->Level > 0 && source->Level > receiver->Level))
    {
        *out_reason = REASON_PROFILE_INCOMPATIBLE;
        return TRANSCODE_REQUIRED;
    }

    /* If the receiver explicitly requires a resolution different from the source, scaling is needed */
    if (receiver->Width > 0 && receiver->Height > 0 &&
        (receiver->Width != source->Width || receiver->Height != source->Height))
    {
        *out_reason = REASON_SCALING_REQUIRED;
        return TRANSCODE_REQUIRED;
    }

    /* The same bitstream in another packaging: NALs with start codes to length prefix (or the
     * reverse), or the receiver requires out-of-band parameters and the source only sends them in
     * the keyframes (the repackager takes the SPS/PPS from the first keyframe) */
    if ((receiver->Format != VFORMAT_ANY && source->Format != VFORMAT_ANY && receiver->Format != source->Format) ||
        (receiver->ParamsOutOfBand && !source->ParamsOutOfBand))
    {
        *out_reason = REASON_REPACK_REQUIRED;
        return FORWARD_REPACK;
    }

    /* Compatible codec and resolution: direct forwarding without re-encoding comes first */
    *out_reason = REASON_MATCHING_CODEC_AND_PROFILE;
    return FORWARD_DIRECT;
}

int video_stream_config_from_sps(VideoStreamConfig* cfg, VideoCodecType codec, const uint8_t* nal, size_t n)
{
    if (!cfg || !nal) return 0;
    if (codec == VCODEC_H264)
    {
        if (n < 4 || (nal[0] & 0x1F) != 7) return 0;
        cfg->Profile = nal[1];
        cfg->Level = nal[3];
        return 1;
    }
    if (codec == VCODEC_H265)
    {
        if (n < 3 || ((nal[0] >> 1) & 0x3F) != 33) return 0;
        /* the RBSP after the 2-byte header, without the 0x03 emulation prevention bytes */
        uint8_t rb[16];
        size_t k = 0, zeros = 0;
        for (size_t i = 2; i < n && k < sizeof rb; i++)
        {
            if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
            zeros = nal[i] == 0 ? zeros + 1 : 0;
            rb[k++] = nal[i];
        }
        if (k < 13) return 0;
        /* rb[0]: vps_id, max_sub_layers, temporal_id_nesting; rb[1]: space, tier, profile_idc;
         * rb[2..5]: compatibility flags; rb[6..11]: constraint flags; rb[12]: general_level_idc */
        cfg->Profile = rb[1] & 0x1F;
        cfg->Level = rb[12];
        return 1;
    }
    return 0;
}

void video_session_init(VideoLogicalSession* session, const char* session_id, const char* participant_id)
{
    if (!session) return;
    memset(session, 0, sizeof(*session));

    session->State = VSESSION_CREATED;
    session->CurrentEpoch = 1;
    session->DataChannelReady = true;

    if (session_id && session_id[0])
    {
        size_t len = strlen(session_id);
        if (len >= sizeof(session->SessionId)) len = sizeof(session->SessionId) - 1;
        memcpy(session->SessionId, session_id, len);
        session->SessionId[len] = '\0';
    }

    if (participant_id && participant_id[0])
    {
        size_t len = strlen(participant_id);
        if (len >= sizeof(session->ParticipantId)) len = sizeof(session->ParticipantId) - 1;
        memcpy(session->ParticipantId, participant_id, len);
        session->ParticipantId[len] = '\0';
    }
}

/* Accepted transitions (finding SIG-05: any used to be accepted, even CLOSED -> ACTIVE). The same
 * state again is accepted with no effect. Closing works from any state; CLOSED is final. */
static boolean valid_transition(VideoSessionState from, VideoSessionState to)
{
    if (from == to) return true;
    if (from == VSESSION_CLOSED) return false;
    if (to == VSESSION_CLOSED || to == VSESSION_CLOSING) return from != VSESSION_CLOSING || to == VSESSION_CLOSED;
    switch (from)
    {
        case VSESSION_CREATED:     return to == VSESSION_NEGOTIATING;
        case VSESSION_NEGOTIATING: return to == VSESSION_ACTIVE;
        case VSESSION_ACTIVE:      return to == VSESSION_PAUSED || to == VSESSION_NEGOTIATING;   /* renegotiation */
        case VSESSION_PAUSED:      return to == VSESSION_ACTIVE || to == VSESSION_NEGOTIATING;
        default:                   return false;
    }
}

boolean video_session_set_state(VideoLogicalSession* session, VideoSessionState new_state)
{
    if (!session || new_state < VSESSION_CREATED || new_state > VSESSION_CLOSED) return false;
    if (!valid_transition(session->State, new_state)) return false;
    session->State = new_state;
    return true;
}

vepoch_t video_session_bump_epoch(VideoLogicalSession* session)
{
    if (!session) return 0;
    session->CurrentEpoch++;
    return session->CurrentEpoch;
}

void video_session_attach_transport(VideoLogicalSession* session, const char* connection_id)
{
    if (!session) return;
    if (connection_id && connection_id[0])
    {
        size_t len = strlen(connection_id);
        if (len >= sizeof(session->TransportConnectionId)) len = sizeof(session->TransportConnectionId) - 1;
        memcpy(session->TransportConnectionId, connection_id, len);
        session->TransportConnectionId[len] = '\0';
    }
    else
    {
        session->TransportConnectionId[0] = '\0';
    }
}
