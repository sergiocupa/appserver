//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  frag_recording: ver o cabecalho.

#include "frag_recording.h"
#include "media_sink.h"   // media_sink_open (sink_mp4 / sink_hls)
#include "media_codec.h"  // 8.6: decoder de Opus e encoder de AAC
#include "gw_path.h"
#include "mux_mp4.h"       // mp4_recover
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

#define QPS_MIN  1.0
#define QPS_MAX  120.0
#define PS_MAX   256      // SPS ou PPS maior que isto nao e comparado (nao acontece no H.264 real)
#define A_RATE   48000    // audio: o Opus decodifica a 48 kHz, e o AAC vai na mesma taxa
#define A_BPS    128000
#define A_QUEUE   256      // AAC codificado antes de o sink abrir (o segundo quadro de video)
#define A_WAITING 1500     // Opus antes da ancora do relogio (30 s de pacotes de 20 ms)

struct FragRecording
{
    FragRecordingConfig     c;
    char                   folder[1024];
    char                   base[1100];      // onde o sink grava (MP4: a pasta; HLS: <pasta>/hls)
    MediaSink*             k;
    int                    started;        // Start feito
    int                    has_t0, stopped;
    uint32_t               last_ts;       // timestamp RTP do ultimo quadro aceito
    int64_t                unwrapped;      // o mesmo, desdobrado (90 kHz)
    int64_t                t0;              // o do primeiro quadro-chave
    mtime_us               last_pts;
    uint8_t*               held;        // o primeiro quadro-chave, ate saber a taxa (segundo quadro)
    int                    n_held;
    uint8_t                sps[PS_MAX], pps[PS_MAX];
    int                    sl, pl;
    mtime_us               seg_start;         // HLS: inicio do segmento corrente
    mtime_us               last_request;   // HLS: pts do ultimo pedido de quadro-chave
    int                    has_request;
    // audio (8.6)
    MediaDecoder*          adec;
    MediaEncoder*          aenc;
    int                    ach;             // canais do AAC (os do Opus, no maximo 2)
    int                    lead;            // amostras de silencio na frente: o AAC sai alinhado ao zero
    int                    has_ref;         // a referencia captura -> linha do tempo do video
    int64_t                ref_us;          // captura - pts do video
    int                    a_begun;
    int64_t                a_samples;      // amostras de PCM ja entregues ao encoder (sem o lead)
    int16_t*               a_buf; int a_cap;
    struct { uint8_t* d; int n; mtime_us pts, dur; } a_queue[A_QUEUE];
    int                    a_n;
    int                    has_anchor;      // o primeiro pacote com captura: liga o timestamp RTP ao relogio
    uint32_t               a_ts0;           // timestamp RTP (48 kHz) da ancora
    int64_t                a_cap0;          // captura da ancora (us)
    uint32_t               a_last_ts;        // para desdobrar o timestamp
    int64_t                a_desd;          // timestamp desdobrado relativo a ancora
    struct { uint8_t* d; int n; uint32_t ts; } a_waiting[A_WAITING];   // Opus antes da ancora/referencia
    int                    a_ne;
    FragRecordingCounters ct;
};

static long long now_us(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (long long)((double)c.QuadPart * 1000000.0 / (double)f.QuadPart);
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000LL + t.tv_nsec / 1000;
#endif
}

// ---- Annex-B: SPS e PPS do quadro ------------------------------------------------------------

// Proxima NAL a partir de *pos: devolve o inicio (depois do codigo de inicio) e o tamanho.
static int next_nal(const uint8_t* d, int n, int* pos, const uint8_t** nal, int* len)
{
    int i = *pos;
    while (i + 3 <= n && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1)) i++;
    if (i + 3 > n) return 0;
    int nal_start = i + 3, j = nal_start;
    while (j + 3 <= n && !(d[j] == 0 && d[j + 1] == 0 && (d[j + 2] == 1 || (d[j + 2] == 0 && j + 3 < n && d[j + 3] == 1)))) j++;
    int end = j + 3 <= n ? j : n;
    *nal = d + nal_start;
    *len = end - nal_start;
    *pos = end;
    return *len > 0;
}

// SPS e PPS (o primeiro de cada) do quadro; 0 = nenhum dos dois.
static int find_param_sets(const uint8_t* d, int n, uint8_t* sps, int* sl, uint8_t* pps, int* pl)
{
    int pos = 0, len;
    const uint8_t* nal;
    *sl = *pl = 0;
    while (next_nal(d, n, &pos, &nal, &len))
    {
        int type = nal[0] & 0x1F;
        if (type == 7 && !*sl && len <= PS_MAX) { memcpy(sps, nal, (size_t)len); *sl = len; }
        if (type == 8 && !*pl && len <= PS_MAX) { memcpy(pps, nal, (size_t)len); *pl = len; }
    }
    return *sl || *pl;
}

// ---- resolucao: do SPS do primeiro quadro-chave ------------------------------------------------
// Ler o SPS em vez de abrir um decoder: o quadro chega na thread de rede, e abrir o decoder do
// H.264 para um quadro de 640x360 custava ~100 ms ali (medido na 8.5).

typedef struct { const uint8_t* d; int n, pos, error; } Bits;

static int bit1(Bits* b)
{
    if (b->pos >= b->n * 8) { b->error = 1; return 0; }
    int v = (b->d[b->pos >> 3] >> (7 - (b->pos & 7))) & 1;
    b->pos++;
    return v;
}

static uint32_t bitsn(Bits* b, int k) { uint32_t v = 0; while (k-- > 0) v = (v << 1) | (uint32_t)bit1(b); return v; }

static uint32_t ue(Bits* b)
{
    int z = 0;
    while (!bit1(b) && !b->error) if (++z > 31) { b->error = 1; return 0; }
    return (uint32_t)((1ull << z) - 1 + bitsn(b, z));
}

static int32_t se(Bits* b) { uint32_t k = ue(b); return k & 1 ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2); }

static void skip_scaling(Bits* b, int list_size)
{
    int last = 8, next_scale = 8;
    for (int j = 0; j < list_size && !b->error; j++)
    {
        if (next_scale) next_scale = (last + se(b) + 256) % 256;
        last = next_scale ? next_scale : last;
    }
}

// Largura e altura (com o recorte) do SPS (NAL sem o codigo de inicio, com o cabecalho).
static int sps_resolution(const uint8_t* nal, int len, int* w, int* h)
{
    uint8_t rbsp[PS_MAX];
    int n = 0;
    for (int i = 1; i < len && n < PS_MAX; i++)                        // sem o cabecalho e sem os bytes de emulacao
    {
        if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0) continue;
        rbsp[n++] = nal[i];
    }
    Bits b = { rbsp, n, 0, 0 };
    int profile_idc = (int)bitsn(&b, 8);
    bitsn(&b, 16);                                                     // restricoes e nivel
    ue(&b);                                                            // seq_parameter_set_id
    int croma = 1, separate_planes = 0;
    if (profile_idc == 100 || profile_idc == 110 || profile_idc == 122 || profile_idc == 244 || profile_idc == 44 || profile_idc == 83
        || profile_idc == 86 || profile_idc == 118 || profile_idc == 128 || profile_idc == 138 || profile_idc == 139 || profile_idc == 134 || profile_idc == 135)
    {
        croma = (int)ue(&b);
        if (croma == 3) separate_planes = bit1(&b);
        ue(&b); ue(&b);                                                // profundidade de luma e croma
        bit1(&b);                                                      // qpprime_y_zero_transform_bypass
        if (bit1(&b))                                                  // seq_scaling_matrix_present
            for (int i = 0; i < (croma != 3 ? 8 : 12); i++) if (bit1(&b)) skip_scaling(&b, i < 6 ? 16 : 64);
    }
    ue(&b);                                                            // log2_max_frame_num
    uint32_t poc = ue(&b);
    if (poc == 0) ue(&b);
    else if (poc == 1)
    {
        bit1(&b); se(&b); se(&b);
        uint32_t cycle_len = ue(&b);
        for (uint32_t i = 0; i < cycle_len && i < 256 && !b.error; i++) se(&b);
    }
    ue(&b);                                                            // max_num_ref_frames
    bit1(&b);                                                          // gaps_in_frame_num
    uint32_t mbs_l = ue(&b) + 1, map_units = ue(&b) + 1;
    int frames_only = bit1(&b);
    if (!frames_only) bit1(&b);
    bit1(&b);                                                          // direct_8x8_inference
    uint32_t ce = 0, cd = 0, cc = 0, cb = 0;
    if (bit1(&b)) { ce = ue(&b); cd = ue(&b); cc = ue(&b); cb = ue(&b); }
    if (b.error || mbs_l > 1024 || map_units > 1024) return 0;
    int type = separate_planes ? 0 : croma;
    int ux = type == 1 || type == 2 ? 2 : 1, uy = (type == 1 ? 2 : 1) * (2 - frames_only);
    long ww = (long)mbs_l * 16 - (long)ux * (ce + cd), hh = (long)map_units * 16 * (2 - frames_only) - (long)uy * (cc + cb);
    if (ww <= 0 || hh <= 0) return 0;
    *w = (int)ww;
    *h = (int)hh;
    return 1;
}

static int find_resolution(const uint8_t* d, int n, int* w, int* h)
{
    int pos = 0, len;
    const uint8_t* nal;
    while (next_nal(d, n, &pos, &nal, &len))
        if ((nal[0] & 0x1F) == 7) return sps_resolution(nal, len, w, h);
    return 0;                                                          // quadro-chave sem SPS
}

// ---- sink ------------------------------------------------------------------------------------------

static void fail(FragRecording* g) { g->ct.failed = 1; }

static int write_aac(FragRecording* g, const uint8_t* d, int n, mtime_us pts, mtime_us dur);

static int start_sink(FragRecording* g, double qps)
{
    MediaProfile p;
    memset(&p, 0, sizeof p);
    p.Container = g->c.format == FRAG_RECORD_HLS ? CONT_HLS_FMP4 : CONT_MP4_FILE;
    p.VideoCodec = MEDIA_CODEC_H264;
    p.AudioCodec = g->aenc ? MEDIA_CODEC_AAC : MEDIA_CODEC_NONE;
    p.SegmentMs = g->c.segment_ms;
    p.Mode = GW_VOD;
    p.Journal = 1;
    if (!gw_mkdir_p(g->base)) { fail(g); return 0; }
    g->k = media_sink_open(&p, g->base, NULL);
    if (!g->k) { fail(g); return 0; }
    MediaTrackOut t[2];
    memset(t, 0, sizeof t);
    t[0].Type = MSTREAM_VIDEO;
    t[0].Codec = MEDIA_CODEC_H264;
    t[0].Width = g->ct.width;
    t[0].Height = g->ct.height;
    t[0].Fps = qps;
    t[0].Bandwidth = g->c.rate_bps;
    t[0].Name = "video";
    t[0].AudioTrack = 0;
    int nt = 1;
    if (g->aenc)
    {
        t[1].Type = MSTREAM_AUDIO;
        t[1].Codec = MEDIA_CODEC_AAC;
        t[1].SampleRate = A_RATE;
        t[1].Channels = g->ach;
        t[1].Extra = g->aenc->Extra;
        t[1].ExtraLen = g->aenc->ExtraLen;
        t[1].Bandwidth = A_BPS;
        t[1].Name = "audio";
        nt = 2;
    }
    if (g->k->Start(g->k, t, nt) != 0) { fail(g); return 0; }
    g->started = 1;
    g->ct.qps = qps;
    // o AAC que chegou antes de o sink abrir
    for (int i = 0; i < g->a_n; i++)
    {
        if (!g->ct.failed) write_aac(g, g->a_queue[i].d, g->a_queue[i].n, g->a_queue[i].pts, g->a_queue[i].dur);
        GW_FREE(g->a_queue[i].d);
    }
    g->a_n = 0;
    return 1;
}

static int write_frame(FragRecording* g, const uint8_t* d, int n, mtime_us pts, int key)
{
    GwPacket pk;
    memset(&pk, 0, sizeof pk);
    pk.Stream = 0;
    pk.Data = (uint8_t*)d;
    pk.Size = n;
    pk.Pts = pk.Dts = pts;
    pk.KeyFrame = key;
    if (g->k->Write(g->k, 0, &pk) < 0 || g->k->Failed) { fail(g); return -1; }
    g->ct.recorded++;
    g->ct.bytes += n;
    if (key) g->ct.key_count++;
    g->ct.duration_us = pts;
    return 1;
}

static int release_held(FragRecording* g, double qps)
{
    if (!g->held) return 1;
    int rc = start_sink(g, qps) ? write_frame(g, g->held, g->n_held, 0, 1) : -1;
    GW_FREE(g->held);
    g->held = NULL;
    g->n_held = 0;
    return rc;
}

// ---- audio (8.6) -----------------------------------------------------------------------------------

static int write_aac(FragRecording* g, const uint8_t* d, int n, mtime_us pts, mtime_us dur)
{
    if (!g->started)
    {
        if (g->a_n >= A_QUEUE) return 0;                               // o video nao comecou: nao cabe mais
        uint8_t* c = (uint8_t*)GW_ALLOC(n);
        if (!c) { fail(g); return -1; }
        memcpy(c, d, (size_t)n);
        g->a_queue[g->a_n].d = c; g->a_queue[g->a_n].n = n; g->a_queue[g->a_n].pts = pts; g->a_queue[g->a_n].dur = dur;
        g->a_n++;
        return 1;
    }
    GwPacket pk;
    memset(&pk, 0, sizeof pk);
    pk.Stream = 1;
    pk.Data = (uint8_t*)d;
    pk.Size = n;
    pk.Pts = pk.Dts = pts;
    pk.Dur = dur;
    pk.KeyFrame = 1;
    if (g->k->Write(g->k, 1, &pk) < 0 || g->k->Failed) { fail(g); return -1; }
    g->ct.audio_recorded++;
    g->ct.audio_duration_us = pts + dur;
    return 1;
}

// Puxa o AAC pronto do encoder; tempo = (amostra - lead) / 48 kHz, o que vier antes de zero e o
// pre-rolo do encoder.
static int drain_aac(FragRecording* g)
{
    MediaPacket mp;
    while (g->aenc->ReceivePacket(g->aenc, &mp) == 1)
    {
        int64_t ap = mp.Pts - g->lead;
        if (ap < 0) continue;
        mtime_us pts = (mtime_us)(ap * 1000000 / A_RATE), dur = (mtime_us)((int64_t)g->aenc->FrameSamples * 1000000 / A_RATE);
        if (write_aac(g, mp.Data, mp.Size, pts, dur) < 0) return -1;
    }
    return 1;
}

static int16_t* ensure_pcm(FragRecording* g, int n_samples)
{
    int n = n_samples * g->ach;
    if (n > g->a_cap)
    {
        int16_t* b = (int16_t*)GW_ALLOC((size_t)n * 2 * sizeof(int16_t));
        if (!b) return NULL;
        GW_FREE(g->a_buf); g->a_buf = b; g->a_cap = n * 2;
    }
    return g->a_buf;
}

// PCM para o encoder (no formato dele: 48 kHz, g->ach canais).
static int pcm_ao_aac(FragRecording* g, const int16_t* pcm, int n)
{
    MediaFrame f;
    memset(&f, 0, sizeof f);
    f.Kind = MEDIA_KIND_AUDIO; f.SampleRate = A_RATE; f.Channels = g->ach; f.Pcm = (int16_t*)pcm; f.PcmSamples = n;
    g->aenc->SendFrame(g->aenc, &f);
    g->a_samples += n;
    return drain_aac(g);
}

static int put_silence(FragRecording* g, int64_t n)
{
    int16_t* z = ensure_pcm(g, 1920);
    if (!z) { fail(g); return -1; }
    memset(z, 0, (size_t)1920 * g->ach * sizeof(int16_t));
    g->ct.audio_silence_ms += n * 1000 / A_RATE;
    while (n > 0)
    {
        int k = n > 1920 ? 1920 : (int)n;
        if (pcm_ao_aac(g, z, k) < 0) return -1;
        n -= k;
    }
    return 1;
}

// ---- API ---------------------------------------------------------------------------------------

FragRecording* frag_recording_open(const FragRecordingConfig* c, const char** reason)
{
    const char* m_ = NULL;
    if (!reason) reason = &m_;
    *reason = NULL;
    if (!c || !c->folder || !c->folder[0]) { *reason = "empty folder"; return NULL; }
    if (c->codec != MEDIA_CODEC_H264) { *reason = "so H.264 e gravado"; return NULL; }
    if (c->format != FRAG_RECORD_MP4 && c->format != FRAG_RECORD_HLS) { *reason = "unknown format"; return NULL; }
    if (gw_dir_exists(c->folder) || gw_file_exists(c->folder)) { *reason = "already exists"; return NULL; }
    if (!gw_mkdir_p(c->folder)) { *reason = "could not create the folder"; return NULL; }
    FragRecording* g = (FragRecording*)GW_CALLOC(1, sizeof(FragRecording));
    if (!g) { *reason = "out of memory"; return NULL; }
    g->c = *c;
    if (g->c.segment_ms <= 0) g->c.segment_ms = 2000;
    if (g->c.rate_bps <= 0) g->c.rate_bps = 2000000;
    snprintf(g->folder, sizeof g->folder, "%s", c->folder);
    g->c.folder = g->folder;
    if (c->format == FRAG_RECORD_HLS) snprintf(g->base, sizeof g->base, "%s/hls", g->folder);
    else snprintf(g->base, sizeof g->base, "%s", g->folder);
    if (c->audio_opus > 0)
    {
        // o decoder e o encoder abrem ja: o sink precisa do AudioSpecificConfig no Start
        g->ach = c->audio_opus > 1 ? 2 : 1;
        MediaEncoderParams ep;
        memset(&ep, 0, sizeof ep);
        ep.Codec = MEDIA_CODEC_AAC; ep.SampleRate = A_RATE; ep.Channels = g->ach; ep.BitrateBps = A_BPS; ep.AudioProfile = 2;
        g->aenc = media_encoder_open(&ep);
        g->adec = media_decoder_open(MEDIA_CODEC_OPUS);
        if (!g->aenc || !g->adec || !g->aenc->Extra || g->aenc->ExtraLen <= 0 || g->aenc->FrameSamples <= 0)
        {
            if (g->aenc) g->aenc->Close(g->aenc);
            if (g->adec) g->adec->Close(g->adec);
            GW_FREE(g);
            gw_rmtree(c->folder);
            *reason = "no Opus decoder or AAC encoder: one of these codecs is not installed on the server or was removed";
            return NULL;
        }
        if (g->ach == 1)
        {
            // o decoder abre estereo; o OpusHead diz que e mono
            uint8_t head[19] = { 'O','p','u','s','H','e','a','d', 1, 1, 0, 0, 0x80, 0xBB, 0, 0, 0, 0, 0 };
            MediaPacket cfg; memset(&cfg, 0, sizeof cfg); cfg.Data = head; cfg.Size = 19;
            g->adec->SendPacket(g->adec, &cfg);
        }
        g->lead = (g->aenc->FrameSamples - g->aenc->DelaySamples % g->aenc->FrameSamples) % g->aenc->FrameSamples;
    }
    return g;
}

void frag_recording_clock(FragRecording* g, uint32_t ts, int64_t capture_us)
{
    if (!g || g->has_ref || !g->has_t0 || capture_us < 0) return;
    // pts do quadro de timestamp 'ts' na linha do tempo do video (perto do ultimo aceito)
    mtime_us pts = g->last_pts + mt_from_scale((int32_t)(ts - g->last_ts), 90000);
    g->ref_us = capture_us - (int64_t)pts;
    g->has_ref = 1;
}

// Captura (us) do pacote de timestamp RTP 'ts', pela ancora (desdobra o timestamp: volta em 2^32).
static int64_t capture_of_ts(FragRecording* g, uint32_t ts)
{
    int32_t d = (int32_t)(ts - g->a_last_ts);
    g->a_desd += d;
    g->a_last_ts = ts;
    return g->a_cap0 + g->a_desd * 1000000 / A_RATE;
}

static int audio_at_time(FragRecording* g, const uint8_t* d, int n, int64_t capture_us);

int frag_recording_audio(FragRecording* g, const uint8_t* d, int n, uint32_t ts, int64_t capture_us)
{
    if (!g) return -1;
    g->ct.audio_received++;
    if (g->ct.failed) return -1;
    if (!g->aenc || !d || n <= 0) return 0;
    if (g->stopped) return 0;
    if (!g->has_anchor && capture_us >= 0)
    {
        g->has_anchor = 1;
        g->a_ts0 = g->a_last_ts = ts;
        g->a_desd = 0;
        g->a_cap0 = capture_us;
    }
    if (!g->has_anchor || !g->has_ref)
    {
        // sem relogio ainda: espera (com o timestamp, que da o lugar dele depois)
        if (g->a_ne >= A_WAITING) { g->ct.audio_no_reference++; return 0; }
        uint8_t* c = (uint8_t*)GW_ALLOC(n);
        if (!c) { fail(g); return -1; }
        memcpy(c, d, (size_t)n);
        g->a_waiting[g->a_ne].d = c; g->a_waiting[g->a_ne].n = n; g->a_waiting[g->a_ne].ts = ts;
        g->a_ne++;
        return 1;
    }
    int rc = 1;
    if (g->a_ne)
    {
        // a fila, em ordem de chegada, no lugar que o timestamp de cada um da
        g->a_last_ts = g->a_ts0; g->a_desd = 0;
        for (int i = 0; i < g->a_ne; i++)
        {
            if (rc >= 0 && !g->ct.failed) { int64_t cap = capture_of_ts(g, g->a_waiting[i].ts); if (audio_at_time(g, g->a_waiting[i].d, g->a_waiting[i].n, cap) < 0) rc = -1; }
            GW_FREE(g->a_waiting[i].d);
        }
        g->a_ne = 0;
        if (rc < 0) return -1;
    }
    return audio_at_time(g, d, n, capture_of_ts(g, ts));
}

// Um pacote Opus no instante de captura 'captura_us' (us, o relogio do SR).
static int audio_at_time(FragRecording* g, const uint8_t* d, int n, int64_t capture_us)
{
    int64_t apts = capture_us - g->ref_us;                               // us na linha do tempo do video
    if (apts < 0) { g->ct.audio_no_reference++; return 0; }
    int64_t pos = apts * A_RATE / 1000000;                               // amostra onde este pacote comeca
    if (!g->a_begun)
    {
        // o AAC comeca no zero: o lead do encoder e o atraso do primeiro pacote, em silencio
        g->a_begun = 1;
        int16_t* z = ensure_pcm(g, 1920);
        if (!z) { fail(g); return -1; }
        memset(z, 0, (size_t)1920 * g->ach * sizeof(int16_t));
        for (int64_t r = g->lead; r > 0; ) { int k = r > 1920 ? 1920 : (int)r; MediaFrame f; memset(&f, 0, sizeof f);
            f.Kind = MEDIA_KIND_AUDIO; f.SampleRate = A_RATE; f.Channels = g->ach; f.Pcm = z; f.PcmSamples = k;
            g->aenc->SendFrame(g->aenc, &f); r -= k; }
        if (pos > 0 && put_silence(g, pos) < 0) return -1;
    }
    else
    {
        int64_t missing = pos - g->a_samples;
        if (missing < -960) { g->ct.audio_late++; return 0; }        // ja passou (mais de 20 ms)
        if (missing > 960 && put_silence(g, missing) < 0) return -1;            // lacuna: o mesmo tamanho em silencio
    }
    MediaPacket q; MediaFrame fr;
    memset(&q, 0, sizeof q);
    q.Data = (uint8_t*)d; q.Size = n;
    if (g->adec->SendPacket(g->adec, &q) != 0 || g->adec->ReceiveFrame(g->adec, &fr) != 1 || !fr.Pcm || fr.PcmSamples <= 0)
    {
        g->ct.audio_errors++;
        return put_silence(g, 960) < 0 ? -1 : 0;                            // 20 ms (o pacote do WebRTC) em silencio
    }
    const int16_t* pcm = fr.Pcm;
    if (fr.Channels != g->ach)
    {
        // estereo para mono (media) ou mono para estereo (duplica)
        int16_t* b = ensure_pcm(g, fr.PcmSamples);
        if (!b) { fail(g); return -1; }
        for (int i = 0; i < fr.PcmSamples; i++)
        {
            if (g->ach == 1) b[i] = (int16_t)((fr.Pcm[2 * i] + fr.Pcm[2 * i + 1]) / 2);
            else b[2 * i] = b[2 * i + 1] = fr.Pcm[i];
        }
        pcm = b;
    }
    return pcm_ao_aac(g, pcm, fr.PcmSamples) < 0 ? -1 : 1;
}

int frag_recording_new_params(const FragRecording* g, const uint8_t* d, int n)
{
    uint8_t sps[PS_MAX], pps[PS_MAX];
    int sl, pl;
    return g && g->has_t0 && find_param_sets(d, n, sps, &sl, pps, &pl)
        && ((sl && (sl != g->sl || memcmp(sps, g->sps, (size_t)sl))) || (pl && (pl != g->pl || memcmp(pps, g->pps, (size_t)pl))));
}

int frag_recording_frame(FragRecording* g, const uint8_t* d, int n, uint32_t ts, int key)
{
    if (!g) return -1;
    g->ct.received++;
    if (g->ct.failed) return -1;
    if (!d || n <= 0) return 0;
    if (g->stopped) { g->ct.after_stop++; return 0; }
    long long t_start = now_us();
    int rc;
    if (!g->has_t0)
    {
        if (!key) { g->ct.before_key++; return 0; }
        int w = 0, h = 0;
        if (!find_resolution(d, n, &w, &h)) { g->ct.before_key++; return 0; }   // sem SPS (ou ilegivel): espera o proximo
        g->ct.width = w;
        g->ct.height = h;
        find_param_sets(d, n, g->sps, &g->sl, g->pps, &g->pl);
        g->held = (uint8_t*)GW_ALLOC(n);
        if (!g->held) { fail(g); return -1; }
        memcpy(g->held, d, (size_t)n);
        g->n_held = n;
        g->has_t0 = 1;
        g->last_ts = ts;
        g->unwrapped = g->t0 = (int64_t)ts;
        g->last_pts = 0;
        g->seg_start = 0;
        rc = 1;
    }
    else
    {
        int32_t delta = (int32_t)(ts - g->last_ts);
        if (delta <= 0) { g->ct.out_of_order++; return 0; }
        int64_t desd = g->unwrapped + delta;
        mtime_us pts = mt_from_scale(desd - g->t0, 90000);
        if (key)
        {
            if (frag_recording_new_params(g, d, n))
            {
                g->stopped = 1;
                g->ct.stopped_by_params = 1;
                g->ct.after_stop++;
                return 0;
            }
        }
        g->last_ts = ts;
        g->unwrapped = desd;
        if (g->held)
        {
            double qps = pts > 0 ? 1000000.0 / (double)pts : 30.0;
            if (qps < QPS_MIN) qps = QPS_MIN;
            if (qps > QPS_MAX) qps = QPS_MAX;
            if (release_held(g, qps) < 0) return -1;
        }
        if (key && g->c.format == FRAG_RECORD_HLS && pts - g->seg_start >= (mtime_us)g->c.segment_ms * 1000)
        {
            if (g->k->Cut(g->k, pts) < 0) { fail(g); return -1; }
            g->seg_start = pts;
            g->ct.segment_count++;
        }
        rc = write_frame(g, d, n, pts, key);
        g->last_pts = pts;
    }
    long long dt = now_us() - t_start;
    if (dt > g->ct.write_max_us) g->ct.write_max_us = dt;
    return rc;
}

int frag_recording_wants_key(FragRecording* g, int requested)
{
    if (!g || g->c.format != FRAG_RECORD_HLS || !g->has_t0 || g->stopped || g->ct.failed) return 0;
    mtime_us seg = (mtime_us)g->c.segment_ms * 1000;
    if (requested) { g->last_request = g->last_pts; g->has_request = 1; return 0; }
    if (g->last_pts - g->seg_start < seg) return 0;
    return !g->has_request || g->last_pts - g->last_request >= seg / 4;   // repete se o pedido se perdeu
}

void frag_recording_counters(const FragRecording* g, FragRecordingCounters* out)
{
    if (!out) return;
    if (!g) { memset(out, 0, sizeof *out); return; }
    *out = g->ct;
}

int frag_recording_close(FragRecording* g, FragRecordingCounters* out)
{
    if (!g) { if (out) memset(out, 0, sizeof *out); return -1; }
    int rc = -1;
    if (!g->ct.failed && g->held) release_held(g, 30.0);   // so um quadro gravado
    if (g->aenc && g->k && !g->ct.failed && g->a_begun)
    {
        g->aenc->SendFrame(g->aenc, NULL);                              // esvazia o encoder de AAC
        drain_aac(g);
    }
    if (g->k)
    {
        if (g->ct.failed) g->k->Aborted = 1;
        if (g->k->Close(g->k) != 0) g->ct.failed = 1;
        g->k = NULL;
        if (!g->ct.failed && g->ct.recorded > 0)
        {
            rc = 0;
            if (g->c.format == FRAG_RECORD_MP4)
            {
                char from_path[1200], to_path[1200];
                snprintf(from_path, sizeof from_path, "%s/output.mp4", g->folder);
                snprintf(to_path, sizeof to_path, "%s/source.mp4", g->folder);
                remove(to_path);
                if (rename(from_path, to_path) != 0) { g->ct.failed = 1; rc = -1; }
            }
        }
    }
    if (rc != 0) gw_rmtree(g->folder);   // a pasta e desta gravacao (abre recusa a que ja existia)
    GW_FREE(g->held);
    for (int i = 0; i < g->a_n; i++) GW_FREE(g->a_queue[i].d);
    for (int i = 0; i < g->a_ne; i++) GW_FREE(g->a_waiting[i].d);
    g->ct.audio_no_reference += g->a_ne;                              // nunca ganharam relogio
    if (g->aenc) g->aenc->Close(g->aenc);
    if (g->adec) g->adec->Close(g->adec);
    GW_FREE(g->a_buf);
    if (out) *out = g->ct;
    GW_FREE(g);
    return rc;
}

int frag_recording_recover(const char* folder, FragRecordFormat format, FragRecovered* out)
{
    char from[1200], to[1200], journal[1220];
    FragRecovered none, *o = out ? out : &none;
    memset(o, 0, sizeof *o);
    if (!folder || !gw_dir_exists(folder)) return 0;
    int64_t ms = 0;
    if (format == FRAG_RECORD_HLS)
    {
        snprintf(from, sizeof from, "%s/hls", folder);
        snprintf(to, sizeof to, "%s/hls/master.m3u8", folder);
        if (gw_file_exists(to)) return 0;
        int rc = hls_recover(from, &ms);
        o->duration_ms = ms;
        if (rc == 0) gw_rmtree(folder);
        return rc;
    }
    snprintf(from, sizeof from, "%s/output.mp4", folder);
    snprintf(to, sizeof to, "%s/source.mp4", folder);
    snprintf(journal, sizeof journal, "%s.journal", from);
    if (gw_file_exists(to)) { remove(journal); return 0; }
    int n = mp4_recover(from, journal, &o->width, &o->height, &ms);
    if (n < 0) return -1;
    if (n == 0)
    {
        /* a file without a journal is not of a recording that can be finished: it stays */
        if (gw_file_exists(from) && !gw_file_exists(journal)) return -1;
        gw_rmtree(folder);
        return 0;
    }
    if (rename(from, to) != 0) return -1;
    remove(journal);
    o->frames = n;
    o->duration_ms = ms;
    return 1;
}
