//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  WebRtc - nivel 0 (base): contadores que dao a volta (ver wrtc_seq.h).

#include "base/wrtc_seq.h"

int64_t wrtc_unwrap16(WrtcUnwrap* d, uint16_t v)
{
    if (!d->started)
    {
        d->started = 1;
        d->last = v;
        return d->last;
    }
    int16_t delta = (int16_t)(uint16_t)(v - (uint16_t)d->last);
    d->last += delta;
    return d->last;
}

int64_t wrtc_unwrap32(WrtcUnwrap* d, uint32_t v)
{
    if (!d->started)
    {
        d->started = 1;
        d->last = v;
        return d->last;
    }
    int32_t delta = (int32_t)(uint32_t)(v - (uint32_t)d->last);
    d->last += delta;
    return d->last;
}
