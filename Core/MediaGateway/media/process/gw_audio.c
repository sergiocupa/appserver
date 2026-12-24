//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Escada de audio do HLS e do DASH. Ver gw_audio.h.

#include "gw_audio.h"
#include "media_codec.h"
#include <stdio.h>
#include <string.h>

#define GW_A_MARGIN   1.05   // AAC da fonte "cabe" na faixa: ate 5% acima do bitrate dela
#define GW_A_TRACKS  16

typedef struct
{
    GwAudioRendition  info;
    char          name[24];
    MediaEncoder* enc;        // 0 = copia
    int           lead;       // silencio posto na frente para um quadro cair exatamente em zero
    int           begun;    // ja recebeu PCM
}
Rendition;

struct GwAudio
{
    Rendition  f[GW_AUDIO_MAX_RENDITIONS]; int n;
    int    track_rendition[GW_A_TRACKS]; int n_tracks;
    MediaDecoder* dec;
    int    rate, ch;                 // PCM que os encoders recebem
    int    begun;                  // o primeiro quadro decodificado ja chegou
    int    error_count, frame_count;           // quadros da fonte que nao decodificaram / total
    double pos;                      // reamostragem: posicao fracionaria na entrada
    int16_t last_sample[2]; int has_last;     // ultima amostra da entrada anterior (reamostragem)
    int16_t* buf; int buf_cap;       // PCM convertido (canais e taxa do encoder)
    const GwFeedback* fb;
};

static int read_bits(uint32_t bits, int* p, int k) { int v = (int)((bits << *p) >> (32 - k)); *p += k; return v; }

// Taxa e canais de SAIDA do decoder, lidos do AudioSpecificConfig: com SBR explicito (tipo 5
// ou 29) a taxa e a da extensao. 0 = nao leu.
static void asc_output(const uint8_t* a, int n, int* rate, int* ch)
{
    static const int AAC_RATES[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
    *rate = 0; *ch = 0;
    if (!a || n < 2) return;
    uint32_t bits = ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) | ((uint32_t)(n > 2 ? a[2] : 0) << 8) | (n > 3 ? a[3] : 0);
    int p = 0;
    int aot = read_bits(bits, &p, 5); if (aot == 31) aot = 32 + read_bits(bits, &p, 6);
    int fi = read_bits(bits, &p, 4); if (fi == 15) return;   // taxa explicita de 24 bits: nao cabe aqui
    int cc = read_bits(bits, &p, 4);
    int rate_hz = fi < 13 ? AAC_RATES[fi] : 0;
    if ((aot == 5 || aot == 29) && p + 4 <= 32) { int ei = read_bits(bits, &p, 4); if (ei < 13) rate_hz = AAC_RATES[ei]; }
    *rate = rate_hz; *ch = (cc >= 1 && cc <= 7) ? cc : 0;
}

static int aot_of(const uint8_t* a, int n)
{
    if (!a || n < 1) return 0;
    int aot = a[0] >> 3;
    if (aot == 31 && n >= 2) aot = 32 + (((a[0] & 7) << 3) | (a[1] >> 5));
    return aot;
}

static MediaEncoder* open_enc(int aot, int bps, int rate, int ch)
{
    MediaEncoderParams ep; GW_ZERO(&ep, sizeof(ep));
    ep.Codec = MEDIA_CODEC_AAC; ep.SampleRate = rate; ep.Channels = ch; ep.BitrateBps = bps; ep.AudioProfile = aot;
    return media_encoder_open(&ep);
}

static void rendition_copy(GwAudio* a, Rendition* f, const MediaStreamInfo* ain, int bps, const char* name)
{
    snprintf(f->name, sizeof(f->name), "%s", name);
    f->info.Copy = 1; f->info.Bps = bps;
    f->info.SampleRate = ain->SampleRate; f->info.Channels = ain->Channels;
    f->info.Asc = ain->Extra; f->info.AscLen = ain->ExtraLen; f->info.Aot = aot_of(ain->Extra, ain->ExtraLen);
    f->info.Name = f->name; f->enc = 0;
    (void)a;
}

static int rendition_encode(GwAudio* a, Rendition* f, int aot, int bps, const char* name)
{
    MediaEncoder* e = open_enc(aot, bps, a->rate, a->ch);
    if (!e && aot == 5) { e = open_enc(2, bps, a->rate, a->ch); aot = 2; name = "audio-lo"; }   // sem HE-AAC nesta taxa: AAC-LC no mesmo bitrate
    if (!e || !e->Extra || e->ExtraLen <= 0 || e->FrameSamples <= 0) { if (e) e->Close(e); return 0; }
    snprintf(f->name, sizeof(f->name), "%s", name);
    f->enc = e;
    f->info.Copy = 0; f->info.Bps = bps; f->info.Aot = aot_of(e->Extra, e->ExtraLen);
    f->info.SampleRate = a->rate; f->info.Channels = a->ch;
    f->info.Asc = e->Extra; f->info.AscLen = e->ExtraLen; f->info.Name = f->name;
    // o pacote k cobre a entrada a partir de k*quadro - atraso: com 'lead' amostras de silencio na
    // frente, o pacote (atraso + lead)/quadro comeca exatamente no zero da apresentacao
    f->lead = (e->FrameSamples - e->DelaySamples % e->FrameSamples) % e->FrameSamples;
    return 1;
}

GwAudio* gw_audio_open(const MediaStreamInfo* ain, const MediaProfile* p, const int* sides, int nrend, const GwFeedback* fb)
{
    if (!ain || ain->Raw || !p) return 0;
    // Opus (WebM enviado pela pagina, pendencia 3.3): nao ha copia possivel -- os segmentos levam
    // AAC --, entao toda faixa e recodificada do Opus decodificado. O OpusHead (Extra) e opcional.
    int opus = ain->Codec == MEDIA_CODEC_OPUS;
    if (!opus && (ain->Codec != MEDIA_CODEC_AAC || !ain->Extra || ain->ExtraLen <= 0)) return 0;
    GwAudio* a = (GwAudio*)GW_CALLOC(1, sizeof(GwAudio));
    if (!a) return 0;
    a->fb = fb;
    a->n_tracks = nrend < GW_A_TRACKS ? (nrend > 0 ? nrend : 0) : GW_A_TRACKS;

    int has_ladder = p->AudioMainBps > 0, with_low = has_ladder && p->AudioLowBps > 0 && p->AudioLowSide > 0;
    int high_bps_on = 0, low_on = 0;
    for (int r = 0; r < a->n_tracks; r++) { if (with_low && sides && sides[r] <= p->AudioLowSide) low_on = 1; else high_bps_on = 1; }
    if (a->n_tracks == 0) high_bps_on = 1;
    int src = p->AudioSourceBps;
    int copy_high  = !opus && (!has_ladder || (src > 0 && src <= p->AudioMainBps * GW_A_MARGIN));
    int copy_low = !opus && with_low && src > 0 && src <= p->AudioLowBps * GW_A_MARGIN;
    if (high_bps_on && low_on && copy_high && copy_low) { low_on = 0; copy_high = 1; }   // a mesma copia nas duas: uma faixa
    if (!high_bps_on && low_on && copy_low) { high_bps_on = 1; low_on = 0; copy_high = 1; }      // so pistas baixas, fonte leve: a copia

    // PCM dos encoders: a taxa de saida do decoder (do AudioSpecificConfig), no maximo estereo.
    // Opus sai sempre a 48 kHz; os canais vem do OpusHead (byte 9), ou do que a fonte declarou.
    if (opus)
    {
        a->rate = 48000;
        a->ch = (ain->Extra && ain->ExtraLen >= 19 && !memcmp(ain->Extra, "OpusHead", 8)) ? ain->Extra[9] : ain->Channels;
    }
    else asc_output(ain->Extra, ain->ExtraLen, &a->rate, &a->ch);
    if (a->rate <= 0) a->rate = ain->SampleRate > 0 ? ain->SampleRate : 48000;
    if (a->ch <= 0) a->ch = ain->Channels > 0 ? ain->Channels : 2;
    if (a->ch > 2) a->ch = 2;

    int needs_dec = (high_bps_on && !copy_high) || (low_on && !copy_low);
    if (needs_dec) a->dec = media_decoder_open(opus ? MEDIA_CODEC_OPUS : MEDIA_CODEC_AAC);
    if (a->dec && ain->Extra && ain->ExtraLen > 0)
    {
        MediaPacket cfg; GW_ZERO(&cfg, sizeof(cfg)); cfg.Data = (uint8_t*)ain->Extra; cfg.Size = ain->ExtraLen;
        if (a->dec->SendPacket(a->dec, &cfg) != 0) { a->dec->Close(a->dec); a->dec = 0; }
    }
    if (opus && !a->dec)
    {
        const char* why = media_codec_missing(MEDIA_CODEC_OPUS);
        gw_warning(fb, why[0] ? "gateway: the Opus codec is not available on the server; no audio output." : "gateway: no Opus decoder (or Opus with more than two channels); no audio output.");
        GW_FREE(a); return 0;
    }
    if (needs_dec && !a->dec)
    {
        gw_warning(fb, "gateway: no AAC decoder for the source; original audio is copied to a single track.");
        high_bps_on = 1; low_on = 0; copy_high = 1;
    }

    int ia = -1, ib = -1;
    if (high_bps_on)
    {
        Rendition* f = &a->f[a->n];
        int high_bps = p->AudioMainBps > 0 ? p->AudioMainBps : 128000;
        if (opus)
        {
            if (!rendition_encode(a, f, 2, high_bps, "audio")) { gw_warning(fb, "gateway: no AAC encoder; no audio output."); gw_audio_close(a); return 0; }
        }
        else if (copy_high || !a->dec || !rendition_encode(a, f, 2, p->AudioMainBps, "audio"))
        {
            if (!copy_high) gw_warning(fb, "gateway: no AAC encoder; original audio is copied to the main track.");
            rendition_copy(a, f, ain, src, "audio");
        }
        ia = a->n++;
    }
    if (low_on)
    {
        Rendition* f = &a->f[a->n];
        int ok = copy_low ? (rendition_copy(a, f, ain, src, "audio"), 1) : (a->dec && rendition_encode(a, f, 5, p->AudioLowBps, "audio-he"));
        if (ok) ib = a->n++;
        else if (ia < 0 && !opus) { rendition_copy(a, &a->f[a->n], ain, src, "audio"); ia = a->n++; }   // nem a baixa abriu: a copia serve todas
        else if (ia < 0 && rendition_encode(a, &a->f[a->n], 2, p->AudioLowBps, "audio")) ia = a->n++;   // Opus: AAC-LC no lugar
    }
    if (ib >= 0 && ia < 0) { ia = ib; }   // so pistas baixas
    for (int r = 0; r < a->n_tracks; r++)
        a->track_rendition[r] = (ib >= 0 && with_low && sides && sides[r] <= p->AudioLowSide) ? ib : ia;
    if (a->n == 0) { gw_audio_close(a); return 0; }
    return a;
}

int gw_audio_renditions(const GwAudio* a) { return a ? a->n : 0; }
const GwAudioRendition* gw_audio_rendition(const GwAudio* a, int i) { return (a && i >= 0 && i < a->n) ? &a->f[i].info : 0; }
int gw_audio_of_track(const GwAudio* a, int r) { return (a && r >= 0 && r < a->n_tracks) ? a->track_rendition[r] : 0; }

// Puxa o que o encoder tiver pronto e entrega, no tempo da apresentacao (us).
static void drain_enc(GwAudio* a, int i, GwAudioOutFn out, void* user)
{
    Rendition* f = &a->f[i]; MediaPacket mp;
    while (f->enc->ReceivePacket(f->enc, &mp) == 1)
    {
        int64_t ap = mp.Pts - f->lead;   // amostras na apresentacao (o silencio da frente sai)
        if (ap < 0) continue;            // pre-rolo do encoder e o silencio de alinhamento
        GwPacket gp; GW_ZERO(&gp, sizeof(gp));
        gp.Stream = i; gp.Data = mp.Data; gp.Size = mp.Size; gp.KeyFrame = 1;
        gp.Pts = gp.Dts = (mtime_us)(ap * 1000000 / a->rate);
        gp.Dur = (mtime_us)((int64_t)f->enc->FrameSamples * 1000000 / a->rate);
        out(user, i, &gp);
    }
}

static void send_pcm(GwAudio* a, int i, const int16_t* pcm, int n, GwAudioOutFn out, void* user)
{
    MediaFrame mf; GW_ZERO(&mf, sizeof(mf));
    mf.Kind = MEDIA_KIND_AUDIO; mf.SampleRate = a->rate; mf.Channels = a->ch; mf.Pcm = (int16_t*)pcm; mf.PcmSamples = n;
    a->f[i].enc->SendFrame(a->f[i].enc, &mf);
    drain_enc(a, i, out, user);
}

static int16_t* ensure_pcm(GwAudio* a, int n_samples)
{
    int n = n_samples * a->ch;
    if (n > a->buf_cap)
    {
        int16_t* b = (int16_t*)GW_ALLOC((size_t)n * 2 * sizeof(int16_t));
        if (!b) return 0;
        GW_FREE(a->buf); a->buf = b; a->buf_cap = n * 2;
    }
    return a->buf;
}

// Silencio de 'n' amostras para todas as faixas recodificadas, em pedacos.
static void put_silence(GwAudio* a, int i, int64_t n, GwAudioOutFn out, void* user)
{
    int16_t* z = ensure_pcm(a, 2048); if (!z) return;
    GW_ZERO(z, (size_t)2048 * a->ch * sizeof(int16_t));
    while (n > 0) { int k = n > 2048 ? 2048 : (int)n; send_pcm(a, i, z, k, out, user); n -= k; }
}

// PCM decodificado (taxa e canais do decoder) para o formato dos encoders: mistura ou duplica
// canais e, se a taxa nao bate (fonte com SBR implicito, por exemplo), reamostra por interpolacao
// linear. Devolve as amostras por canal escritas em a->buf.
static int convert_pcm(GwAudio* a, const int16_t* in, int n, int ch_in, int rate_in)
{
    if (ch_in <= 0) ch_in = a->ch;
    if (rate_in <= 0) rate_in = a->rate;
    int max = rate_in == a->rate ? n : (int)((int64_t)n * a->rate / rate_in) + 4;
    int16_t* o = ensure_pcm(a, max); if (!o) return 0;
    #define SAMPLE_AT(k, c) ((int)(ch_in == 1 ? in[(k)] : (a->ch == 1 ? (in[(k) * ch_in] + in[(k) * ch_in + 1]) / 2 : in[(k) * ch_in + (c)])))
    if (rate_in == a->rate)
    {
        for (int k = 0; k < n; k++) for (int c = 0; c < a->ch; c++) o[k * a->ch + c] = (int16_t)SAMPLE_AT(k, c);
        return n;
    }
    double step = (double)rate_in / a->rate; int w = 0;
    while (w < max)
    {
        int k = (int)a->pos; double fr = a->pos - k;
        if (k >= n - 1 + 1) break;
        for (int c = 0; c < a->ch; c++)
        {
            int x0 = k < 0 ? a->last_sample[c] : SAMPLE_AT(k, c);
            int x1 = (k + 1 < n) ? SAMPLE_AT(k + 1, c) : x0;
            o[w * a->ch + c] = (int16_t)(x0 + (x1 - x0) * fr);
        }
        w++; a->pos += step;
        if ((int)a->pos >= n) break;
    }
    a->pos -= n;   // posicao relativa a proxima entrada
    for (int c = 0; c < a->ch; c++) a->last_sample[c] = (int16_t)SAMPLE_AT(n - 1, c);
    #undef SAMPLE_AT
    return w;
}

void gw_audio_write(GwAudio* a, const GwPacket* pkt, GwAudioOutFn out, void* user)
{
    if (!a || !pkt || pkt->Size <= 0 || !out) return;
    for (int i = 0; i < a->n; i++) if (a->f[i].info.Copy) out(user, i, pkt);
    if (!a->dec) return;

    MediaPacket mp; MediaFrame fr; int has_frame = 0;
    GW_ZERO(&mp, sizeof(mp)); mp.Data = pkt->Data; mp.Size = pkt->Size; mp.Pts = mp.Dts = pkt->Pts;
    a->frame_count++;
    if (a->dec->SendPacket(a->dec, &mp) == 0 && a->dec->ReceiveFrame(a->dec, &fr) == 1 && fr.Pcm && fr.PcmSamples > 0) has_frame = 1;
    if (!a->begun)
    {
        // a faixa comeca no zero da apresentacao: silencio de alinhamento + o atraso do audio na fonte
        a->begun = 1;
        int64_t delay_samples = pkt->Pts > 0 ? (int64_t)(pkt->Pts * a->rate / 1000000) : 0;
        for (int i = 0; i < a->n; i++) if (a->f[i].enc) put_silence(a, i, a->f[i].lead + delay_samples, out, user);
    }
    int n;
    if (has_frame) n = convert_pcm(a, fr.Pcm, fr.PcmSamples, fr.Channels, fr.SampleRate);
    else
    {
        // quadro que nao decodificou: silencio da mesma duracao, para a linha do tempo nao andar
        a->error_count++;
        n = pkt->Dur > 0 ? (int)(pkt->Dur * a->rate / 1000000) : 1024;
        int16_t* z = ensure_pcm(a, n); if (!z) return;
        GW_ZERO(z, (size_t)n * a->ch * sizeof(int16_t));
    }
    for (int i = 0; i < a->n; i++) if (a->f[i].enc && n > 0) send_pcm(a, i, a->buf, n, out, user);
}

void gw_audio_end(GwAudio* a, GwAudioOutFn out, void* user)
{
    if (!a || !out) return;
    for (int i = 0; i < a->n; i++)
        if (a->f[i].enc) { a->f[i].enc->SendFrame(a->f[i].enc, 0); drain_enc(a, i, out, user); }
    if (a->error_count > 0)
    {
        char m[200];
        snprintf(m, sizeof(m), "gateway: %d of %d source audio frames failed to decode and became silence.", a->error_count, a->frame_count);
        gw_warning(a->fb, m);
    }
}

void gw_audio_close(GwAudio* a)
{
    if (!a) return;
    for (int i = 0; i < a->n; i++) if (a->f[i].enc) a->f[i].enc->Close(a->f[i].enc);
    if (a->dec) a->dec->Close(a->dec);
    GW_FREE(a->buf);
    GW_FREE(a);
}
