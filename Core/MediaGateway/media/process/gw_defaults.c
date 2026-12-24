//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Default output settings. See gw_defaults.h.

#include "gw_defaults.h"

void media_profile_default(MediaProfile* p)
{
    if (!p) return;
    GW_ZERO(p, sizeof(*p));
    p->Container  = CONT_MP4_FILE;
    p->AudioCodec = MEDIA_CODEC_AAC;
    p->SegmentMs  = 2000;
    p->Mode       = GW_VOD;
    p->MaxSide    = GW_DEFAULT_MAX_SIDE;
    // VideoCodec, size, frame rate and bitrate stay 0: gw_effective_profile fills them from the input.
}

int gw_default_bitrate(MediaCodec codec, int width, int height, double fps)
{
    // H.264 at 30 fps, by the area of a frame.
    static const struct { double px, bps; } T[] =
    {
        {  256.0 *  144,   200000 }, {  426.0 *  240,   500000 }, {  640.0 *  360,   900000 },
        {  854.0 *  480,  1600000 }, { 1280.0 *  720,  3500000 }, { 1920.0 * 1080,  6000000 },
        { 2560.0 * 1440, 10000000 }, { 3840.0 * 2160, 20000000 }
    };
    const int n = (int)(sizeof(T) / sizeof(T[0]));
    double px = (double)width * (double)height, b;

    if (px <= T[0].px) b = T[0].bps;
    else if (px >= T[n - 1].px) b = T[n - 1].bps;
    else
    {
        int i = 1;
        while (px > T[i].px) i++;
        b = T[i - 1].bps + (px - T[i - 1].px) / (T[i].px - T[i - 1].px) * (T[i].bps - T[i - 1].bps);
    }

    if (fps > 30.0) b *= 1.0 + 0.5 * ((fps >= 60.0 ? 60.0 : fps) - 30.0) / 30.0;
    if (codec == MEDIA_CODEC_H265 || codec == MEDIA_CODEC_VP9 || codec == MEDIA_CODEC_AV1) b *= 0.65;
    return (int)(b + 0.5);
}

void gw_fit_side(int* width, int* height, int max_side)
{
    int side = *width < *height ? *width : *height;
    if (max_side <= 0 || side <= max_side || side <= 0) return;
    *width  = (int)((double)*width  * max_side / side + 0.5) & ~1;
    *height = (int)((double)*height * max_side / side + 0.5) & ~1;
}

static int mp4_carries(MediaCodec c)
{
    return c == MEDIA_CODEC_H264 || c == MEDIA_CODEC_H265 || c == MEDIA_CODEC_VP9 || c == MEDIA_CODEC_AV1;
}

void gw_effective_profile(const MediaProfile* in, const MediaStreamInfo* vin, MediaProfile* eff)
{
    *eff = *in;
    if (eff->Width <= 0 && eff->Height <= 0 && eff->MaxSide > 0)
    {
        int w = vin->Width, h = vin->Height;
        gw_fit_side(&w, &h, eff->MaxSide);
        eff->Width = w; eff->Height = h;
    }
    if (eff->Width  <= 0) eff->Width  = vin->Width;
    if (eff->Height <= 0) eff->Height = vin->Height;
    if (eff->Fps    <= 0) eff->Fps    = (int)(vin->Fps + 0.5);

    if (eff->VideoCodec == MEDIA_CODEC_NONE)
    {
        // A raw source has no codec to inherit. In an MP4 file, a codec the container does not
        // carry, or one that would have to be re-encoded without an encoder here, becomes H.264.
        eff->VideoCodec = vin->Raw ? MEDIA_CODEC_H264 : vin->Codec;
        if (eff->Container == CONT_MP4_FILE)
        {
            int resized = eff->Width != vin->Width || eff->Height != vin->Height;
            if (!mp4_carries(eff->VideoCodec) || (resized && !media_codec_available(eff->VideoCodec)))
                eff->VideoCodec = MEDIA_CODEC_H264;
        }
    }
    if (eff->BitrateBps <= 0) eff->BitrateBps = gw_default_bitrate(eff->VideoCodec, eff->Width, eff->Height, eff->Fps);
}
