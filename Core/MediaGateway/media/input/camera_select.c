//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Choice of the camera mode. See camera_select.h.

#include "camera_select.h"
#include <math.h>

#define TARGET_W   1920
#define TARGET_H   1080
#define TARGET_FPS 30.0

// The criteria, from the most to the least important. Bigger is better in all of them.
#define CRITERIA 8
typedef struct { double v[CRITERIA]; } Score;

static Score score_of(const CamMode* m, const CameraParams* want)
{
    Score s; GW_ZERO(&s, sizeof(s));
    int    tw = TARGET_W, th = TARGET_H;
    double tf = TARGET_FPS, fluid = 24.0;
    double fps  = m->Fps > 0 ? m->Fps : TARGET_FPS;
    double area = m->Width > 0 && m->Height > 0 ? (double)m->Width * m->Height : (double)TARGET_W * TARGET_H;
    int    k = 0;

    if (want && want->Width > 0 && want->Height > 0) { tw = want->Width; th = want->Height; }
    if (want && want->Fps > 0) { tf = want->Fps; if (fluid > tf - 1.0) fluid = tf - 1.0; }

    // ---- what was asked ----
    s.v[k++] = want && want->Width > 0 && want->Height > 0 && m->Width == tw && m->Height == th;
    s.v[k++] = want && ((want->PixFmt != GW_PIX_NONE && m->Raw && m->PixFmt == want->PixFmt) ||
                        (want->Codec != MEDIA_CODEC_NONE && !m->Raw && !m->Jpeg && m->Codec == want->Codec));
    s.v[k++] = want && ((want->Mode == SRC_RAW && (m->Raw || m->Jpeg)) ||
                        (want->Mode == SRC_ENCODED && !m->Raw && !m->Jpeg));

    // ---- the default ----
    int is_fluid = fps >= fluid - 0.1;
    double cls;
    if      (is_fluid && area >= 1280.0 * 720)  cls = 5;
    else if (is_fluid && area >= 640.0 * 480)   cls = 4;
    else if (fps >= 15 && area >= 640.0 * 480)  cls = 3;
    else if (is_fluid)                          cls = 2;
    else                                        cls = fps / 30.0;   // slow: the less slow, the better
    s.v[k++] = cls;

    s.v[k++] = is_fluid && !m->Raw && !m->Jpeg && m->Codec == MEDIA_CODEC_H264 &&
               area >= 1280.0 * 720 && area <= 2560.0 * 1440;
    s.v[k++] = -floor(fabs(log(area / ((double)tw * th))) * 1000.0 + 0.5);
    s.v[k++] = m->Raw ? 4 : m->Jpeg ? 1 : m->Codec == MEDIA_CODEC_H264 ? 3 : 2;
    s.v[k++] = -fabs(fps - tf);
    return s;
}

static int better(const Score* a, const Score* b)
{
    for (int i = 0; i < CRITERIA; i++) if (a->v[i] != b->v[i]) return a->v[i] > b->v[i];
    return 0;
}

int camera_order(const CamMode* modes, int count, const CameraParams* want, int* order)
{
    int n = 0;
    if (!modes || !order || count <= 0) return 0;
    Score* sc = (Score*)GW_CALLOC((size_t)count, sizeof(Score));
    if (!sc) return 0;
    for (int i = 0; i < count; i++)
    {
        if (!modes[i].Supported) continue;
        sc[i] = score_of(&modes[i], want);
        int at = n++;
        while (at > 0 && better(&sc[i], &sc[order[at - 1]])) { order[at] = order[at - 1]; at--; }   // stable: a tie keeps the driver's order
        order[at] = i;
    }
    GW_FREE(sc);
    return n;
}

int camera_select(const CamMode* modes, int count, const CameraParams* want)
{
    int* order = count > 0 ? (int*)GW_CALLOC((size_t)count, sizeof(int)) : 0;
    int best = -1;
    if (order && camera_order(modes, count, want, order) > 0) best = order[0];
    GW_FREE(order);
    return best;
}

int camera_modes_of(const DevInfo* dev, CamMode* out, int max)
{
    int n = 0;
    if (!dev || !out) return 0;
    for (int k = 0; k < dev->StreamCount; k++)
    {
        const DevStream* st = &dev->Streams[k];
        CamMode base; GW_ZERO(&base, sizeof(base));
        base.Raw = st->Raw; base.Jpeg = st->Jpeg; base.Codec = st->Codec; base.PixFmt = st->PixFmt;
        base.Supported = st->Supported; base.Tag = k;
        if (st->ResCount == 0 && n < max) out[n++] = base;
        for (int r = 0; r < st->ResCount; r++)
        {
            const DevResolution* res = &st->Res[r];
            base.Width = res->Width; base.Height = res->Height; base.Fps = 0;
            if (res->FpsCount == 0 && n < max) out[n++] = base;
            for (int f = 0; f < res->FpsCount && n < max; f++) { base.Fps = res->Fps[f]; out[n++] = base; }
        }
    }
    return n;
}
