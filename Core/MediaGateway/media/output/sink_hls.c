//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  sink_hls: saida HLS multi-resolucao (fMP4). Cada pista de video vira uma rendition
//  (init-<name>.mp4 + <name>-N.m4s + <name>.m3u8); o audio AAC vem em ate DUAS faixas
//  (init-<faixa>.mp4 + <faixa>-N.m4s + <faixa>.m3u8: "audio" e "audio-he"), cada uma num grupo
//  AUDIO do master, e cada pista de video leva o grupo da sua (MediaTrackOut.AudioTrack; ver
//  gw_audio.h, item 2.2.3). Cut() fecha o segmento corrente em todas as pistas.
//  Video H.264 (avc1) ou H.265 (hvc1). Alocacoes via memory_pool.
//
//  CMAF: os mesmos segmentos fMP4 servem DASH. No Close sai tambem um master.mpd
//  (SegmentTimeline com o tempo e a duracao EXATOS de cada segmento, lidos do que foi
//  gravado): uma preparacao so atende os dois protocolos, com o audio AAC original numa
//  faixa separada e a mesma sincronia do HLS.

#include "media_sink.h"
#include "mux_mp4.h"
#include "h26x_util.h"
#include "mpd_util.h"
#include "aac_silence.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HLS_MAX_V 10   // a escada tem ate 9 pistas (FRAG_MAX_TRACKS)
#define HLS_MAX_A 2    // faixas de audio (gw_audio.h)

// ms = apresentacao (o corte e o master.mpd usam ms); t90/d90 = apresentacao e decodificacao na escala
// da faixa gravada (90000, pendencia 3.4): em ms, 29,97 qps virava 33/34 ms alternados e um quadro de
// 41,708 ms (23,976 qps), 41 ou 42 -- a soma escorregava do tempo da fonte.
#define HLS_TIMESCALE_V 90000
typedef struct { uint8_t* data; int size; int64_t ms; int64_t dts; int64_t t90, d90; int key; } VSample;
typedef struct { uint8_t* data; int size; int dur_units; int64_t dts_units; } ASample;

typedef struct
{
    char name[32]; int w, h, bw, fps;
    int hevc;                            // 1 = H.265: init hvc1+hvcC e CODECS "hvc1..."
    int avc3;                            // 1 = parametros dentro das amostras: init avc3 (H.264) ou hev1 (H.265), e o CODECS igual
    H26xToLen conv; int init_written, seg_index;
    VSample* seg; int seg_n, seg_cap; int64_t seg_start_ms;
    int cut_count;                           // > 0: as primeiras 'corte' amostras sao um segmento fechado, a gravar
    double longest_s;                      // maior segmento gravado (para o TARGETDURATION)
    double fps_real;                     // taxa da pista (FRAME-RATE no master)
    double peak_bps, bits, dur_s;        // medidos nos segmentos gravados: o master declara isto, nao o pedido
    int   atrack;                        // faixa de audio que acompanha esta pista (indice em a[]; ver MediaTrackOut.AudioTrack)
    FILE* pl;
}
VTrack;

typedef struct
{
    int have, rate, ch, asc_len, aot; uint8_t asc[64];
    char name[32], group[40];            // prefixo dos arquivos e GROUP-ID do master ("aud-" + name: cabe sem cortar)
    int seg_index;
    ASample* seg; int seg_n, seg_cap; int64_t seg_base_units, seg_dur_units;
    int begun;                         // ja chegou o primeiro pacote (o silencio inicial e decidido nele)
    int cut_count;                           // (so o fim usa: flush_a zera)
    // O corte do audio e pelo TEMPO do quadro-chave (pendencia 3.2, 16/11): fecha na primeira amostra
    // que comeca nele ou depois. Antes fechava com o que ja tinha chegado quando o Cut veio -- e com o
    // encoder assincrono (NVENC) o video sai atrasado e mais audio ja entrou, entao a fronteira mudava
    // de uma execucao para outra. Se o audio ainda nao passou do tempo do corte quando o video grava,
    // o corte fica pendente ('liberado') e fecha quando a primeira amostra depois dele chega.
    int     has_cut_t, released;
    int64_t cut_t;                     // tempo do corte, na escala da faixa (rate)
    double longest_s;
    double peak_bps, bits, dur_s;        // medidos nos segmentos gravados
    MpdSeg* at; int at_n, at_cap;        // segmentos gravados, em amostras (escala = rate), para o master.mpd
    int64_t bytes;                       // bytes de audio: bitrate medio no master.mpd
    FILE* pl;
}
ATrack;

typedef struct
{
    char  base[1024];
    int   frag_ms;
    int   min_ms;                      // um segmento so e gravado quando o SEGUINTE ja tem isto (ver shls_cut)
    int   td;                          // TARGETDURATION declarado no cabecalho das playlists
    double start_s;                   // > 0: a apresentacao comeca aqui (copia de arquivo cortado)
    MpdSeg* vt; int vt_n, vt_cap;        // segmentos de video (iguais em todas as resolucoes), em ms
    VTrack v[HLS_MAX_V]; int vcount;
    ATrack a[HLS_MAX_A]; int acount;
    int   track_kind[HLS_MAX_V + HLS_MAX_A];   // 0=video,1=audio,-1
    int   track_sub[HLS_MAX_V + HLS_MAX_A];    // indice em v[] (video) ou em a[] (audio)
    const GwFeedback* fb;
    MediaSink* k;                      // para marcar Failed
    int   journal, noted;              // MediaProfile.Journal; segments in the provisional manifests
    int   failed;                      // uma gravacao falhou: nada mais e gravado nem publicado
}
SinkHls;

// Uma gravacao falhou (disco cheio, erro de E/S): avisa uma vez, para de gravar e o fechamento
// nao publica nada (RELEASE.html, item 2.1.4). Antes o segmento saia cortado e o manifesto era
// gravado como se estivesse tudo certo.
static void fail(SinkHls* s, const char* o_que)
{
    if (s->failed) return;
    s->failed = 1; if (s->k) s->k->Failed = 1;
    char m[220]; snprintf(m, sizeof(m), "sink_hls: failed to write %s (disk full or write error); the output was not published.", o_que);
    gw_error(s->fb, m);
}

// Texto do codec de video para os manifestos (RFC 6381), montado do que foi de fato gravado.
// H.264: perfil, compatibilidade e nivel do avcC -- cada resolucao declara o proprio nivel.
// Antes saia "avc1.640028" (High, nivel 4.0) para todas: um 4K era anunciado como nivel 4.0 e
// uma fonte Main/Baseline copiada sem recodificar, como High.
// H.265: montado do hvcC (ISO 14496-15 anexo E) -- perfil, compatibilidade, camada+nivel e
// restricoes. Antes saia "avc1.640028" tambem para H.265, e o player recusava ou abria o
// decoder errado.
static void vcodec_str(const VTrack* t, char* out, size_t n)
{
    const uint8_t* c = t->conv.cfg;
    if (!t->hevc)
    {
        if (c && t->conv.cfg_len >= 4) snprintf(out, n, "%s.%02X%02X%02X", t->avc3 ? "avc3" : "avc1", c[1], c[2], c[3]);
        else                           snprintf(out, n, "avc1.640028");   // sem avcC: nada foi gravado
        return;
    }
    const char* sample_entry = t->avc3 ? "hev1" : "hvc1";
    if (!c || t->conv.cfg_len < 13) { snprintf(out, n, "%s.1.6.L120.90", sample_entry); return; }
    static const char* SPACE_NAME[4] = { "", "A", "B", "C" };
    uint32_t compat = ((uint32_t)c[2] << 24) | ((uint32_t)c[3] << 16) | ((uint32_t)c[4] << 8) | c[5], inv = 0;
    for (int i = 0; i < 32; i++) if (compat & (1u << i)) inv |= 1u << (31 - i);   // bits na ordem inversa
    int k = snprintf(out, n, "%s.%s%d.%X.%c%d", sample_entry, SPACE_NAME[(c[1] >> 6) & 3], c[1] & 0x1F, inv, (c[1] & 0x20) ? 'H' : 'L', c[12]);
    int last_idx = 11; while (last_idx >= 6 && c[last_idx] == 0) last_idx--;                          // restricoes: sem os zeros do fim
    for (int i = 6; i <= last_idx && k > 0 && (size_t)k < n; i++) k += snprintf(out + k, n - (size_t)k, ".%X", c[i]);
}

// Grava como UM segmento as 'n' primeiras amostras da pista e mantem as demais.
// Tamanho do arquivo ja gravado: e o que o player baixa (amostras + moof + mdat).
static long long get_file_size(const char* path)
{
    FILE* f = gw_fopen_rb(path); long long n = -1;
    if (f) { if (gw_fseek64(f, 0, SEEK_END) == 0) n = gw_ftell64(f); fclose(f); }
    return n;
}

// Taxa de um segmento gravado; o pico e a soma alimentam o master (RELEASE.html, item 2.1.10).
static void measure_segment(double* peak, double* bits, double* dur, long long bytes, double dur_s)
{
    if (bytes <= 0 || dur_s <= 0) return;
    double bps = (double)bytes * 8.0 / dur_s;
    if (bps > *peak) *peak = bps;
    *bits += (double)bytes * 8.0; *dur += dur_s;
}

static void flush_v(SinkHls* s, VTrack* t, int n)
{
    if (n > t->seg_n) n = t->seg_n;
    if (n <= 0) { t->cut_count = 0; return; }
    int last = t->fps_real > 0 ? (int)(HLS_TIMESCALE_V / t->fps_real + 0.5) : (t->fps > 0 ? HLS_TIMESCALE_V / t->fps : 3000);
    Mp4Sample* ms = (Mp4Sample*)GW_ALLOC((size_t)n * sizeof(Mp4Sample));
    // Copia sem recodificar de fonte com quadros B: as amostras vem na ordem de decodificacao
    // e a apresentacao e outra. Ai duracoes e tempo-base saem da DECODIFICACAO e cada amostra
    // leva o deslocamento de composicao. (Recodificando, os dois tempos sao iguais.)
    int reord = 0; for (int i = 0; i < n; i++) if (t->seg[i].d90 != t->seg[i].t90) { reord = 1; break; }
    int* cts = reord ? (int*)GW_ALLOC((size_t)n * sizeof(int)) : 0;
    double dur_s = 0;
    for (int i = 0; i < n; i++)
    {
        // a duracao e a distancia ate a amostra seguinte -- inclusive a primeira do proximo
        // segmento, quando ela ja chegou; so a ultima do video usa a duracao de um quadro
        int d = (i + 1 < t->seg_n) ? (int)(reord ? t->seg[i+1].d90 - t->seg[i].d90 : t->seg[i+1].t90 - t->seg[i].t90) : last; if (d <= 0) d = last;
        ms[i].data = t->seg[i].data; ms[i].size = t->seg[i].size; ms[i].duration_ms = d; ms[i].keyframe = t->seg[i].key;
        if (cts) cts[i] = (int)(t->seg[i].t90 - t->seg[i].d90);
        dur_s += (double)d / HLS_TIMESCALE_V;
    }
    char p[1200]; snprintf(p, sizeof(p), "%s/%s-%d.m4s", s->base, t->name, t->seg_index);
    if (mp4_write_segment_cts(p, (uint32_t)(t->seg_index + 1), reord ? t->seg[0].d90 : t->seg[0].t90, ms, n, cts) != 0) fail(s, "a video segment");
    else measure_segment(&t->peak_bps, &t->bits, &t->dur_s, get_file_size(p), dur_s);
    GW_FREE(cts);
    if (t->pl) gw_fprintf(t->pl, "#EXTINF:%.3f,\n%s-%d.m4s\n", dur_s, t->name, t->seg_index);
    if (dur_s > t->longest_s) t->longest_s = dur_s;
    if (t == &s->v[0]) mpd_seg_add(&s->vt, &s->vt_n, &s->vt_cap, t->seg[0].ms, (int64_t)(dur_s * 1000.0 + 0.5));
    for (int i = 0; i < n; i++) GW_FREE(t->seg[i].data);
    GW_FREE(ms);
    for (int i = n; i < t->seg_n; i++) t->seg[i - n] = t->seg[i];
    t->seg_n -= n; t->cut_count = 0; t->seg_index++;
}

// Idem para o audio.
static void flush_a(SinkHls* s, ATrack* a, int n)
{
    if (n > a->seg_n) n = a->seg_n;
    if (n <= 0) { a->cut_count = 0; return; }
    int64_t dur = 0;
    Mp4Sample* ms = (Mp4Sample*)GW_ALLOC((size_t)n * sizeof(Mp4Sample));
    for (int i = 0; i < n; i++)
    { ms[i].data = a->seg[i].data; ms[i].size = a->seg[i].size; ms[i].duration_ms = a->seg[i].dur_units; ms[i].keyframe = 1; dur += a->seg[i].dur_units; }
    char p[1200]; snprintf(p, sizeof(p), "%s/%s-%d.m4s", s->base, a->name, a->seg_index);
    if (mp4_write_segment(p, (uint32_t)(a->seg_index + 1), a->seg[0].dts_units, ms, n) != 0) fail(s, "an audio segment");
    else measure_segment(&a->peak_bps, &a->bits, &a->dur_s, get_file_size(p), (double)dur / (a->rate > 0 ? a->rate : 48000));
    if (a->pl) gw_fprintf(a->pl, "#EXTINF:%.3f,\n%s-%d.m4s\n", (double)dur / (a->rate > 0 ? a->rate : 48000), a->name, a->seg_index);
    if ((double)dur / (a->rate > 0 ? a->rate : 48000) > a->longest_s) a->longest_s = (double)dur / (a->rate > 0 ? a->rate : 48000);
    mpd_seg_add(&a->at, &a->at_n, &a->at_cap, a->seg[0].dts_units, dur);
    for (int i = 0; i < n; i++) a->bytes += a->seg[i].size;
    for (int i = 0; i < n; i++) GW_FREE(a->seg[i].data);
    GW_FREE(ms);
    for (int i = n; i < a->seg_n; i++) a->seg[i - n] = a->seg[i];
    a->seg_n -= n; a->seg_dur_units -= dur; a->cut_count = 0; a->seg_index++;
}

// Quantas amostras do comeco do segmento corrente ficam antes do tempo do corte.
static int until_cut(const ATrack* a)
{
    int n = 0;
    while (n < a->seg_n && a->seg[n].dts_units < a->cut_t) n++;
    return n;
}

// Fecha o segmento de audio no tempo do corte. 'forcar' = 1: fecha com o que houver (outro corte
// chegando, ou o fim); 0: so se o audio ja passou do tempo -- senao fica pendente.
static void close_audio(SinkHls* s, ATrack* a, int force)
{
    if (!a->has_cut_t) return;
    int n = until_cut(a);
    if (n < a->seg_n || force) { flush_a(s, a, n); a->has_cut_t = 0; a->released = 0; }
    else a->released = 1;                // o video ja gravou; o audio fecha quando passar do corte
}

// Grava o segmento fechado de todas as pistas (o que estava a espera em 'corte').
static void write_closed_f(SinkHls* s, int force)
{
    for (int i = 0; i < s->vcount; i++) if (s->v[i].cut_count > 0) flush_v(s, &s->v[i], s->v[i].cut_count);
    for (int i = 0; i < s->acount; i++) close_audio(s, &s->a[i], force);
}
static void write_closed(SinkHls* s) { write_closed_f(s, 0); }

static void put_a(ATrack* a, const uint8_t* data, int size, int dur, int64_t dts)
{
    if (a->seg_n == a->seg_cap) { a->seg_cap = a->seg_cap ? a->seg_cap * 2 : 128; a->seg = (ASample*)GW_REALLOC(a->seg, (size_t)a->seg_cap * sizeof(ASample)); }
    uint8_t* cp = (uint8_t*)GW_ALLOC(size); GW_COPY(cp, data, size);
    a->seg[a->seg_n].data = cp; a->seg[a->seg_n].size = size; a->seg[a->seg_n].dur_units = dur; a->seg[a->seg_n].dts_units = dts;
    a->seg_n++; a->seg_dur_units += dur;
}

// Audio que entra ATRASADO na origem (edicao vazia): o intervalo ate o primeiro pacote e
// preenchido com quadros AAC de silencio (ver aac_silence.h). Sem isto a faixa de audio comecava
// depois da de video, o player abria onde as duas ja tinham dados e o comeco do video nao
// aparecia. Silencio longo e cortado em segmentos do tamanho alvo, para nenhum passar da
// duracao que a playlist declara.
static void initial_silence(SinkHls* s, ATrack* a, int64_t start)
{
    int qn = 0; const uint8_t* q = aac_silence_frame(a->asc, a->asc_len, &qn);
    int64_t t = 0, n = q ? aac_silence_count(start, &t) : 0;
    int64_t target = (int64_t)(a->rate > 0 ? a->rate : 48000) * s->frag_ms / 1000;
    for (int64_t i = 0; i < n; i++, t += AAC_SILENCE_SAMPLES)
    {
        if (a->seg_n > 0 && a->seg_dur_units >= target) flush_a(s, a, a->seg_n);
        put_a(a, q, qn, AAC_SILENCE_SAMPLES, t);
    }
}

static void provisional(SinkHls* s);

static int shls_start(MediaSink* k, const MediaTrackOut* tracks, int count)
{
    SinkHls* s = (SinkHls*)k->Ctx;
    int td = s->frag_ms / 1000 + 1;
    s->td = td;
    for (int i = 0; i < count && i < HLS_MAX_V + HLS_MAX_A; i++)
    {
        s->track_kind[i] = -1;
        if (tracks[i].Type == MSTREAM_VIDEO && s->vcount < HLS_MAX_V)
        {
            VTrack* t = &s->v[s->vcount];
            snprintf(t->name, sizeof(t->name), "%s", tracks[i].Name ? tracks[i].Name : "v");
            t->w = tracks[i].Width; t->h = tracks[i].Height; t->bw = tracks[i].Bandwidth; t->fps = (int)(tracks[i].Fps + 0.5); t->fps_real = tracks[i].Fps;
            t->hevc = (tracks[i].Codec == MEDIA_CODEC_H265);
            t->avc3 = tracks[i].InBandParams ? 1 : 0;
            h26x_tl_init(&t->conv, t->hevc);
            t->conv.keep_ps = t->avc3;
            if (tracks[i].StartUs > 0) s->start_s = (double)tracks[i].StartUs / 1000000.0;
            char pp[1200]; snprintf(pp, sizeof(pp), "%s/%s.m3u8", s->base, t->name);
            if (fopen_s(&t->pl, pp, "wb") != 0 || !t->pl) { t->pl = 0; fail(s, "the video playlist"); }
            if (t->pl) gw_fprintf(t->pl, "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-PLAYLIST-TYPE:VOD\n"
                                      "#EXT-X-TARGETDURATION:%d\n#EXT-X-MEDIA-SEQUENCE:0\n", td);
            if (t->pl && s->start_s > 0) gw_fprintf(t->pl, "#EXT-X-START:TIME-OFFSET=%.3f,PRECISE=YES\n", s->start_s);
            if (t->pl) gw_fprintf(t->pl, "#EXT-X-MAP:URI=\"init-%s.mp4\"\n", t->name);
            s->track_kind[i] = 0; s->track_sub[i] = s->vcount; s->vcount++;
        }
        else if (tracks[i].Type == MSTREAM_AUDIO && s->acount < HLS_MAX_A && tracks[i].Codec == MEDIA_CODEC_AAC)
        {
            ATrack* a = &s->a[s->acount];
            a->have = 1; a->rate = tracks[i].SampleRate; a->ch = tracks[i].Channels;
            a->asc_len = tracks[i].ExtraLen < 64 ? tracks[i].ExtraLen : 64;
            if (tracks[i].Extra && a->asc_len > 0) GW_COPY(a->asc, tracks[i].Extra, a->asc_len);
            a->aot = a->asc_len > 0 ? a->asc[0] >> 3 : 2;
            if (a->aot == 31 && a->asc_len >= 2) a->aot = 32 + (((a->asc[0] & 7) << 3) | (a->asc[1] >> 5));
            snprintf(a->name, sizeof(a->name), "%s", tracks[i].Name ? tracks[i].Name : "audio");
            // a primeira faixa fica com o grupo de sempre ("aud"); a segunda, com o nome dela
            if (s->acount == 0) snprintf(a->group, sizeof(a->group), "aud");
            else                snprintf(a->group, sizeof(a->group), "aud-%s", a->name);
            char ip[1200]; snprintf(ip, sizeof(ip), "%s/init-%s.mp4", s->base, a->name);
            if (mp4_write_init_audio(ip, a->asc, a->asc_len, a->rate, a->ch) != 0) fail(s, "the audio init");
            char pp[1200]; snprintf(pp, sizeof(pp), "%s/%s.m3u8", s->base, a->name);
            if (fopen_s(&a->pl, pp, "wb") != 0 || !a->pl) { a->pl = 0; fail(s, "the audio playlist"); }
            if (a->pl) gw_fprintf(a->pl, "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-PLAYLIST-TYPE:VOD\n"
                                       "#EXT-X-TARGETDURATION:%d\n#EXT-X-MEDIA-SEQUENCE:0\n", td);
            if (a->pl && s->start_s > 0) gw_fprintf(a->pl, "#EXT-X-START:TIME-OFFSET=%.3f,PRECISE=YES\n", s->start_s);
            if (a->pl) gw_fprintf(a->pl, "#EXT-X-MAP:URI=\"init-%s.mp4\"\n", a->name);
            s->track_kind[i] = 1; s->track_sub[i] = s->acount; s->acount++;
        }
    }
    // a faixa de audio de cada pista de video; sem audio (ou indice fora), -1
    for (int i = 0, v = 0; i < count && i < HLS_MAX_V + HLS_MAX_A; i++)
        if (s->track_kind[i] == 0) { int at = tracks[i].AudioTrack; s->v[v++].atrack = s->acount == 0 ? -1 : (at >= 0 && at < s->acount ? at : 0); }
    return s->vcount > 0 ? 0 : -1;
}

static int shls_write(MediaSink* k, int track, const GwPacket* pkt)
{
    SinkHls* s = (SinkHls*)k->Ctx;
    if (!pkt || pkt->Size <= 0 || track < 0 || track >= HLS_MAX_V + HLS_MAX_A) return 0;
    if (s->failed) return -1;   // nada mais e gravado; o gateway para de ler

    if (s->track_kind[track] == 0)
    {
        VTrack* t = &s->v[s->track_sub[track]];
        uint8_t* out; int alen = h26x_tl_feed(&t->conv, pkt->Data, pkt->Size, &out);
        if (!t->init_written && h26x_tl_ready(&t->conv))
        { char ip[1200]; snprintf(ip, sizeof(ip), "%s/init-%s.mp4", s->base, t->name);
          if (mp4_write_init_kind_scale(ip, t->hevc ? (t->avc3 ? MP4_KIND_HEV1 : MP4_KIND_HEVC) : (t->avc3 ? MP4_KIND_AVC3 : MP4_KIND_H264), t->w, t->h, t->conv.cfg, t->conv.cfg_len, HLS_TIMESCALE_V) != 0) fail(s, "the video init");
          t->init_written = 1; }
        if (!t->init_written || alen <= 0) return 0;
        int64_t ms = mt_to_ms(pkt->Pts);
        if (t->seg_n == 0) t->seg_start_ms = ms;
        if (t->seg_n == t->seg_cap) { t->seg_cap = t->seg_cap ? t->seg_cap * 2 : 64; t->seg = (VSample*)GW_REALLOC(t->seg, (size_t)t->seg_cap * sizeof(VSample)); }
        uint8_t* cp = (uint8_t*)GW_ALLOC(alen); GW_COPY(cp, out, alen);
        t->seg[t->seg_n].data = cp; t->seg[t->seg_n].size = alen; t->seg[t->seg_n].ms = ms; t->seg[t->seg_n].dts = mt_to_ms(pkt->Dts);
        t->seg[t->seg_n].t90 = mt_to_scale(pkt->Pts, HLS_TIMESCALE_V); t->seg[t->seg_n].d90 = mt_to_scale(pkt->Dts, HLS_TIMESCALE_V);
        t->seg[t->seg_n].key = pkt->KeyFrame; t->seg_n++;
        // o segmento seguinte ja tem tamanho que se sustenta: o fechado pode ser gravado
        if (t == &s->v[0] && t->cut_count > 0 && t->cut_count < t->seg_n && ms - t->seg[t->cut_count].ms >= s->min_ms) { write_closed(s); provisional(s); }
    }
    else if (s->track_kind[track] == 1)
    {
        ATrack* a = &s->a[s->track_sub[track]];
        int dur = pkt->Dur > 0 ? (int)mt_to_scale(pkt->Dur, a->rate) : 1024;
        int64_t dts = mt_to_scale(pkt->Pts, a->rate);
        if (!a->begun) { a->begun = 1; initial_silence(s, a, dts); }
        put_a(a, pkt->Data, pkt->Size, dur, dts);
        if (a->has_cut_t && a->released && dts >= a->cut_t) close_audio(s, a, 0);   // o corte pendente
    }
    return 0;
}

// O cabecalho da playlist e gravado ANTES dos segmentos, com a duracao alvo. O corte real cai
// em quadro-chave, e numa copia sem recodificar os quadros-chave sao os da origem: com eles
// espacados, um segmento passa do declarado (medido: 9,167 s com TARGETDURATION 6), o que o HLS
// proibe -- nenhum EXTINF, arredondado, pode passar do TARGETDURATION. No fim, se algum
// passou, a linha e regravada com o valor real.
static int fix_target(const char* path, int declared, double longest_s)
{
    int real = (int)(longest_s + 0.5), ok = 1;
    if (real <= declared) return 1;
    FILE* f = 0; if (fopen_s(&f, path, "rb") != 0 || !f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char* txt = (char*)GW_ALLOC((size_t)n + 1);
    if (!txt || fread(txt, 1, (size_t)n, f) != (size_t)n) { fclose(f); GW_FREE(txt); return 0; }
    fclose(f); txt[n] = 0;
    static const char TARGET_TAG[] = "#EXT-X-TARGETDURATION:";
    char* p = strstr(txt, TARGET_TAG);
    if (p)
    {
        char* end = p + sizeof(TARGET_TAG) - 1; while (*end >= '0' && *end <= '9') end++;
        if (fopen_s(&f, path, "wb") == 0 && f)
        {
            ok = gw_fwrite(txt, (size_t)(p - txt), f) && gw_fprintf(f, "%s%d", TARGET_TAG, real) && gw_fwrite(end, (size_t)(txt + n - end), f);
            if (gw_fclose(f) != 0) ok = 0;
        }
        else ok = 0;
    }
    GW_FREE(txt);
    return ok;
}

// O corte so MARCA onde o segmento fecha; a gravacao espera o segmento seguinte ter min_ms.
// Se o video acabar antes disso, o que sobrou e gravado JUNTO com o segmento fechado (ver
// shls_close). Sem essa espera, um quadro-chave no fim do video (o encoder poe um a cada N
// quadros) virava um segmento de UM quadro -- medido: 6 segmentos de 4 s e um ultimo de 41 ms.
static int shls_cut(MediaSink* k, mtime_us at)
{
    SinkHls* s = (SinkHls*)k->Ctx;
    write_closed_f(s, 1);   // dois cortes seguidos: o anterior nao espera mais
    provisional(s);
    for (int i = 0; i < s->vcount; i++) s->v[i].cut_count = s->v[i].seg_n;
    for (int i = 0; i < s->acount; i++)                     // o audio corta no tempo do quadro-chave
    {
        ATrack* a = &s->a[i];
        a->has_cut_t = 1; a->released = 0;
        a->cut_t = mt_to_scale(at, a->rate > 0 ? a->rate : 48000);
    }
    return s->failed ? -1 : 0;
}

// Fim do video: grava o que falta. O resto depois do ultimo corte so vira segmento proprio se
// tiver min_ms; mais curto que isso, vai junto com o segmento anterior.
static void write_final(SinkHls* s)
{
    VTrack* v0 = &s->v[0];
    int frame_dur = v0->fps > 0 ? (1000 / v0->fps) : 33;
    int rest_ms = (s->vcount > 0 && v0->cut_count > 0 && v0->cut_count < v0->seg_n)
                 ? (int)(v0->seg[v0->seg_n - 1].ms - v0->seg[v0->cut_count].ms) + frame_dur : 0;
    if (rest_ms >= s->min_ms) write_closed_f(s, 1);
    for (int i = 0; i < s->acount; i++) s->a[i].has_cut_t = 0;   // resto curto: vai junto com o anterior
    for (int i = 0; i < s->vcount; i++) flush_v(s, &s->v[i], s->v[i].seg_n);
    for (int i = 0; i < s->acount; i++) flush_a(s, &s->a[i], s->a[i].seg_n);
}

// master.mpd sobre os MESMOS arquivos do HLS (init-<nome>.mp4, <nome>-N.m4s, audio-N.m4s).
static int write_mpd(SinkHls* s, const char* suffix)
{
    if (s->vt_n <= 0) return 1;
    char path[1200]; snprintf(path, sizeof(path), "%s/master.mpd%s", s->base, suffix);
    FILE* f = 0; if (fopen_s(&f, path, "wb") != 0 || !f) return 0;

    double dur = (double)(s->vt[s->vt_n - 1].t + s->vt[s->vt_n - 1].d) / 1000.0;
    for (int i = 0; i < s->acount; i++)
    {
        const ATrack* a = &s->a[i]; int rate = a->rate > 0 ? a->rate : 48000;
        double adur = a->at_n > 0 ? (double)(a->at[a->at_n - 1].t + a->at[a->at_n - 1].d) / rate : 0.0;
        if (adur > dur) dur = adur;
    }

    gw_fprintf(f,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\" type=\"static\" "
        "mediaPresentationDuration=\"PT%.3fS\" minBufferTime=\"PT2S\" "
        "profiles=\"urn:mpeg:dash:profile:isoff-live:2011\">\n"
        "  <Period>\n"
        "    <AdaptationSet contentType=\"video\" mimeType=\"video/mp4\" segmentAlignment=\"true\" startWithSAP=\"1\">\n"
        "      <SegmentTemplate timescale=\"1000\" startNumber=\"0\" "
        "initialization=\"init-$RepresentationID$.mp4\" media=\"$RepresentationID$-$Number$.m4s\">\n", dur);
    mpd_timeline(f, s->vt, s->vt_n, "        ");
    gw_fprintf(f, "      </SegmentTemplate>\n");
    for (int i = 0; i < s->vcount; i++)
    {
        char vcod[96]; vcodec_str(&s->v[i], vcod, sizeof(vcod));   // o nivel muda com a resolucao
        gw_fprintf(f, "      <Representation id=\"%s\" codecs=\"%s\" bandwidth=\"%d\" width=\"%d\" height=\"%d\"/>\n",
                s->v[i].name, vcod, s->v[i].peak_bps > 0 ? (int)(s->v[i].peak_bps + 0.5) : (s->v[i].bw > 0 ? s->v[i].bw : 2000000), s->v[i].w, s->v[i].h);
    }
    gw_fprintf(f, "    </AdaptationSet>\n");

    // Audio: as faixas como Representations do MESMO AdaptationSet (o player troca pela banda),
    // cada uma com a propria lista de segmentos (o quadro do HE-AAC tem o dobro de amostras).
    int with_audio = 0;
    for (int i = 0; i < s->acount; i++) if (s->a[i].at_n > 0) with_audio = 1;
    if (with_audio)
    {
        gw_fprintf(f, "    <AdaptationSet contentType=\"audio\" mimeType=\"audio/mp4\" segmentAlignment=\"true\" startWithSAP=\"1\">\n");
        for (int i = 0; i < s->acount; i++)
        {
            const ATrack* a = &s->a[i]; int rate = a->rate > 0 ? a->rate : 48000;
            if (a->at_n <= 0) continue;
            double adur = (double)(a->at[a->at_n - 1].t + a->at[a->at_n - 1].d) / rate;
            int abw = a->peak_bps > 0 ? (int)(a->peak_bps + 0.5) : (adur > 0 ? (int)((double)a->bytes * 8.0 / adur) : 128000);
            gw_fprintf(f,
                "      <Representation id=\"%s\" codecs=\"mp4a.40.%d\" bandwidth=\"%d\" audioSamplingRate=\"%d\">\n"
                "        <AudioChannelConfiguration schemeIdUri=\"urn:mpeg:dash:23003:3:audio_channel_configuration:2011\" value=\"%d\"/>\n"
                "        <SegmentTemplate timescale=\"%d\" startNumber=\"0\" initialization=\"init-%s.mp4\" media=\"%s-$Number$.m4s\">\n",
                a->name, a->aot > 0 ? a->aot : 2, abw > 0 ? abw : 128000, rate, a->ch > 0 ? a->ch : 2, rate, a->name, a->name);
            mpd_timeline(f, a->at, a->at_n, "          ");
            gw_fprintf(f, "        </SegmentTemplate>\n      </Representation>\n");
        }
        gw_fprintf(f, "    </AdaptationSet>\n");
    }
    gw_fprintf(f, "  </Period>\n</MPD>\n");
    return gw_fclose(f) == 0;
}

static void master_text(SinkHls* s, FILE* m)
{
    gw_fprintf(m, "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-INDEPENDENT-SEGMENTS\n");
    // Copia de arquivo cortado: o trecho que a origem esconde esta nos segmentos (sem
    // recodificar nao da para tira-lo); o player comeca depois dele.
    if (s->start_s > 0) gw_fprintf(m, "#EXT-X-START:TIME-OFFSET=%.3f,PRECISE=YES\n", s->start_s);
    // um grupo por faixa de audio, com ela so (DEFAULT no proprio grupo)
    for (int i = 0; i < s->acount; i++)
        gw_fprintf(m, "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"%s\",NAME=\"%s\",DEFAULT=YES,AUTOSELECT=YES,URI=\"%s.m3u8\"\n",
                   s->a[i].group, s->a[i].name, s->a[i].name);
    for (int i = 0; i < s->vcount; i++)
    {
        char vcod[96], frame_rate_attr[48] = ""; vcodec_str(&s->v[i], vcod, sizeof(vcod));
        // O player escolhe a pista por estes numeros: os MEDIDOS nos segmentos gravados, com o
        // audio somado (a pista de video leva o grupo de audio junto). Antes ia o bitrate
        // PEDIDO ao encoder, abaixo do pico real -- medido: as seis pistas passavam do
        // declarado, e os 260 kbps de audio nem entravam (RELEASE.html, item 2.1.10).
        VTrack* v = &s->v[i];
        double peak = v->peak_bps > 0 ? v->peak_bps : (v->bw > 0 ? v->bw : 2000000);
        double media = v->dur_s > 0 ? v->bits / v->dur_s : peak;
        const ATrack* a = v->atrack >= 0 ? &s->a[v->atrack] : 0;   // a faixa de audio DESTA pista
        char acod[24] = "", audio_group[56] = "";   // ,AUDIO="<group>": cabe o group inteiro
        if (a)
        {
            peak += a->peak_bps; media += a->dur_s > 0 ? a->bits / a->dur_s : 0;
            snprintf(acod, sizeof(acod), ",mp4a.40.%d", a->aot > 0 ? a->aot : 2);
            snprintf(audio_group, sizeof(audio_group), ",AUDIO=\"%s\"", a->group);
        }
        if (media > peak) media = peak;
        if (v->fps_real > 0) snprintf(frame_rate_attr, sizeof(frame_rate_attr), ",FRAME-RATE=%.3f", v->fps_real);
        gw_fprintf(m, "#EXT-X-STREAM-INF:BANDWIDTH=%lld,AVERAGE-BANDWIDTH=%lld,RESOLUTION=%dx%d%s,CODECS=\"%s%s\"%s\n%s.m3u8\n",
                (long long)(peak + 0.999), (long long)(media + 0.5), v->w, v->h, frame_rate_attr, vcod, acod, audio_group, v->name);
    }
}

// MediaProfile.Journal: what is written so far, as manifests that nobody plays yet. If the process
// dies, hls_recover only has to end the playlists and give these their names.
#define HLS_PART ".part"
static void provisional(SinkHls* s)
{
    if (!s->journal || s->failed || s->vt_n == s->noted) return;
    s->noted = s->vt_n;
    for (int i = 0; i < s->vcount; i++) if (s->v[i].pl) fflush(s->v[i].pl);
    for (int i = 0; i < s->acount; i++) if (s->a[i].pl) fflush(s->a[i].pl);
    char p[1200]; FILE* m = 0;
    snprintf(p, sizeof(p), "%s/master.m3u8" HLS_PART, s->base);
    if (fopen_s(&m, p, "wb") == 0 && m) { master_text(s, m); gw_fclose(m); }
    write_mpd(s, HLS_PART);
}

// One media playlist whose writer died: drops the unfinished end, declares the real target, ends it.
static double end_playlist(const char* path)
{
    FILE* f = gw_fopen_rb(path);
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char* t = (char*)GW_ALLOC((size_t)n + 1);
    if (!t || fread(t, 1, (size_t)n, f) != (size_t)n) { fclose(f); GW_FREE(t); return 0; }
    fclose(f); t[n] = 0;
    double total = 0, longest = 0;
    char* whole = strstr(t, "#EXTINF:");                 // after the last segment that has its file named
    int declared = 0;
    { char* d = strstr(t, "#EXT-X-TARGETDURATION:"); if (d) declared = atoi(d + 22); }
    for (char* p = whole; p && !strncmp(p, "#EXTINF:", 8); )
    {
        char* a = strchr(p, '\n'); char* b = a ? strchr(a + 1, '\n') : 0;
        if (!b) break;
        double d = atof(p + 8);
        total += d; if (d > longest) longest = d;
        p = whole = b + 1;
    }
    int ok = 0;
    if (total > 0 && fopen_s(&f, path, "wb") == 0 && f)
    {
        ok = gw_fwrite(t, (size_t)(whole - t), f) && gw_fprintf(f, "#EXT-X-ENDLIST\n");
        if (gw_fclose(f) != 0) ok = 0;
    }
    GW_FREE(t);
    return ok && fix_target(path, declared, longest) ? total : 0;
}

typedef struct { const char* base; double longest; int failed; } EndAll;

static void end_each(void* user, const char* name, int is_dir)
{
    EndAll* x = (EndAll*)user;
    size_t n = strlen(name);
    if (is_dir || n < 6 || strcmp(name + n - 5, ".m3u8") || !strcmp(name, "master.m3u8")) return;
    char p[1300]; snprintf(p, sizeof(p), "%s/%s", x->base, name);
    double d = end_playlist(p);
    if (d <= 0) x->failed = 1;
    if (d > x->longest) x->longest = d;
}

int hls_recover(const char* base, int64_t* duration_ms)
{
    char from[1200], to[1200];
    snprintf(from, sizeof(from), "%s/master.m3u8" HLS_PART, base);
    snprintf(to, sizeof(to), "%s/master.m3u8", base);
    if (!gw_file_exists(from)) return 0;
    EndAll x = { base, 0, 0 };
    gw_dir_list(base, end_each, &x);
    if (x.failed || x.longest <= 0) return -1;
    if (duration_ms) *duration_ms = (int64_t)(x.longest * 1000.0 + 0.5);
    char mf[1200], mt[1200];
    snprintf(mf, sizeof(mf), "%s/master.mpd" HLS_PART, base);
    snprintf(mt, sizeof(mt), "%s/master.mpd", base);
    remove(mt); rename(mf, mt);
    remove(to);
    return rename(from, to) == 0 ? 1 : -1;
}

static int shls_close(MediaSink* k)
{
    int rc = 0;
    if (!k) return -1;
    SinkHls* s = (SinkHls*)k->Ctx;
    if (s)
    {
        if (!k->Aborted && !s->failed) write_final(s);   // ultimo segmento

        // ENDLIST so na saida que vai ser publicada. A playlist que nao fecha direito e falha.
        for (int i = 0; i < s->vcount; i++) if (s->v[i].pl) { if (!k->Aborted && !s->failed) gw_fprintf(s->v[i].pl, "#EXT-X-ENDLIST\n"); if (gw_fclose(s->v[i].pl) != 0) fail(s, "the video playlist"); }
        for (int i = 0; i < s->acount; i++)
            if (s->a[i].pl) { if (!k->Aborted && !s->failed) gw_fprintf(s->a[i].pl, "#EXT-X-ENDLIST\n"); if (gw_fclose(s->a[i].pl) != 0) fail(s, "the audio playlist"); }
        if (!k->Aborted && !s->failed)
        {
            char pp[1200];
            for (int i = 0; i < s->vcount; i++) { snprintf(pp, sizeof(pp), "%s/%s.m3u8", s->base, s->v[i].name); if (!fix_target(pp, s->td, s->v[i].longest_s)) fail(s, "the video playlist"); }
            for (int i = 0; i < s->acount; i++) { snprintf(pp, sizeof(pp), "%s/%s.m3u8", s->base, s->a[i].name); if (!fix_target(pp, s->td, s->a[i].longest_s)) fail(s, "the audio playlist"); }
        }

        char mp[1200]; snprintf(mp, sizeof(mp), "%s/master.m3u8", s->base);
        FILE* m = 0;
        if (!k->Aborted && !s->failed && (fopen_s(&m, mp, "wb") != 0 || !m)) { m = 0; fail(s, "the master playlist"); }
        if (m)
        {
            master_text(s, m);
            if (gw_fclose(m) != 0) fail(s, "the master playlist");
            if (!s->failed && !write_mpd(s, "")) fail(s, "the DASH manifest");   // CMAF: o mesmo conteudo em DASH
            if (!s->failed)
            {
                GwEvent e; GW_ZERO(&e, sizeof(e)); e.Kind = GW_EV_DONE; e.Playlist = "master.m3u8"; gw_emit(s->fb, &e);
                gw_emit_mem(s->fb);
            }
        }
        if (s->journal)
        {
            char pp[1200];
            snprintf(pp, sizeof(pp), "%s/master.m3u8" HLS_PART, s->base); remove(pp);
            snprintf(pp, sizeof(pp), "%s/master.mpd" HLS_PART, s->base); remove(pp);
        }
        // Gravacao que falhou: o que ja foi para o disco fica, mas sem manifesto -- o player nao
        // pode achar uma saida pela metade que se apresente como pronta.
        if (s->failed)
        {
            char md[1200]; snprintf(md, sizeof(md), "%s/master.mpd", s->base);
            remove(mp); remove(md);
            rc = -1;
        }

        for (int i = 0; i < s->vcount; i++) { for (int j = 0; j < s->v[i].seg_n; j++) GW_FREE(s->v[i].seg[j].data); GW_FREE(s->v[i].seg); h26x_tl_free(&s->v[i].conv); }
        for (int i = 0; i < s->acount; i++) { for (int j = 0; j < s->a[i].seg_n; j++) GW_FREE(s->a[i].seg[j].data); GW_FREE(s->a[i].seg); GW_FREE(s->a[i].at); }
        GW_FREE(s->vt);
        GW_FREE(s);
    }
    GW_FREE(k);
    return rc;
}

MediaSink* sink_hls_open(const MediaProfile* profile, const char* base_dir, const GwFeedback* fb)
{
    SinkHls* s = (SinkHls*)GW_CALLOC(1, sizeof(SinkHls));
    if (!s) return 0;
    s->journal = profile && profile->Journal;
    s->fb = fb; s->frag_ms = (profile && profile->SegmentMs > 0) ? profile->SegmentMs : 2000;
    s->min_ms = s->frag_ms / 4; if (s->min_ms > 1000) s->min_ms = 1000; if (s->min_ms < 200) s->min_ms = 200;
    snprintf(s->base, sizeof(s->base), "%s", base_dir ? base_dir : ".");

    MediaSink* k = (MediaSink*)GW_CALLOC(1, sizeof(MediaSink));
    if (!k) { GW_FREE(s); return 0; }
    k->Ctx = s; k->Start = shls_start; k->Write = shls_write; k->Cut = shls_cut; k->Close = shls_close;
    s->k = k;
    return k;
}
