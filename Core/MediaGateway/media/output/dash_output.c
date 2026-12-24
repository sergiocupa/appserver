//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#include "dash_output.h"
#include "dash_manifest.h"
#include "mux_webm.h"
#include "atomics.h"

#define DASH_OUTPUT_MAX 10
struct DashOutput
{
    char dir[1024], id[DASH_OUTPUT_MAX][64];
    int av1, count, segment_ms, audio_count;
    DashManifestTrack tracks[DASH_OUTPUT_MAX];
    AudFmp4* audio[2];
    MpdSeg* timeline; int timeline_count, timeline_cap;
    xatomic_int failed;
};
struct DashChunk { WebmMux* mux; DashOutput* output; };

const char* dash_output_manifest(MediaCodec codec) { return mpd_webm_manifest(codec == MEDIA_CODEC_AV1); }

DashOutput* dash_output_open(const char* dir, MediaCodec codec, int fps, int segment_ms,
                             const MediaTrackOut* video, int count)
{
    if (!dir || !video || count <= 0 || count > DASH_OUTPUT_MAX) return 0;
    DashOutput* out = (DashOutput*)GW_CALLOC(1, sizeof(*out));
    if (!out) return 0;
    snprintf(out->dir, sizeof(out->dir), "%s", dir);
    out->av1 = codec == MEDIA_CODEC_AV1; out->count = count; out->segment_ms = segment_ms;
    atomic_initialize_inline(&out->failed, 0);
    for (int i = 0; i < count; i++)
    {
        snprintf(out->id[i], sizeof(out->id[i]), "%s-%s", mpd_webm_tag(out->av1), video[i].Name ? video[i].Name : "source");
        out->tracks[i].Id = out->id[i]; out->tracks[i].Width = video[i].Width;
        out->tracks[i].Height = video[i].Height; out->tracks[i].Bandwidth = video[i].Bandwidth;
        WebmMux* init = webm_open_segmented(out->dir, out->id[i], out->av1 ? "V_AV1" : "V_VP9",
                         video[i].Width, video[i].Height, fps, segment_ms, 0, 0, 0, 0, 0);
        if (!init || webm_close(init) != 0) atomic_set_inline(&out->failed, 1);
    }
    return out;
}

int dash_output_audio_add(DashOutput* out, const MediaTrackOut* t)
{
    if (!out || !t || out->audio_count >= 2) return 0;
    char prefix[64]; snprintf(prefix, sizeof(prefix), "dash-%s", t->Name ? t->Name : "audio");
    AudFmp4* a = aud_fmp4_open(out->dir, prefix, t->Extra, t->ExtraLen, t->SampleRate, t->Channels, out->segment_ms);
    if (!a) { atomic_set_inline(&out->failed, 1); return 0; }
    out->audio[out->audio_count++] = a;
    return 1;
}
void dash_output_audio_write(DashOutput* out, int track, const GwPacket* packet)
{
    if (out && track >= 0 && track < out->audio_count) aud_fmp4_write(out->audio[track], packet);
}
int dash_output_failed(const DashOutput* out)
{
    if (!out || atomic_get_inline((xatomic_int*)&out->failed)) return 1;
    for (int i = 0; i < out->audio_count; i++) if (aud_fmp4_failed(out->audio[i])) return 1;
    return 0;
}
int dash_output_segment(DashOutput* out, int64_t start_ms, int64_t duration_ms)
{
    if (!out) return 0;
    if (out->timeline_count == out->timeline_cap)
    {
        int cap = out->timeline_cap ? out->timeline_cap * 2 : 128;
        MpdSeg* p = (MpdSeg*)GW_REALLOC(out->timeline, (size_t)cap * sizeof(*p));
        if (!p) { atomic_set_inline(&out->failed, 1); return 0; }
        out->timeline = p; out->timeline_cap = cap;
    }
    MpdSeg* t = &out->timeline[out->timeline_count++]; t->t = start_ms; t->d = duration_ms;
    return 1;
}
DashChunk* dash_output_chunk(DashOutput* out, int track, int number)
{
    if (!out || track < 0 || track >= out->count || atomic_get_inline(&out->failed)) return 0;
    DashChunk* chunk = (DashChunk*)GW_CALLOC(1, sizeof(*chunk));
    if (!chunk) { atomic_set_inline(&out->failed, 1); return 0; }
    chunk->output = out;
    chunk->mux = webm_open_chunk(out->dir, out->id[track], number);
    if (!chunk->mux) { atomic_set_inline(&out->failed, 1); GW_FREE(chunk); return 0; }
    return chunk;
}
int dash_chunk_write(DashChunk* chunk, int64_t pts_ms, int key, const uint8_t* data, int size)
{
    if (!chunk) return -1;
    int rc = webm_write_video(chunk->mux, pts_ms, key, data, size);
    if (rc < 0) atomic_set_inline(&chunk->output->failed, 1);
    return rc;
}
int dash_chunk_close(DashChunk* chunk)
{
    if (!chunk) return -1;
    int rc = webm_close(chunk->mux);
    if (rc != 0) atomic_set_inline(&chunk->output->failed, 1);
    GW_FREE(chunk); return rc;
}
int dash_output_close(DashOutput* out, int aborted, int64_t video_end_ms)
{
    if (!out) return -1;
    for (int i = 0; i < out->audio_count; i++) aud_fmp4_finish(out->audio[i]);
    if (out->timeline_count && video_end_ms > out->timeline[out->timeline_count - 1].t)
        out->timeline[out->timeline_count - 1].d = video_end_ms - out->timeline[out->timeline_count - 1].t;
    for (int i = 0; i < out->count; i++) { out->tracks[i].Timeline = out->timeline; out->tracks[i].Count = out->timeline_count; }
    int failed = dash_output_failed(out);
    if (!aborted && !failed && !dash_manifest_write(out->dir, out->av1, 0, video_end_ms,
                         out->tracks, out->count, out->audio, out->audio_count)) failed = 1;
    if (aborted || failed) dash_manifest_remove(out->dir, out->av1);
    for (int i = 0; i < out->audio_count; i++) aud_fmp4_close(out->audio[i]);
    GW_FREE(out->timeline); GW_FREE(out);
    return failed ? -1 : 0;
}
