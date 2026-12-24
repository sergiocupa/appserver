//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Input source discovery route. Serializes the device_enum tree with yason.

#include "device_controller.h"
#include "enc_select.h"   // backend selector (hardware -> GPU -> SIMD -> threads)
#include "device_enum.h"
#include "../ipc/media_link.h"   // the drivers and the file are read in the media process
#include "frag_session.h"
#include "yason_build.h"
#include "gw_path.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static void route_at(Message* message, int idx, char* out, size_t out_size)
{
    if (out_size > 0) out[0] = '\0';
    if (idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    int n = (int)(s->Length < (int)out_size - 1 ? s->Length : (int)out_size - 1);
    memcpy(out, s->Content, n);
    out[n] = '\0';
}

static const char* codec_slug(MediaCodec c)
{
    switch (c)
    {
        case MEDIA_CODEC_H264: return "h264";
        case MEDIA_CODEC_H265: return "h265";
        case MEDIA_CODEC_VP9:  return "vp9";
        case MEDIA_CODEC_AV1:  return "av1";
        case MEDIA_CODEC_OPUS: return "opus";
        case MEDIA_CODEC_AAC:  return "aac";
        default:               return "";
    }
}

// One entry per video codec, with the backends in the ORDER the selector tries them. "selected" is
// the first available -- the one that will actually serve. The skipped ones come with the reason:
// that is what explains why a machine did not use the GPU.
static void emit_backends(Element* root, const char* key, const MediaDevices* d, int decoder)
{
    static const MediaCodec vc[] = { MEDIA_CODEC_H264, MEDIA_CODEC_H265, MEDIA_CODEC_VP9, MEDIA_CODEC_AV1 };
    Element* arr = yb_array(root, key);
    for (int ci = 0; ci < (int)(sizeof(vc) / sizeof(vc[0])); ci++)
    {
        Element* eo = yb_array_object(arr);
        yb_str(eo, "codec", codec_slug(vc[ci]));
        const char* selected = "";
        Element* ba = yb_array(eo, "backends");
        for (int k = 0; d && k < d->Backends; k++)
        {
            const MediaBackend* bi = &d->Backend[k];
            if (bi->Decoder != decoder || bi->Codec != (int)vc[ci]) continue;
            Element* b = yb_array_object(ba);
            yb_str (b, "name",      bi->Name);
            yb_str (b, "detail",    bi->Detail);
            yb_str (b, "tier",      enc_tier_name((EncTier)bi->Tier));
            yb_bool(b, "available", bi->Available);
            yb_str (b, "why",       bi->Why);
            Element* os = yb_array(b, "os");
            if (bi->Os & ENC_OS_WINDOWS)   yb_array_str(os, "windows");
            if (bi->Os & ENC_OS_LINUX)     yb_array_str(os, "linux");
            Element* ar = yb_array(b, "arch");
            if (bi->Arch & ENC_ARCH_X64)   yb_array_str(ar, "x64");
            if (bi->Arch & ENC_ARCH_ARM64) yb_array_str(ar, "arm64");
            if (!*selected && bi->Available) selected = bi->Name;
        }
        yb_str(eo, "selected", selected);
    }
}

// This server's platform: the same route that lists the devices also tells which OS/architecture
// it runs on and which SIMD the CPU has -- that is what decides the tiers above.
static void emit_platform(Element* root)
{
    Element* pf = yb_object(root, "platform");
    yb_str(pf, "os",   enc_current_os()   == ENC_OS_WINDOWS ? "windows" : "linux");
    yb_str(pf, "arch", enc_current_arch() == ENC_ARCH_ARM64 ? "arm64"   : "x64");
    const CpuFeatures* f = cpu_features();
    Element* simd = yb_array(pf, "simd");
    if (f->sse2)   yb_array_str(simd, "sse2");
    if (f->ssse3)  yb_array_str(simd, "ssse3");
    if (f->sse41)  yb_array_str(simd, "sse4.1");
    if (f->avx)    yb_array_str(simd, "avx");
    if (f->avx2)   yb_array_str(simd, "avx2");
    if (f->avx512) yb_array_str(simd, "avx512");
    if (f->neon)   yb_array_str(simd, "neon");
}

static const char* pixfmt_slug(GwPixFmt p)
{
    switch (p)
    {
        case GW_PIX_I420:  return "i420";
        case GW_PIX_NV12:  return "nv12";
        case GW_PIX_YUYV:  return "yuyv";
        case GW_PIX_RGB24: return "rgb24";
        default:           return "";
    }
}

Element* appmedia_device_route(Message* message)
{
    if (!message) return 0;

    // Route: .../devices[/<session>]
    int base = -1;
    for (int i = 0; i < message->Route.Count; i++)
    {
        StringX* s = (StringX*)message->Route.Items[i];
        if (s->Length == 7 && memcmp(s->Content, "devices", 7) == 0) { base = i; break; }
    }
    char session[80]; session[0] = '\0';
    if (base >= 0) route_at(message, base + 1, session, sizeof(session));

    Element* root = yb_root_object();
    Element* arr  = yb_array(root, "devices");

    // ---- session file (when there is one): same format as the cameras -------------
    // For a file there is no choice -- resolution, fps and codec come from the video itself --, so it
    // shows up as a device with ONE stream and ONE combination, and the UI just disables the fields.
    if (session[0] && frag_session_exists(session))
    {
        char dir[768], src[900];
        frag_session_dir(session, dir, sizeof(dir));
        gw_path_join(src, sizeof(src), dir, "source.mp4");

        if (gw_file_exists(src))
        {
            MediaProbed* file = (MediaProbed*)calloc(1, sizeof(MediaProbed));
            if (file && media_link_probe(media_link_server(), src, 0, file) == MEDIA_PROBE_OK)
            {
                const char* vcodec = file->Plan.VideoCodec;
                Element* d = yb_array_object(arr);
                yb_str(d, "id",   "file:source.mp4");
                yb_str(d, "name", "Session file (source.mp4)");
                yb_str(d, "kind", "file");
                yb_num(d, "duration", file->Plan.Duration, 3);

                Element* streams = yb_array(d, "streams");
                Element* s = yb_array_object(streams);
                yb_str (s, "label",     vcodec[0] ? vcodec : "video");
                yb_bool(s, "raw",       0);
                yb_str (s, "codec",     vcodec);
                yb_str (s, "pixfmt",    "");
                yb_bool(s, "supported", 1);

                Element* res = yb_array(s, "resolutions");
                Element* ro  = yb_array_object(res);
                yb_int(ro, "width",  file->Plan.Width);
                yb_int(ro, "height", file->Plan.Height);
                Element* fl = yb_array(ro, "fps");
                yb_array_int(fl, (long long)(file->Plan.Fps + 0.5));
            }
            free(file);
        }
    }

    // ---- cameras -----------------------------------------------------------
    MediaDevices* found = media_link_devices(media_link_server(), 1);
    DevList* list = found ? found->List : NULL;
    int n = found ? found->Count : -1;
    for (int i = 0; list && i < n && i < list->Count; i++)
    {
        const DevInfo* dev = &list->Items[i];
        Element* d = yb_array_object(arr);
        yb_str(d, "id",   dev->Id);
        yb_str(d, "name", dev->Name);
        yb_str(d, "kind", dev->Kind);

        Element* streams = yb_array(d, "streams");
        for (int k = 0; k < dev->StreamCount; k++)
        {
            const DevStream* st = &dev->Streams[k];
            Element* s = yb_array_object(streams);
            yb_str (s, "label",     st->Label);
            yb_bool(s, "raw",       st->Raw);
            yb_str (s, "codec",     codec_slug(st->Codec));
            yb_str (s, "pixfmt",    pixfmt_slug(st->PixFmt));
            yb_bool(s, "supported", st->Supported);

            Element* res = yb_array(s, "resolutions");
            for (int ri = 0; ri < st->ResCount; ri++)
            {
                const DevResolution* r = &st->Res[ri];
                Element* ro = yb_array_object(res);
                yb_int(ro, "width",  r->Width);
                yb_int(ro, "height", r->Height);
                Element* fl = yb_array(ro, "fps");
                for (int f = 0; f < r->FpsCount; f++) yb_array_num(fl, r->Fps[f], 3);
            }
        }
    }

    // n < 0 = the capture subsystem did not come up (MF/V4L2). The list can legitimately be empty
    // on a machine without a camera, so the two cases must be distinguishable.
    emit_platform(root);
    emit_backends(root, "encoders", found, 0);
    emit_backends(root, "decoders", found, 1);
    yb_bool(root, "captureAvailable", n >= 0);
    if (n < 0) yb_str(root, "captureError", found ? found->Why : "the server is out of memory");
    media_devices_free(found);

    StringX* out = yb_render(root);
    if (out)
    {
        message->Response = message_response_create_content(HTTP_STATUS_OK, APPLICATION_JSON, out->Content, (int)out->Length);
        yb_free_render(out);
    }
    else message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "render failed");
    yb_free(root);
    return 0;
}
