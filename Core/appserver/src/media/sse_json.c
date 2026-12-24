//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  JSON text of each processing event (see sse_json.h).
//
//  Every text field goes in escaped (quotes, backslash and control characters) and size-limited,
//  and building uses snprintf: big text comes out cut, never crashes. It used to be sprintf_s
//  without escaping -- an error message with a Windows path or quotes became invalid JSON (the page
//  lost the event), and one bigger than the buffer aborted the process (RELEASE.html, item 2.1.6).

#include "sse_json.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// Text for inside a JSON string, into 'out' (cap bytes). Cuts at the limit without leaving an escape
// or a UTF-8 character halfway. Returns 'out'.
static const char* esc(const char* in, char* out, size_t cap)
{
    const unsigned char* p = (const unsigned char*)(in ? in : "");
    size_t o = 0;
    if (cap == 0) return out;
    while (*p)
    {
        unsigned char c = *p;
        size_t needs = 1, seq = 1;
        if (c == '"' || c == '\\') needs = 2;
        else if (c < 0x20) needs = 6;
        else if (c >= 0xC0) { seq = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2; needs = seq; }
        if (o + needs + 1 > cap) break;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; p++; }
        else if (c < 0x20)        { o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c); p++; }
        else { size_t k; for (k = 0; k < seq && *p; k++) out[o++] = (char)*p++; }
    }
    out[o] = 0;
    return out;
}

// snprintf that, if the text does not fit, leaves in its place a minimal, valid event of the same type.
static void build(char* buf, size_t cap, const char* type, const char* fmt, ...)
{
    va_list ap; int n;
    va_start(ap, fmt); n = vsnprintf(buf, cap, fmt, ap); va_end(ap);
    if (n < 0 || (size_t)n >= cap) snprintf(buf, cap, "{\"type\":\"%s\"}", type);
}

int sse_json_event(const FragRun* run, const GwEvent* ev, SseTracks* a,
                   char* buf, size_t cap, char* slot, size_t slot_cap)
{
    int  segmented = (run->Output == FRAG_OUT_HLS || run->Output == FRAG_OUT_DASH);
    const char* proto = (run->Output == FRAG_OUT_DASH) ? "dash" : "hls";
    char folder[160], name[160], msg[1024];
    esc(run->SessionId, folder, sizeof(folder));
    esc(ev->Name, name, sizeof(name));
    if (slot && slot_cap) slot[0] = 0;
    switch (ev->Kind)
    {
        case GW_EV_START:
        {
            char codec[64], ext[32];
            if (segmented)
                build(buf, cap, "start", "{\"type\":\"start\",\"protocol\":\"%s\",\"folder\":\"%s\",\"total\":%d,\"duration\":%.3f,\"segmentDuration\":%d}",
                      proto, folder, ev->Total, run->Duration, run->SegmentMs / 1000);
            else
                build(buf, cap, "start", "{\"type\":\"start\",\"codec\":\"%s\",\"ext\":\"%s\"}", esc(run->Codec, codec, sizeof(codec)), esc(run->Ext, ext, sizeof(ext)));
            return 1;
        }

        case GW_EV_TRACK_START:
            if (!segmented) return 0;
            build(buf, cap, "track-start", "{\"type\":\"track-start\",\"index\":%d,\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d,\"encoder\":\"%s\"}",
                  ev->TrackIndex, name, ev->Width, ev->Height, ev->Bandwidth, esc(ev->Message, msg, sizeof(msg)));
            return 1;

        case GW_EV_TRACK_DONE:
        {
            char item[320], prefix[96]; int n;
            if (!segmented) return 0;
            if (run->Output == FRAG_OUT_HLS)   // HLS has a playlist per rendition; DASH uses SegmentTemplate (no playlist per rep)
                build(buf, cap, "track-done", "{\"type\":\"track-done\",\"index\":%d,\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d,\"playlist\":\"%s/%s/%s.m3u8\"}",
                      ev->TrackIndex, name, ev->Width, ev->Height, ev->Bandwidth, esc(frag_public_prefix(), prefix, sizeof(prefix)), folder, name);
            else
                build(buf, cap, "track-done", "{\"type\":\"track-done\",\"index\":%d,\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d}",
                      ev->TrackIndex, name, ev->Width, ev->Height, ev->Bandwidth);
            // the track goes whole into the "done" list, or not at all (the list is never cut)
            n = snprintf(item, sizeof(item), "%s{\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d}",
                         a->n ? "," : "", name, ev->Width, ev->Height, ev->Bandwidth);
            if (n > 0 && (size_t)n < sizeof(item) && a->n + n < (int)sizeof(a->json))
            { memcpy(a->json + a->n, item, (size_t)n + 1); a->n += n; }
            return 1;
        }

        case GW_EV_DONE:
        {
            // The result is already written in the session (frag_process): here the page is only told.
            // run->Url = manifest (or file); run->DashUrl = master.mpd over the same HLS segments, with
            // the #t= anchor when the cut-file copy says to start after the hidden stretch.
            char url[600], dash[600], codec[64];
            esc(run->Url, url, sizeof(url));
            if (segmented)
                build(buf, cap, "done", "{\"type\":\"done\",\"protocol\":\"%s\",\"playlist\":\"%s\",\"dash\":\"%s\",\"folder\":\"%s\",\"duration\":%.3f,\"segmentDuration\":%d,\"elapsed\":%.1f,\"tracks\":[%s]}",
                      proto, url, esc(run->DashUrl, dash, sizeof(dash)), folder, run->Duration, run->SegmentMs / 1000, run->Elapsed, a->json);
            else
                build(buf, cap, "done", "{\"type\":\"done\",\"codec\":\"%s\",\"file\":\"%s\",\"elapsed\":%.1f}",
                      esc(run->Codec, codec, sizeof(codec)), url, run->Elapsed);
            return 1;
        }

        case GW_EV_ERROR:
            build(buf, cap, "error", "{\"type\":\"error\",\"message\":\"%s\"}", esc(ev->Message ? ev->Message : "error", msg, sizeof(msg)));
            return 1;

        case GW_EV_WARNING:
            // The preparation goes on and publishes; the screen shows the warning (e.g. audio that is not AAC, silent video).
            build(buf, cap, "warning", "{\"type\":\"warning\",\"message\":\"%s\"}", esc(ev->Message ? ev->Message : "warning", msg, sizeof(msg)));
            return 1;

        case GW_EV_CANCELLED:
            // Not "done": the output was not published. The front end must tell them apart so it does
            // not try to open a manifest that does not exist.
            build(buf, cap, "cancelled", "{\"type\":\"cancelled\",\"message\":\"%s\"}", esc(ev->Message ? ev->Message : "interrupted", msg, sizeof(msg)));
            return 1;

        case GW_EV_PROGRESS:
            // Live progress. Two modes:
            //  - PER TRACK (segment/phased): ev->Name + ev->Progress (0..1) -> {name,percent}.
            //  - GLOBAL (per frame): ev->Pts (us) / duration -> {percent} (no name).
            if (segmented)
            {
                int pct;
                if (ev->Name && ev->Name[0])  pct = (int)(ev->Progress * 100.0 + 0.5);
                else if (run->Duration > 0.0) pct = (int)((double)ev->Pts / 1000000.0 / run->Duration * 100.0 + 0.5);
                else                          pct = -1;
                if (pct < 0) return 0;
                if (pct > 100) pct = 100;
                if (ev->Name && ev->Name[0])
                {
                    build(buf, cap, "progress", "{\"type\":\"progress\",\"name\":\"%s\",\"percent\":%d}", name, pct);
                    if (slot && slot_cap) snprintf(slot, slot_cap, "progress:%s", ev->Name);   // internal key, does not go into the JSON
                }
                else
                {
                    build(buf, cap, "progress", "{\"type\":\"progress\",\"percent\":%d}", pct);
                    if (slot && slot_cap) snprintf(slot, slot_cap, "progress");
                }
                return 2;   // REPLACES: only the last of each track is retained
            }
            return 0;

        case GW_EV_MEM: default: return 0;   // memory: not used by the front end
    }
}
