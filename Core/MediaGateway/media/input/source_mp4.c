//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  source_mp4: fonte PULL de arquivo. Demux de video (H.264/H.265 Annex-B) pela leitura de
//  MP4 do proprio gateway (Core/MediaGateway/mp4) + audio AAC (passthrough) via audio_aac,
//  intercalados por pts (us). Alocacoes proprias via memory_pool (GW_*).
//
//  Camada: MediaGateway (entrada). Ficava no MediaFragmenter e era chamada daqui pelo
//  source_file.c -- era onde a dependencia circular entre as duas bibliotecas fechava.

#include "media_source.h"
#include "memory_pool.h"   // memop_* (evita declaracao implicita -> ponteiro truncado em x64)
#include "Mp4Demux.h"
#include "audio_aac.h"
#include "mp4_timing.h"
#include <stdio.h>
#include <stdlib.h>   // memop_free_raw() dos buffers da leitura de MP4 e do mp4_timing

typedef struct
{
    // video
    FILE*           fp;
    FrameIndexList* fl;
    VideoMetadata*  meta;
    int             vcodec;          // MEDIA_CODEC_H264/H265
    int64_t*        vpts; uint32_t vpts_n;   // (reserva) tempo de decodificacao por frame, em ms
    int64_t*        tpts; int64_t* tdts; uint32_t t_n;   // apresentacao e decodificacao por frame, em us
    uint64_t        vi;              // proximo indice de video
    MediaBuffer     vbuf;            // annexb do frame corrente (MediaBuffer da leitura de MP4)
    int             v_pending, v_key; mtime_us v_pts, v_dts, v_dur;

    // audio (AAC passthrough)
    void*      actx; AacRawInfo ainfo; int has_audio;
    uint8_t*   abuf; int abuf_cap, a_size, a_pending; mtime_us a_pts, a_dur;

    int    vw, vh; double fps, duration;
    int    stream_count;
    // Lista de edicao (mp4_edit_offsets): apresentacao = tempo de midia + deslocamento. O video
    // sai com o tempo ja deslocado -- quadro com tempo negativo e pre-rolo: precisa passar pelo
    // decoder, mas nao e apresentado (o gateway o descarta). O audio anterior a zero nem sai.
    mtime_us v_off, a_off;
    mtime_us a_min;   // o audio sai a partir daqui: o menor entre zero e o primeiro tempo do video
    mtime_us v_preroll;   // quanto do comeco do video a lista de edicao esconde (0 = nada)
    int      v_preroll_n; // quantos quadros estao nesse trecho
    // Falha ao ler uma amostra (arquivo cortado ou trocado depois de aberto, disco que caiu):
    // a leitura passa a devolver erro. Antes o quadro saia vazio e o fim era dado como normal.
    int      v_err, a_err;
}
SrcMp4;

// Detecta keyframe (IDR/IRAP) varrendo os start codes do Annex-B.
static int annexb_is_key(const uint8_t* d, int n, int codec)
{
    int i = 0;
    while (i + 4 <= n)
    {
        if (d[i] == 0 && d[i+1] == 0)
        {
            int sc = (d[i+2] == 1) ? 3 : ((i+3 < n && d[i+2] == 0 && d[i+3] == 1) ? 4 : 0);
            if (sc)
            {
                int h = i + sc;
                if (h < n)
                {
                    int b0 = d[h];
                    if (codec == 265) { int t = (b0 >> 1) & 0x3F; if (t >= 16 && t <= 21) return 1; }
                    else              { int t = b0 & 0x1F;       if (t == 5) return 1; }
                }
                i = h; continue;
            }
        }
        i++;
    }
    return 0;
}

// Garante 1 pacote de video pendente (lookahead de profundidade 1).
static void ensure_video(SrcMp4* s)
{
    if (s->v_pending || !s->fp || s->vi >= s->fl->Count) return;
    s->vbuf.Size = 0;
    if (h26x_put_single_frame(s->fp, s->fl->Frames[s->vi], s->meta, &s->vbuf) != 0) { s->v_err = 1; return; }
    double fps = s->fps > 0 ? s->fps : 30;
    if (s->tpts && s->vi < s->t_n)
    {
        // Os dois tempos de verdade: com quadros B a apresentacao nao segue a ordem do arquivo.
        // Quem recodifica usa so o pts (o gateway ordena); quem copia grava os dois.
        mtime_us frame_dur = (mtime_us)(1000000.0 / fps + 0.5);
        mtime_us next_pts = (s->vi + 1 < s->t_n) ? (mtime_us)s->tdts[s->vi + 1] : (mtime_us)s->tdts[s->vi] + frame_dur;
        s->v_pts = (mtime_us)s->tpts[s->vi]; s->v_dts = (mtime_us)s->tdts[s->vi];
        s->v_dur = next_pts - s->v_dts > 0 ? next_pts - s->v_dts : frame_dur;
        s->v_key = annexb_is_key(s->vbuf.Data, s->vbuf.Size, s->vcodec);
        s->v_pending = 1; s->vi++;
        return;
    }
    int64_t ms   = (s->vpts && s->vi < s->vpts_n)     ? s->vpts[s->vi]     : (int64_t)(s->vi * 1000.0 / fps + 0.5);
    int64_t next = (s->vpts && s->vi + 1 < s->vpts_n) ? s->vpts[s->vi + 1] : ms + (int64_t)(1000.0 / fps + 0.5);
    s->v_pts = mt_from_ms(ms) + s->v_off;
    // Os tempos por quadro estao em ms truncados e o deslocamento em us: o quadro que cai
    // exatamente no zero da apresentacao saia com -0,667 ms e era descartado como pre-rolo
    // (medido: a saida perdia o primeiro quadro). Menos de 1 ms negativo e arredondamento.
    if (s->v_pts < 0 && s->v_pts > -1000) s->v_pts = 0;
    s->v_dts = s->v_pts;
    s->v_dur = mt_from_ms(next - ms > 0 ? next - ms : (int64_t)(1000.0 / fps + 0.5));
    s->v_key = annexb_is_key(s->vbuf.Data, s->vbuf.Size, s->vcodec);
    s->v_pending = 1; s->vi++;
}

// Garante 1 pacote de audio pendente (copia para buffer proprio: aac_read_raw reusa o seu).
static void ensure_audio(SrcMp4* s)
{
    if (s->a_pending || !s->has_audio) return;
    const uint8_t* d; int sz, dur; int64_t dts;
    for (;;)
    {
        int r = aac_read_raw(s->actx, &d, &sz, &dts, &dur);
        if (r < 0) { s->a_err = 1; s->has_audio = 0; return; }   // amostra que nao se le: erro
        if (r != 1) { s->has_audio = 0; return; }   // fim do audio -> segue so video
        // O audio sai a partir de onde o VIDEO sai: com pre-rolo de video (tempo negativo) vem
        // junto o audio desse trecho, tambem com tempo negativo. Quem recodifica descarta os
        // dois abaixo de zero; quem copia sem recodificar (bypass) precisa dos dois. Pacote AAC
        // nao se corta ao meio, e os seguintes mantem o tempo EXATO.
        if (mt_from_scale(dts, (int)s->ainfo.timescale) + s->a_off >= s->a_min) break;
    }
    if (sz > s->abuf_cap)
    {
        uint8_t* nb = (uint8_t*)GW_REALLOC(s->abuf, sz);
        if (!nb) { s->a_err = 1; s->has_audio = 0; return; }
        s->abuf = nb; s->abuf_cap = sz;
    }
    GW_COPY(s->abuf, d, sz);
    s->a_size = sz;
    s->a_pts  = mt_from_scale(dts, (int)s->ainfo.timescale) + s->a_off;
    s->a_dur  = mt_from_scale(dur, (int)s->ainfo.timescale);
    s->a_pending = 1;
}

static int src_info(MediaSource* src, MediaStreamInfo* out, int max, int* count)
{
    SrcMp4* s = (SrcMp4*)src->Ctx;
    int n = 0;
    if (max > n)
    {
        MediaStreamInfo* v = &out[n++]; GW_ZERO(v, sizeof(*v));
        v->Type = MSTREAM_VIDEO; v->Codec = s->vcodec == 265 ? MEDIA_CODEC_H265 : MEDIA_CODEC_H264;
        v->Width = s->vw; v->Height = s->vh; v->Fps = s->fps;
        v->PrerollUs = s->v_preroll; v->PrerollFrames = s->v_preroll_n;
    }
    if (s->has_audio && max > n)
    {
        MediaStreamInfo* a = &out[n++]; GW_ZERO(a, sizeof(*a));
        a->Type = MSTREAM_AUDIO; a->Codec = MEDIA_CODEC_AAC;
        a->SampleRate = s->ainfo.rate; a->Channels = s->ainfo.channels;
        a->Extra = s->ainfo.asc; a->ExtraLen = s->ainfo.asc_len;
    }
    if (count) *count = n;
    return n;
}

static int src_read(MediaSource* src, GwPacket* pkt)
{
    SrcMp4* s = (SrcMp4*)src->Ctx;
    ensure_video(s); ensure_audio(s);
    if (s->v_err || s->a_err) return -1;

    int take_audio;
    if (s->v_pending && s->a_pending) take_audio = (s->a_pts < s->v_dts);   // ordem de DECODIFICACAO; empate = video
    else if (s->a_pending)            take_audio = 1;
    else if (s->v_pending)            take_audio = 0;
    else                              return 0;   // EOF

    GW_ZERO(pkt, sizeof(*pkt));
    if (take_audio)
    {
        pkt->Stream = 1; pkt->Data = s->abuf; pkt->Size = s->a_size;
        pkt->Pts = pkt->Dts = s->a_pts; pkt->Dur = s->a_dur; pkt->KeyFrame = 1;   // AAC: todo frame e sync
        s->a_pending = 0;
    }
    else
    {
        pkt->Stream = 0; pkt->Data = s->vbuf.Data; pkt->Size = s->vbuf.Size;
        pkt->Pts = s->v_pts; pkt->Dts = s->v_dts; pkt->Dur = s->v_dur; pkt->KeyFrame = s->v_key;
        s->v_pending = 0;
    }
    return 1;
}

static int src_seek(MediaSource* src, mtime_us target)
{
    SrcMp4* s = (SrcMp4*)src->Ctx;
    double fps = s->fps > 0 ? s->fps : 30;
    if (!s->fl->Count) return -1;
    #define SEEK_TIME(i) (s->tdts ? (mtime_us)s->tdts[i] : (s->vpts && (i) < s->vpts_n) ? mt_from_ms(s->vpts[i]) + s->v_off \
                                                         : (mtime_us)((double)(i) * 1000000.0 / fps) + s->v_off)
    uint64_t i = 0, n = s->tdts ? s->t_n : (uint64_t)s->fl->Count;
    while (i + 1 < n && SEEK_TIME(i + 1) <= target) i++;
    for (;; i--)
    {
        // a apresentacao do quadro-chave tambem tem de ser ate o alvo (com quadros B ela vem depois)
        s->vbuf.Size = 0;
        if (h26x_put_single_frame(s->fp, s->fl->Frames[i], s->meta, &s->vbuf) != 0) return -1;
        if (i == 0 || (annexb_is_key(s->vbuf.Data, s->vbuf.Size, s->vcodec) && (!s->tpts || (mtime_us)s->tpts[i] <= target))) break;
    }
    s->vi = i; s->v_pending = 0; s->a_pending = 0;
    if (i > 0) s->a_min = SEEK_TIME(i);
    #undef SEEK_TIME
    return 0;
}

static int src_islive(MediaSource* src) { (void)src; return 0; }

// Libera o contexto (usado tambem no caminho de erro do open).
static void src_close_inner(SrcMp4* s)
{
    if (!s) return;
    if (s->actx) aac_close(s->actx);
    if (s->vbuf.Data) GW_FREE(s->vbuf.Data);    // o mbuffer da leitura de MP4 aloca via memop (nao free() do CRT)
    if (s->fl) mframe_list_release(&s->fl);
    if (s->fp) fclose(s->fp);
    if (s->vpts) memop_free_raw(s->vpts);                  // buffer do mp4_timing (lib legada)
    if (s->tpts) memop_free_raw(s->tpts);
    if (s->tdts) memop_free_raw(s->tdts);
    GW_FREE(s->abuf);
    GW_FREE(s);
}

static void src_close(MediaSource* src)
{
    if (!src) return;
    src_close_inner((SrcMp4*)src->Ctx);
    GW_FREE(src);
}

MediaSource* source_mp4_open(const char* path)
{
    // Arquivo cortado ou com tabela de amostras incoerente nao abre: e melhor recusar aqui do
    // que entregar a metade dos quadros como se fosse o video inteiro (RELEASE.html, 2.1.1).
    if (!mp4_samples_in_file(path)) return 0;

    FrameIndexList* fl = mp4builder_get_frames(path);
    if (!fl || fl->Count == 0) { if (fl) mframe_list_release(&fl); return 0; }

    SrcMp4* s = (SrcMp4*)GW_CALLOC(1, sizeof(SrcMp4));
    if (!s) { mframe_list_release(&fl); return 0; }
    s->fl = fl; s->meta = &fl->Metadata; s->vcodec = fl->Metadata.Codec;
    s->vw = fl->Metadata.Width; s->vh = fl->Metadata.Height;
    s->fps = fl->Metadata.Fps > 0.0 ? fl->Metadata.Fps : 30.0;

    mp4_video_pts_ms(path, &s->vpts, &s->vpts_n);
    { int64_t vo = 0, ao = 0; mp4_edit_offsets(path, &vo, &ao); s->v_off = (mtime_us)vo; s->a_off = (mtime_us)ao; }
    if (mp4_video_times_us(path, &s->tpts, &s->tdts, &s->t_n) != 0 || s->t_n != (uint32_t)fl->Count)
    {
        // tabela de tempos que nao bate com a lista de quadros: fica o caminho antigo (so decodificacao)
        if (s->tpts) memop_free_raw(s->tpts);
        if (s->tdts) memop_free_raw(s->tdts);
        s->tpts = 0; s->tdts = 0; s->t_n = 0;
    }
    s->a_min = s->tdts ? (mtime_us)s->tdts[0] : s->v_off;
    if (s->a_min > 0) s->a_min = 0;
    // Pre-rolo: quadro APRESENTADO antes de zero. Num arquivo comum com quadros B so a
    // decodificacao comeca antes de zero (um quadro), a apresentacao nao -- ai fica 0. Menos de
    // 1 ms negativo e arredondamento da escala de tempo, nao pre-rolo.
    {
        mtime_us smallest = 0;
        if (s->tpts) { for (uint32_t i = 0; i < s->t_n; i++) if ((mtime_us)s->tpts[i] < smallest) smallest = (mtime_us)s->tpts[i]; }
        else smallest = s->v_off;
        s->v_preroll = smallest < -1000 ? -smallest : 0;
        if (s->v_preroll > 0 && s->tpts)
            for (uint32_t i = 0; i < s->t_n; i++) if ((mtime_us)s->tpts[i] < -1000) s->v_preroll_n++;
    }
    mp4_video_info(path, &s->vw, &s->vh, 0, 0, &s->duration);
    mbuffer_init(&s->vbuf);
    if (fopen_s(&s->fp, path, "rb") != 0 || !s->fp)
    {
        if (s->vpts) memop_free_raw(s->vpts);
        if (s->tpts) memop_free_raw(s->tpts);
        if (s->tdts) memop_free_raw(s->tdts);
        mframe_list_release(&fl); GW_FREE(s); return 0;
    }

    // audio (opcional): sem AAC na fonte -> segue video-only
    if (aac_open_raw(path, &s->ainfo, &s->actx) == 0 && s->actx) s->has_audio = 1;

    MediaSource* src = (MediaSource*)GW_CALLOC(1, sizeof(MediaSource));
    if (!src) { src_close_inner(s); return 0; }
    src->Ctx = s;
    src->Info = src_info; src->Read = src_read; src->IsLive = src_islive; src->Close = src_close; src->Seek = src_seek;
    return src;
}

// Sniffer: cru vs codificado + codec, por 1 buffer de entrada.
MediaCodec gw_sniff_stream(const uint8_t* d, int n, int* is_raw)
{
    if (is_raw) *is_raw = 0;
    if (!d || n < 5) { if (is_raw) *is_raw = 1; return MEDIA_CODEC_NONE; }

    int found = -1;                                   // procura start code Annex-B nos 1os bytes
    for (int i = 0; i + 3 <= n && i < 64; i++)
        if (d[i] == 0 && d[i+1] == 0 && (d[i+2] == 1 || (i+3 < n && d[i+2] == 0 && d[i+3] == 1)))
        { found = i + (d[i+2] == 1 ? 3 : 4); break; }

    if (found >= 0 && found < n)
    {
        int b0 = d[found];
        int t265 = (b0 >> 1) & 0x3F;
        if (t265 == 32 || t265 == 33 || t265 == 34 || (t265 >= 16 && t265 <= 21)) return MEDIA_CODEC_H265;
        int t264 = b0 & 0x1F;
        if (t264 == 7 || t264 == 8 || t264 == 5 || t264 == 1) return MEDIA_CODEC_H264;
        return MEDIA_CODEC_H264;                       // start code presente, tipo ambiguo -> assume H.264
    }
    if (n >= 2 && d[0] == 0xFF && d[1] == 0xD8) return MEDIA_CODEC_NONE;   // MJPEG (sem decoder na matriz)
    if (is_raw) *is_raw = 1;
    return MEDIA_CODEC_NONE;                            // frames crus
}

// source_camera_open vive em Core/MediaGateway/media/input/source_camera.c (MSMF + V4L2). Nao
// depende do demux MP4, entao nao ha motivo para estar nesta camada.
