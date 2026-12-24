//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  sink_dash: saida DASH-WebM. Uma WebM SEGMENTADA por rendition de video (VP9/AV1),
//  com o audio Opus distribuido (muxado) em cada rendition (codecs="<v>,opus"), e um
//  manifest-<codec>.mpd (SegmentTemplate). O WebM se auto-segmenta por keyframe/seg_ms, entao
//  Cut() e no-op. Alocacoes via memory_pool.
//
//  MANIFESTO: lista o inicio e a duracao REAIS de cada chunk (SegmentTimeline). Declarar
//  "chunks de seg_ms" mandava o player pedir arquivos que nao existem: o corte cai no quadro-
//  chave que o encoder escolheu (medido: ~3,2 s pedindo 2 s, e contagens diferentes por
//  resolucao -- 73/72/69/44 chunks). Resolucoes com os mesmos cortes compartilham uma lista;
//  senao, cada uma leva a sua.
//
//  AUDIO: AAC em faixas fMP4 separadas (aud_fmp4), ate duas -- a principal e a baixa da escada de
//  audio (gw_audio.h, item 2.2.3) --, como Representations do mesmo AdaptationSet. O ramo Opus
//  (muxado no WebM) nao tem quem o peca hoje.

#include "media_sink.h"
#include "aud_fmp4.h"
#include "dash_manifest.h"
#include "mux_webm.h"
#include <stdio.h>

#define DASH_MAXR 10   // a escada tem ate 9 pistas (FRAG_MAX_TRACKS)

typedef struct
{
    char     base[1024];
    int      seg_ms, is_av1, vcount;
    WebmMux* wm[DASH_MAXR];
    int      rw[DASH_MAXR], rh[DASH_MAXR], rbw[DASH_MAXR], rfps[DASH_MAXR];
    char     rname[DASH_MAXR][32];
    int      has_audio, arate, ach, ohl; uint8_t ohead[19];
    int      track_kind[DASH_MAXR + 2], track_sub[DASH_MAXR + 2];
    int64_t  last_ms;
    AudFmp4* aud[2]; int naud;                         // audio AAC em faixas fMP4 proprias (ate duas, gw_audio.h)
    MpdSeg*  tl[DASH_MAXR]; int tl_n[DASH_MAXR];       // cortes reais de cada resolucao (ms)
    const GwFeedback* fb;
}
SinkDash;

static int write_mpd(SinkDash* s)
{
    DashManifestTrack tracks[DASH_MAXR];
    for (int i = 0; i < s->vcount; i++)
    {
        tracks[i].Id = s->rname[i]; tracks[i].Width = s->rw[i]; tracks[i].Height = s->rh[i];
        tracks[i].Bandwidth = s->rbw[i]; tracks[i].Timeline = s->tl[i]; tracks[i].Count = s->tl_n[i];
    }
    return dash_manifest_write(s->base, s->is_av1, s->has_audio, s->last_ms,
                               tracks, s->vcount, s->aud, s->naud);
}

static int sdash_start(MediaSink* k, const MediaTrackOut* tracks, int count)
{
    SinkDash* s = (SinkDash*)k->Ctx;
    for (int i = 0; i < count && i < DASH_MAXR + 2; i++)
    {
        s->track_kind[i] = -1;
        if (tracks[i].Type == MSTREAM_VIDEO && s->vcount < DASH_MAXR)
        {
            int v = s->vcount;
            s->rw[v] = tracks[i].Width; s->rh[v] = tracks[i].Height; s->rbw[v] = tracks[i].Bandwidth;
            s->rfps[v] = (int)(tracks[i].Fps + 0.5); if (s->rfps[v] <= 0) s->rfps[v] = 30;
            // nome dos ARQUIVOS e id da Representation: com o codec na frente (ver mpd_util.h)
            snprintf(s->rname[v], sizeof(s->rname[v]), "%s-%s", mpd_webm_tag(tracks[i].Codec == MEDIA_CODEC_AV1), tracks[i].Name ? tracks[i].Name : "v");
            s->is_av1 = (tracks[i].Codec == MEDIA_CODEC_AV1);
            s->track_kind[i] = 0; s->track_sub[i] = v; s->vcount++;
        }
        else if (tracks[i].Type == MSTREAM_AUDIO && !s->has_audio && tracks[i].Codec == MEDIA_CODEC_OPUS)
        {
            s->has_audio = 1; s->arate = tracks[i].SampleRate > 0 ? tracks[i].SampleRate : 48000; s->ach = tracks[i].Channels > 0 ? tracks[i].Channels : 2;
            s->ohl = webm_build_opus_head(s->ach, s->arate, s->ohead);
            s->track_kind[i] = 1;
        }
        else if (tracks[i].Type == MSTREAM_AUDIO && s->naud < 2 && !s->has_audio && tracks[i].Codec == MEDIA_CODEC_AAC)
        {
            // prefixo proprio ("dash-audio", "dash-audio-he"): "audio-N.m4s" e do HLS, que pode morar na mesma pasta
            char pre[48]; snprintf(pre, sizeof(pre), "dash-%s", tracks[i].Name ? tracks[i].Name : "audio");
            AudFmp4* a = aud_fmp4_open(s->base, pre, tracks[i].Extra, tracks[i].ExtraLen, tracks[i].SampleRate, tracks[i].Channels, s->seg_ms);
            if (a) { s->aud[s->naud] = a; s->track_kind[i] = 2; s->track_sub[i] = s->naud; s->naud++; }
        }
    }

    const char* vc = s->is_av1 ? "V_AV1" : "V_VP9";   // Matroska CodecID (nao "av01", que e o fourcc do ISO-BMFF/DASH)
    for (int v = 0; v < s->vcount; v++)
        s->wm[v] = webm_open_segmented(s->base, s->rname[v], vc, s->rw[v], s->rh[v], s->rfps[v], s->seg_ms,
                                       s->has_audio, s->arate, s->ach, s->has_audio ? s->ohead : 0, s->ohl);
    return s->vcount > 0 ? 0 : -1;
}

static int sdash_write(MediaSink* k, int track, const GwPacket* pkt)
{
    SinkDash* s = (SinkDash*)k->Ctx;
    if (!pkt || pkt->Size <= 0 || track < 0 || track >= DASH_MAXR + 2) return 0;
    int64_t ms = mt_to_ms(pkt->Pts);
    if (ms > s->last_ms) s->last_ms = ms;

    if (s->track_kind[track] == 0)
    {
        int v = s->track_sub[track];
        if (s->wm[v]) webm_write_video(s->wm[v], ms, pkt->KeyFrame, pkt->Data, pkt->Size);
    }
    else if (s->track_kind[track] == 1 && s->has_audio)
    {
        for (int v = 0; v < s->vcount; v++) if (s->wm[v]) webm_write_audio(s->wm[v], ms, pkt->Data, pkt->Size);
    }
    else if (s->track_kind[track] == 2) aud_fmp4_write(s->aud[s->track_sub[track]], pkt);
    return 0;
}

static int sdash_cut(MediaSink* k, mtime_us at) { (void)k; (void)at; return 0; }   // WebM auto-segmenta

static int sdash_close(MediaSink* k)
{
    int rc = 0;
    if (!k) return -1;
    SinkDash* s = (SinkDash*)k->Ctx;
    if (s)
    {
        int falhou = 0;
        // Tempos reais dos chunks ANTES de fechar os muxers (o ponteiro vale ate o webm_close).
        for (int v = 0; v < s->vcount; v++)
        {
            const int64_t* t = 0; int n = s->wm[v] ? webm_chunk_times(s->wm[v], &t) : 0, cap = 0;
            int ultimo = s->rfps[v] > 0 ? 1000 / s->rfps[v] : 33;
            for (int i = 0; i < n; i++)
                mpd_seg_add(&s->tl[v], &s->tl_n[v], &cap, t[i], (i + 1 < n) ? t[i + 1] - t[i] : (s->last_ms + ultimo - t[i]));
            if (s->wm[v] && webm_close(s->wm[v]) != 0) falhou = 1;
        }
        for (int i = 0; i < s->naud; i++) { aud_fmp4_finish(s->aud[i]); if (aud_fmp4_falhou(s->aud[i])) falhou = 1; }
        if (!k->Aborted)
        {
            if (!falhou && !write_mpd(s)) falhou = 1;
            if (!falhou)
            {
                GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_DONE; e.Playlist = mpd_webm_manifest(s->is_av1); gw_emit(s->fb, &e);
                gw_emit_mem(s->fb);
            }
            else
            {
                // Nada e publicado: sem manifesto, a saida pela metade nao se apresenta como pronta (RELEASE.html, 2.1.4).
                char path[1200]; snprintf(path, sizeof(path), "%s/%s", s->base, mpd_webm_manifest(s->is_av1)); remove(path);
                gw_error(s->fb, "sink_dash: falha ao gravar a saida (disco cheio ou erro de escrita); o manifesto nao foi publicado.");
                k->Failed = 1; rc = -1;
            }
        }
        for (int i = 0; i < s->naud; i++) aud_fmp4_close(s->aud[i]);
        for (int v = 0; v < s->vcount; v++) GW_FREE(s->tl[v]);
        GW_FREE(s);
    }
    GW_FREE(k);
    return rc;
}

MediaSink* sink_dash_open(const MediaProfile* profile, const char* base_dir, const GwFeedback* fb)
{
    SinkDash* s = (SinkDash*)GW_CALLOC(1, sizeof(SinkDash));
    if (!s) return 0;
    s->fb = fb; s->seg_ms = (profile && profile->SegmentMs > 0) ? profile->SegmentMs : 2000;
    snprintf(s->base, sizeof(s->base), "%s", base_dir ? base_dir : ".");

    MediaSink* k = (MediaSink*)GW_CALLOC(1, sizeof(MediaSink));
    if (!k) { GW_FREE(s); return 0; }
    k->Ctx = s; k->Start = sdash_start; k->Write = sdash_write; k->Cut = sdash_cut; k->Close = sdash_close;
    return k;
}
