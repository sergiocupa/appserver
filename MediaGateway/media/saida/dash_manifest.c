//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
#include "dash_manifest.h"

void dash_manifest_remove(const char* dir, int av1)
{
    char path[1200];
    snprintf(path, sizeof(path), "%s/%s", dir, mpd_webm_manifest(av1));
    remove(path);
}

int dash_manifest_write(const char* dir, int av1, int opus, int64_t duration_ms,
                        const DashManifestTrack* tracks, int count,
                        AudFmp4* const* audio, int audio_count)
{
    char path[1200], codecs[64];
    FILE* f = 0;
    if (!dir || !tracks || count <= 0) return 0;
    snprintf(path, sizeof(path), "%s/%s", dir, mpd_webm_manifest(av1));
    if (fopen_s(&f, path, "wb") != 0 || !f) { dash_manifest_remove(dir, av1); return 0; }
    snprintf(codecs, sizeof(codecs), "%s%s", av1 ? "av01.0.08M.08" : "vp9", opus ? ",opus" : "");
    int aligned = 1;
    for (int i = 0; i < count; i++)
    {
        const DashManifestTrack* t = &tracks[i];
        if (t->Count > 0)
        {
            int64_t end = t->Timeline[t->Count - 1].t + t->Timeline[t->Count - 1].d;
            if (end > duration_ms) duration_ms = end;
        }
        if (i && !mpd_seg_iguais(tracks[0].Timeline, tracks[0].Count, t->Timeline, t->Count)) aligned = 0;
    }
    for (int i = 0; i < audio_count; i++)
    {
        int64_t end = (int64_t)(aud_fmp4_duration(audio[i]) * 1000.0);
        if (end > duration_ms) duration_ms = end;
    }
    static const char TPL[] = "<SegmentTemplate timescale=\"1000\" startNumber=\"1\" "
                              "initialization=\"init-$RepresentationID$.webm\" media=\"chunk-$RepresentationID$-$Number$.webm\">\n";
    gw_fprintf(f,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"static\" "
        "mediaPresentationDuration=\"PT%.3fS\" minBufferTime=\"PT2S\" "
        "profiles=\"urn:mpeg:dash:profile:isoff-live:2011\">\n"
        "  <Period>\n"
        "    <AdaptationSet contentType=\"video\" mimeType=\"video/webm\" codecs=\"%s\" segmentAlignment=\"%s\" startWithSAP=\"1\">\n",
        duration_ms / 1000.0, codecs, aligned ? "true" : "false");
    if (aligned)
    {
        gw_fprintf(f, "      %s", TPL);
        mpd_timeline(f, tracks[0].Timeline, tracks[0].Count, "        ");
        gw_fprintf(f, "      </SegmentTemplate>\n");
        for (int i = 0; i < count; i++)
            gw_fprintf(f, "      <Representation id=\"%s\" bandwidth=\"%d\" width=\"%d\" height=\"%d\"/>\n",
                       tracks[i].Id, mpd_pico_chunks(dir, tracks[i].Id, tracks[i].Timeline, tracks[i].Count, tracks[i].Bandwidth),
                       tracks[i].Width, tracks[i].Height);
    }
    else
    {
        for (int i = 0; i < count; i++)
        {
            gw_fprintf(f, "      <Representation id=\"%s\" bandwidth=\"%d\" width=\"%d\" height=\"%d\">\n        %s",
                       tracks[i].Id, mpd_pico_chunks(dir, tracks[i].Id, tracks[i].Timeline, tracks[i].Count, tracks[i].Bandwidth),
                       tracks[i].Width, tracks[i].Height, TPL);
            mpd_timeline(f, tracks[i].Timeline, tracks[i].Count, "          ");
            gw_fprintf(f, "        </SegmentTemplate>\n      </Representation>\n");
        }
    }
    gw_fprintf(f, "    </AdaptationSet>\n");
    aud_fmp4_mpd(audio, audio_count, f);
    gw_fprintf(f, "  </Period>\n</MPD>\n");
    int ok = gw_fclose(f) == 0;
    if (!ok) dash_manifest_remove(dir, av1);
    return ok;
}
