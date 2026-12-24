//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  gw_opus: ver o cabecalho.

#include "gw_opus.h"
#include "media_codec.h"
#include <string.h>

#define O_RATE   48000
#define O_FRAME 960          // 20 ms a 48 kHz
#define O_QUEUE   64           // pacotes Opus prontos esperando gw_opus_take

struct GwOpus
{
    MediaDecoder* dec;
    MediaEncoder* enc;
    int           begun;
    mtime_us      t0;          // tempo do primeiro pacote de entrada
    int64_t       n_samples;    // amostras de 48 kHz ja entregues ao Opus (desde t0)
    double        pos;         // reamostragem: posicao fracionaria na entrada
    int16_t       last_sample[2];      // a ultima amostra da entrada anterior (interpolacao)
    int           has_last;
    int16_t*      buf; int cap;
    struct { uint8_t* d; int n; int64_t sample_pos; } queue[O_QUEUE];
    int           head_idx, n;
    uint8_t*      output; int output_cap;
    GwOpusCounters ct;
};

static int16_t* ensure_pcm(GwOpus* o, int n_samples)
{
    int n = n_samples * 2;
    if (n > o->cap)
    {
        int16_t* b = (int16_t*)GW_ALLOC((size_t)n * 2 * sizeof(int16_t));
        if (!b) return NULL;
        GW_FREE(o->buf); o->buf = b; o->cap = n * 2;
    }
    return o->buf;
}

// Puxa os pacotes Opus prontos para a fila (o Opus daqui: um pacote por 20 ms de PCM).
static void drain_enc(GwOpus* o)
{
    MediaPacket mp;
    while (o->enc->ReceivePacket(o->enc, &mp) == 1 && mp.Size > 0)
    {
        if (o->n == O_QUEUE) { GW_FREE(o->queue[o->head_idx].d); o->head_idx = (o->head_idx + 1) % O_QUEUE; o->n--; }   // ninguem tirou: o mais velho sai
        int k = (o->head_idx + o->n) % O_QUEUE;
        o->queue[k].d = (uint8_t*)GW_ALLOC(mp.Size);
        if (!o->queue[k].d) return;
        memcpy(o->queue[k].d, mp.Data, (size_t)mp.Size);
        o->queue[k].n = mp.Size;
        o->queue[k].sample_pos = o->n_samples - O_FRAME;                          // o pacote cobre os ultimos 20 ms entregues
        o->n++;
    }
}

// PCM estereo de 48 kHz para o Opus, em blocos de 20 ms (o encoder acumula).
static void deliver(GwOpus* o, const int16_t* pcm, int n)
{
    while (n > 0)
    {
        // o encoder do plugin junta ate fechar 20 ms e DESCARTA o que passar disso no mesmo
        // SendFrame: cada bloco vai so ate o fim do quadro corrente
        int remaining = O_FRAME - (int)(o->n_samples % O_FRAME);
        int k = n > remaining ? remaining : n;
        MediaFrame f;
        memset(&f, 0, sizeof f);
        f.Kind = MEDIA_KIND_AUDIO; f.SampleRate = O_RATE; f.Channels = 2; f.Pcm = (int16_t*)pcm; f.PcmSamples = k;
        o->enc->SendFrame(o->enc, &f);
        o->n_samples += k;
        if (o->n_samples % O_FRAME == 0) drain_enc(o);
        pcm += (size_t)k * 2; n -= k;
    }
}

static void put_silence(GwOpus* o, int64_t n)
{
    static const int16_t zero[O_FRAME * 2] = { 0 };
    o->ct.gaps_ms += n * 1000 / O_RATE;
    while (n > 0) { int k = n > O_FRAME ? O_FRAME : (int)n; deliver(o, zero, k); n -= k; }
}

// PCM decodificado (taxa e canais da fonte) para 48 kHz estereo, por interpolacao linear.
static int convert_pcm(GwOpus* o, const int16_t* in, int n, int ch, int rate_in)
{
    if (ch < 1) ch = 1;
    if (rate_in <= 0) rate_in = O_RATE;
    int max = (int)((int64_t)n * O_RATE / rate_in) + 4;
    int16_t* b = ensure_pcm(o, max);
    if (!b) return 0;
    #define AM(k, c) ((int)(ch == 1 ? in[(k)] : in[(k) * ch + (c)]))
    if (rate_in == O_RATE)
    {
        for (int k = 0; k < n; k++) { b[2 * k] = (int16_t)AM(k, 0); b[2 * k + 1] = (int16_t)AM(k, ch > 1 ? 1 : 0); }
        return n;
    }
    double step = (double)rate_in / O_RATE;
    int w = 0;
    while (w < max)
    {
        int k = (int)o->pos; double fr = o->pos - k;
        if (k >= n) break;
        for (int c = 0; c < 2; c++)
        {
            int cc = ch > 1 ? c : 0;
            int x0 = k < 0 ? o->last_sample[c] : AM(k, cc);
            int x1 = k + 1 < n ? AM(k + 1, cc) : x0;
            b[2 * w + c] = (int16_t)(x0 + (x1 - x0) * fr);
        }
        w++;
        o->pos += step;
    }
    o->pos -= n;
    for (int c = 0; c < 2; c++) o->last_sample[c] = (int16_t)AM(n - 1, ch > 1 ? c : 0);
    #undef AM
    return w;
}

GwOpus* gw_opus_open(const MediaStreamInfo* ain, int bps)
{
    if (!ain || ain->Raw || ain->Codec != MEDIA_CODEC_AAC || !ain->Extra || ain->ExtraLen <= 0) return NULL;
    GwOpus* o = (GwOpus*)GW_CALLOC(1, sizeof(GwOpus));
    if (!o) return NULL;
    o->dec = media_decoder_open(MEDIA_CODEC_AAC);
    MediaEncoderParams ep;
    memset(&ep, 0, sizeof ep);
    ep.Codec = MEDIA_CODEC_OPUS; ep.SampleRate = O_RATE; ep.Channels = 2; ep.BitrateBps = bps > 0 ? bps : 64000;
    o->enc = media_encoder_open(&ep);
    if (o->dec)
    {
        MediaPacket cfg; memset(&cfg, 0, sizeof cfg); cfg.Data = (uint8_t*)ain->Extra; cfg.Size = ain->ExtraLen;
        if (o->dec->SendPacket(o->dec, &cfg) != 0) { o->dec->Close(o->dec); o->dec = NULL; }
    }
    if (!o->dec || !o->enc) { gw_opus_close(o); return NULL; }
    return o;
}

int gw_opus_put(GwOpus* o, const GwPacket* pkt)
{
    if (!o || !pkt || !pkt->Data || pkt->Size <= 0) return -1;
    o->ct.input++;
    if (!o->begun) { o->begun = 1; o->t0 = pkt->Pts; }
    // onde este pacote cai, em amostras de 48 kHz desde t0
    int64_t pos = (int64_t)(pkt->Pts - o->t0) * O_RATE / 1000000;
    int64_t missing = pos - o->n_samples;
    if (missing < -O_FRAME) { o->ct.repeated++; return 0; }                    // ja passou: repetido
    if (missing > O_FRAME) put_silence(o, missing);                                  // lacuna: silencio do mesmo tamanho
    MediaPacket mp; MediaFrame fr;
    memset(&mp, 0, sizeof mp);
    mp.Data = pkt->Data; mp.Size = pkt->Size; mp.Pts = mp.Dts = pkt->Pts;
    if (o->dec->SendPacket(o->dec, &mp) != 0 || o->dec->ReceiveFrame(o->dec, &fr) != 1 || !fr.Pcm || fr.PcmSamples <= 0)
    {
        o->ct.error_count++;
        put_silence(o, pkt->Dur > 0 ? (int64_t)pkt->Dur * O_RATE / 1000000 : 1024);
        return 0;
    }
    int n = convert_pcm(o, fr.Pcm, fr.PcmSamples, fr.Channels, fr.SampleRate);
    if (n > 0) deliver(o, o->buf, n);
    return 0;
}

int gw_opus_take(GwOpus* o, GwOpusPacket* out)
{
    if (!o || !out || !o->n) return 0;
    int k = o->head_idx;
    if (o->output_cap < o->queue[k].n)
    {
        GW_FREE(o->output);
        o->output = (uint8_t*)GW_ALLOC(o->queue[k].n);
        o->output_cap = o->output ? o->queue[k].n : 0;
        if (!o->output) return 0;
    }
    memcpy(o->output, o->queue[k].d, (size_t)o->queue[k].n);
    out->Data = o->output;
    out->Size = o->queue[k].n;
    out->Pts = o->t0 + (mtime_us)(o->queue[k].sample_pos * 1000000 / O_RATE);
    out->Dur = 20000;
    GW_FREE(o->queue[k].d);
    o->head_idx = (o->head_idx + 1) % O_QUEUE;
    o->n--;
    o->ct.output++;
    return 1;
}

void gw_opus_counters(const GwOpus* o, GwOpusCounters* out)
{
    if (!out) return;
    if (!o) { memset(out, 0, sizeof *out); return; }
    *out = o->ct;
}

void gw_opus_close(GwOpus* o)
{
    if (!o) return;
    for (int i = 0; i < o->n; i++) GW_FREE(o->queue[(o->head_idx + i) % O_QUEUE].d);
    if (o->dec) o->dec->Close(o->dec);
    if (o->enc) o->enc->Close(o->enc);
    GW_FREE(o->buf);
    GW_FREE(o->output);
    GW_FREE(o);
}
