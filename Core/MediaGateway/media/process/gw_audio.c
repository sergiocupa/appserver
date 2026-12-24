//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Escada de audio do HLS e do DASH. Ver gw_audio.h.

#include "gw_audio.h"
#include "media_codec.h"
#include <stdio.h>
#include <string.h>

#define GW_A_FOLGA   1.05   // AAC da fonte "cabe" na faixa: ate 5% acima do bitrate dela
#define GW_A_PISTAS  16

typedef struct
{
    GwAudioFaixa  info;
    char          nome[24];
    MediaEncoder* enc;        // 0 = copia
    int           lead;       // silencio posto na frente para um quadro cair exatamente em zero
    int           comecou;    // ja recebeu PCM
}
Faixa;

struct GwAudio
{
    Faixa  f[GW_AUDIO_MAX_FAIXAS]; int n;
    int    pista[GW_A_PISTAS]; int npistas;
    MediaDecoder* dec;
    int    rate, ch;                 // PCM que os encoders recebem
    int    comecou;                  // o primeiro quadro decodificado ja chegou
    int    erros, quadros;           // quadros da fonte que nao decodificaram / total
    double pos;                      // reamostragem: posicao fracionaria na entrada
    int16_t ult[2]; int tem_ult;     // ultima amostra da entrada anterior (reamostragem)
    int16_t* buf; int buf_cap;       // PCM convertido (canais e taxa do encoder)
    const GwFeedback* fb;
};

static int le_bits(uint32_t bits, int* p, int k) { int v = (int)((bits << *p) >> (32 - k)); *p += k; return v; }

// Taxa e canais de SAIDA do decoder, lidos do AudioSpecificConfig: com SBR explicito (tipo 5
// ou 29) a taxa e a da extensao. 0 = nao leu.
static void asc_saida(const uint8_t* a, int n, int* rate, int* ch)
{
    static const int TAXA[13] = { 96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350 };
    *rate = 0; *ch = 0;
    if (!a || n < 2) return;
    uint32_t bits = ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) | ((uint32_t)(n > 2 ? a[2] : 0) << 8) | (n > 3 ? a[3] : 0);
    int p = 0;
    int aot = le_bits(bits, &p, 5); if (aot == 31) aot = 32 + le_bits(bits, &p, 6);
    int fi = le_bits(bits, &p, 4); if (fi == 15) return;   // taxa explicita de 24 bits: nao cabe aqui
    int cc = le_bits(bits, &p, 4);
    int taxa = fi < 13 ? TAXA[fi] : 0;
    if ((aot == 5 || aot == 29) && p + 4 <= 32) { int ei = le_bits(bits, &p, 4); if (ei < 13) taxa = TAXA[ei]; }
    *rate = taxa; *ch = (cc >= 1 && cc <= 7) ? cc : 0;
}

static int aot_de(const uint8_t* a, int n)
{
    if (!a || n < 1) return 0;
    int aot = a[0] >> 3;
    if (aot == 31 && n >= 2) aot = 32 + (((a[0] & 7) << 3) | (a[1] >> 5));
    return aot;
}

static MediaEncoder* abre_enc(int aot, int bps, int rate, int ch)
{
    MediaEncoderParams ep; GW_ZERO(&ep, sizeof(ep));
    ep.Codec = MEDIA_CODEC_AAC; ep.SampleRate = rate; ep.Channels = ch; ep.BitrateBps = bps; ep.AudioProfile = aot;
    return media_encoder_open(&ep);
}

static void faixa_copia(GwAudio* a, Faixa* f, const MediaStreamInfo* ain, int bps, const char* nome)
{
    snprintf(f->nome, sizeof(f->nome), "%s", nome);
    f->info.Copia = 1; f->info.Bps = bps;
    f->info.SampleRate = ain->SampleRate; f->info.Channels = ain->Channels;
    f->info.Asc = ain->Extra; f->info.AscLen = ain->ExtraLen; f->info.Aot = aot_de(ain->Extra, ain->ExtraLen);
    f->info.Name = f->nome; f->enc = 0;
    (void)a;
}

static int faixa_enc(GwAudio* a, Faixa* f, int aot, int bps, const char* nome)
{
    MediaEncoder* e = abre_enc(aot, bps, a->rate, a->ch);
    if (!e && aot == 5) { e = abre_enc(2, bps, a->rate, a->ch); aot = 2; nome = "audio-lo"; }   // sem HE-AAC nesta taxa: AAC-LC no mesmo bitrate
    if (!e || !e->Extra || e->ExtraLen <= 0 || e->FrameSamples <= 0) { if (e) e->Close(e); return 0; }
    snprintf(f->nome, sizeof(f->nome), "%s", nome);
    f->enc = e;
    f->info.Copia = 0; f->info.Bps = bps; f->info.Aot = aot_de(e->Extra, e->ExtraLen);
    f->info.SampleRate = a->rate; f->info.Channels = a->ch;
    f->info.Asc = e->Extra; f->info.AscLen = e->ExtraLen; f->info.Name = f->nome;
    // o pacote k cobre a entrada a partir de k*quadro - atraso: com 'lead' amostras de silencio na
    // frente, o pacote (atraso + lead)/quadro comeca exatamente no zero da apresentacao
    f->lead = (e->FrameSamples - e->DelaySamples % e->FrameSamples) % e->FrameSamples;
    return 1;
}

GwAudio* gw_audio_open(const MediaStreamInfo* ain, const MediaProfile* p, const int* lados, int nrend, const GwFeedback* fb)
{
    if (!ain || ain->Raw || ain->Codec != MEDIA_CODEC_AAC || !ain->Extra || ain->ExtraLen <= 0 || !p) return 0;
    GwAudio* a = (GwAudio*)GW_CALLOC(1, sizeof(GwAudio));
    if (!a) return 0;
    a->fb = fb;
    a->npistas = nrend < GW_A_PISTAS ? (nrend > 0 ? nrend : 0) : GW_A_PISTAS;

    int escada = p->AudioMainBps > 0, com_baixa = escada && p->AudioLowBps > 0 && p->AudioLowSide > 0;
    int alto = 0, baixo = 0;
    for (int r = 0; r < a->npistas; r++) { if (com_baixa && lados && lados[r] <= p->AudioLowSide) baixo = 1; else alto = 1; }
    if (a->npistas == 0) alto = 1;
    int src = p->AudioSourceBps;
    int copia_alto  = !escada || (src > 0 && src <= p->AudioMainBps * GW_A_FOLGA);
    int copia_baixo = com_baixa && src > 0 && src <= p->AudioLowBps * GW_A_FOLGA;
    if (alto && baixo && copia_alto && copia_baixo) { baixo = 0; copia_alto = 1; }   // a mesma copia nas duas: uma faixa
    if (!alto && baixo && copia_baixo) { alto = 1; baixo = 0; copia_alto = 1; }      // so pistas baixas, fonte leve: a copia

    // PCM dos encoders: a taxa de saida do decoder (do AudioSpecificConfig), no maximo estereo
    asc_saida(ain->Extra, ain->ExtraLen, &a->rate, &a->ch);
    if (a->rate <= 0) a->rate = ain->SampleRate > 0 ? ain->SampleRate : 48000;
    if (a->ch <= 0) a->ch = ain->Channels > 0 ? ain->Channels : 2;
    if (a->ch > 2) a->ch = 2;

    int precisa_dec = (alto && !copia_alto) || (baixo && !copia_baixo);
    if (precisa_dec) a->dec = media_decoder_open(MEDIA_CODEC_AAC);
    if (a->dec)
    {
        MediaPacket cfg; GW_ZERO(&cfg, sizeof(cfg)); cfg.Data = (uint8_t*)ain->Extra; cfg.Size = ain->ExtraLen;
        if (a->dec->SendPacket(a->dec, &cfg) != 0) { a->dec->Close(a->dec); a->dec = 0; }
    }
    if (precisa_dec && !a->dec)
    {
        gw_warning(fb, "gateway: sem decoder de AAC para a fonte; o audio original segue copiado numa faixa so.");
        alto = 1; baixo = 0; copia_alto = 1;
    }

    int ia = -1, ib = -1;
    if (alto)
    {
        Faixa* f = &a->f[a->n];
        if (copia_alto || !a->dec || !faixa_enc(a, f, 2, p->AudioMainBps, "audio"))
        {
            if (!copia_alto) gw_warning(fb, "gateway: sem encoder de AAC; o audio original segue copiado na faixa principal.");
            faixa_copia(a, f, ain, src, "audio");
        }
        ia = a->n++;
    }
    if (baixo)
    {
        Faixa* f = &a->f[a->n];
        int ok = copia_baixo ? (faixa_copia(a, f, ain, src, "audio"), 1) : (a->dec && faixa_enc(a, f, 5, p->AudioLowBps, "audio-he"));
        if (ok) ib = a->n++;
        else if (ia < 0) { faixa_copia(a, &a->f[a->n], ain, src, "audio"); ia = a->n++; }   // nem a baixa abriu: a copia serve todas
    }
    if (ib >= 0 && ia < 0) { ia = ib; }   // so pistas baixas
    for (int r = 0; r < a->npistas; r++)
        a->pista[r] = (ib >= 0 && com_baixa && lados && lados[r] <= p->AudioLowSide) ? ib : ia;
    if (a->n == 0) { gw_audio_close(a); return 0; }
    return a;
}

int gw_audio_faixas(const GwAudio* a) { return a ? a->n : 0; }
const GwAudioFaixa* gw_audio_faixa(const GwAudio* a, int i) { return (a && i >= 0 && i < a->n) ? &a->f[i].info : 0; }
int gw_audio_da_pista(const GwAudio* a, int r) { return (a && r >= 0 && r < a->npistas) ? a->pista[r] : 0; }

// Puxa o que o encoder tiver pronto e entrega, no tempo da apresentacao (us).
static void drena(GwAudio* a, int i, GwAudioSaida out, void* user)
{
    Faixa* f = &a->f[i]; MediaPacket mp;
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

static void envia(GwAudio* a, int i, const int16_t* pcm, int n, GwAudioSaida out, void* user)
{
    MediaFrame mf; GW_ZERO(&mf, sizeof(mf));
    mf.Kind = MEDIA_KIND_AUDIO; mf.SampleRate = a->rate; mf.Channels = a->ch; mf.Pcm = (int16_t*)pcm; mf.PcmSamples = n;
    a->f[i].enc->SendFrame(a->f[i].enc, &mf);
    drena(a, i, out, user);
}

static int16_t* garante(GwAudio* a, int amostras)
{
    int n = amostras * a->ch;
    if (n > a->buf_cap)
    {
        int16_t* b = (int16_t*)GW_ALLOC((size_t)n * 2 * sizeof(int16_t));
        if (!b) return 0;
        GW_FREE(a->buf); a->buf = b; a->buf_cap = n * 2;
    }
    return a->buf;
}

// Silencio de 'n' amostras para todas as faixas recodificadas, em pedacos.
static void silencio(GwAudio* a, int i, int64_t n, GwAudioSaida out, void* user)
{
    int16_t* z = garante(a, 2048); if (!z) return;
    GW_ZERO(z, (size_t)2048 * a->ch * sizeof(int16_t));
    while (n > 0) { int k = n > 2048 ? 2048 : (int)n; envia(a, i, z, k, out, user); n -= k; }
}

// PCM decodificado (taxa e canais do decoder) para o formato dos encoders: mistura ou duplica
// canais e, se a taxa nao bate (fonte com SBR implicito, por exemplo), reamostra por interpolacao
// linear. Devolve as amostras por canal escritas em a->buf.
static int converte(GwAudio* a, const int16_t* in, int n, int ch_in, int rate_in)
{
    if (ch_in <= 0) ch_in = a->ch;
    if (rate_in <= 0) rate_in = a->rate;
    int max = rate_in == a->rate ? n : (int)((int64_t)n * a->rate / rate_in) + 4;
    int16_t* o = garante(a, max); if (!o) return 0;
    #define AMOSTRA(k, c) ((int)(ch_in == 1 ? in[(k)] : (a->ch == 1 ? (in[(k) * ch_in] + in[(k) * ch_in + 1]) / 2 : in[(k) * ch_in + (c)])))
    if (rate_in == a->rate)
    {
        for (int k = 0; k < n; k++) for (int c = 0; c < a->ch; c++) o[k * a->ch + c] = (int16_t)AMOSTRA(k, c);
        return n;
    }
    double passo = (double)rate_in / a->rate; int w = 0;
    while (w < max)
    {
        int k = (int)a->pos; double fr = a->pos - k;
        if (k >= n - 1 + 1) break;
        for (int c = 0; c < a->ch; c++)
        {
            int x0 = k < 0 ? a->ult[c] : AMOSTRA(k, c);
            int x1 = (k + 1 < n) ? AMOSTRA(k + 1, c) : x0;
            o[w * a->ch + c] = (int16_t)(x0 + (x1 - x0) * fr);
        }
        w++; a->pos += passo;
        if ((int)a->pos >= n) break;
    }
    a->pos -= n;   // posicao relativa a proxima entrada
    for (int c = 0; c < a->ch; c++) a->ult[c] = (int16_t)AMOSTRA(n - 1, c);
    #undef AMOSTRA
    return w;
}

void gw_audio_write(GwAudio* a, const GwPacket* pkt, GwAudioSaida out, void* user)
{
    if (!a || !pkt || pkt->Size <= 0 || !out) return;
    for (int i = 0; i < a->n; i++) if (a->f[i].info.Copia) out(user, i, pkt);
    if (!a->dec) return;

    MediaPacket mp; MediaFrame fr; int tem = 0;
    GW_ZERO(&mp, sizeof(mp)); mp.Data = pkt->Data; mp.Size = pkt->Size; mp.Pts = mp.Dts = pkt->Pts;
    a->quadros++;
    if (a->dec->SendPacket(a->dec, &mp) == 0 && a->dec->ReceiveFrame(a->dec, &fr) == 1 && fr.Pcm && fr.PcmSamples > 0) tem = 1;
    if (!a->comecou)
    {
        // a faixa comeca no zero da apresentacao: silencio de alinhamento + o atraso do audio na fonte
        a->comecou = 1;
        int64_t atraso = pkt->Pts > 0 ? (int64_t)(pkt->Pts * a->rate / 1000000) : 0;
        for (int i = 0; i < a->n; i++) if (a->f[i].enc) silencio(a, i, a->f[i].lead + atraso, out, user);
    }
    int n;
    if (tem) n = converte(a, fr.Pcm, fr.PcmSamples, fr.Channels, fr.SampleRate);
    else
    {
        // quadro que nao decodificou: silencio da mesma duracao, para a linha do tempo nao andar
        a->erros++;
        n = pkt->Dur > 0 ? (int)(pkt->Dur * a->rate / 1000000) : 1024;
        int16_t* z = garante(a, n); if (!z) return;
        GW_ZERO(z, (size_t)n * a->ch * sizeof(int16_t));
    }
    for (int i = 0; i < a->n; i++) if (a->f[i].enc && n > 0) envia(a, i, a->buf, n, out, user);
}

void gw_audio_fim(GwAudio* a, GwAudioSaida out, void* user)
{
    if (!a || !out) return;
    for (int i = 0; i < a->n; i++)
        if (a->f[i].enc) { a->f[i].enc->SendFrame(a->f[i].enc, 0); drena(a, i, out, user); }
    if (a->erros > 0)
    {
        char m[200];
        snprintf(m, sizeof(m), "gateway: %d de %d quadros de audio da fonte nao decodificaram e sairam em silencio.", a->erros, a->quadros);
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
