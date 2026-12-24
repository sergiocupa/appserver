//  Encoder e decoder de AAC (RELEASE.html, item 2.2.3): o plugin codec_aac sobre o fdk-aac.
//
//  Ida e volta: 2 s de estereo a 48 kHz -- uma varredura de 200 Hz a 4 kHz na esquerda e a
//  contraria na direita -- codificados em AAC-LC a 128 kbps e em HE-AAC a 64 kbps e decodificados
//  de volta pelo mesmo plugin. Varredura, e nao tom puro: um tom se repete a cada periodo, e a
//  busca do alinhamento acharia qualquer multiplo dele.
//
//  O teste confere o que a escada de audio usa: o AudioSpecificConfig (vai no init do segmento),
//  o tamanho do quadro, o bitrate, e o TEMPO dos pacotes. Eles saem com o atraso do encoder ja
//  descontado, entao o audio decodificado, posto no tempo de cada pacote, tem de cair em cima da
//  entrada (no maximo 2 amostras de diferenca na correlacao). Um atraso mal descontado deixaria o
//  audio da escada fora de sincronia com o video. Foi este caso que achou os dois atrasos que o
//  decoder do fdk-aac poe por padrao (limitador e ocultacao de erro: 1744 amostras, 36 ms), hoje
//  desligados no plugin (ver codec_aac.c).

#include "tests.h"
#include "media_codec.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AAC_RATE   48000
#define AAC_N      (AAC_RATE * 2)                // amostras por canal da entrada (2 s)
#define PI_        3.14159265358979323846

static void scans(int16_t* pcm)
{
    double fase_e = 0, fase_d = 0;
    for (int i = 0; i < AAC_N; i++)
    {
        double t = (double)i / AAC_N, fe = 200.0 + 3800.0 * t, fd = 4000.0 - 3800.0 * t;
        fase_e += 2.0 * PI_ * fe / AAC_RATE; fase_d += 2.0 * PI_ * fd / AAC_RATE;
        pcm[2 * i]     = (int16_t)(12000.0 * sin(fase_e));
        pcm[2 * i + 1] = (int16_t)(12000.0 * sin(fase_d));
    }
}

// Correlacao entre a entrada e a saida deslocada de 'lag' amostras, no trecho do meio (canal c).
static double correlation(const int16_t* a, const float* b, int c, int lag)
{
    double s = 0, ea = 0, eb = 0;
    for (int i = AAC_RATE / 4; i < AAC_N - AAC_RATE / 4; i++)
    {
        int j = i + lag; if (j < 0 || j >= AAC_N) continue;
        double x = a[2 * i + c], y = b[2 * j + c];
        s += x * y; ea += x * x; eb += y * y;
    }
    return (ea > 0 && eb > 0) ? s / sqrt(ea * eb) : 0;
}

// SNR no alinhamento dado. A qualidade e medida no MELHOR alinhamento (o desvio dele tem assert
// proprio): o HE-AAC cai a 1 amostra, e na varredura de 4 kHz uma amostra sao 30 graus de fase,
// que derrubariam o SNR sem dizer nada da qualidade.
static double snr_db(const int16_t* a, const float* b, int c, int lag)
{
    double signal_flag = 0, ruido = 0;
    for (int i = AAC_RATE / 4; i < AAC_N - AAC_RATE / 4; i++)
    { int j = i + lag; double x = a[2 * i + c], d = x - ((j >= 0 && j < AAC_N) ? b[2 * j + c] : 0); signal_flag += x * x; ruido += d * d; }
    return ruido > 0 ? 10.0 * log10(signal_flag / ruido) : 200.0;
}

typedef struct
{
    int opened_enc, opened_dec, accepted_asc, asc_len, aot, frame, delay;
    int packets, failure_dec, failure_enc, rate_dec, channels_dec, best_lag;
    long long bytes;
    double kbps, cl, cr, s0, s1;
}
ThereReturn;

// Codifica, decodifica e mede. Fecha tudo antes de voltar: quem confere e o chamador (um assert
// no meio deixaria o modulo "em uso" para os casos seguintes).
static void round_trip_measure(int profile, int bps, ThereReturn* m)
{
    MediaEncoderParams ep; MediaEncoder* e; MediaDecoder* d = 0; MediaFrame f; MediaPacket p, cfg;
    int16_t* pcm = (int16_t*)malloc(sizeof(int16_t) * 2 * AAC_N);
    float*   output = (float*)calloc((size_t)2 * AAC_N, sizeof(float));
    uint8_t asc[64]; int i; double best = -2;

    memset(m, 0, sizeof(*m));
    if (!pcm || !output) { free(pcm); free(output); return; }
    scans(pcm);
    memset(&ep, 0, sizeof(ep));
    ep.Codec = MEDIA_CODEC_AAC; ep.SampleRate = AAC_RATE; ep.Channels = 2; ep.BitrateBps = bps; ep.AudioProfile = profile;
    e = media_encoder_open(&ep);
    if (e)
    {
        m->opened_enc = 1;
        m->asc_len = e->ExtraLen; m->frame = e->FrameSamples; m->delay = e->DelaySamples;
        if (e->Extra && e->ExtraLen >= 2 && e->ExtraLen <= 64) { memcpy(asc, e->Extra, (size_t)e->ExtraLen); m->aot = asc[0] >> 3; }
        d = media_decoder_open(MEDIA_CODEC_AAC);
    }
    if (d)
    {
        m->opened_dec = 1;
        memset(&cfg, 0, sizeof(cfg)); cfg.Data = asc; cfg.Size = m->asc_len;
        m->accepted_asc = m->aot > 0 && d->SendPacket(d, &cfg) == 0;
    }
    // a entrada vai em pedacos de 1000 amostras (nao bate com o quadro), e no fim o encoder esvazia
    for (i = 0; m->accepted_asc && i <= AAC_N; i += 1000)
    {
        int n = AAC_N - i < 1000 ? AAC_N - i : 1000;
        if (n > 0)
        {
            memset(&f, 0, sizeof(f)); f.Kind = MEDIA_KIND_AUDIO; f.SampleRate = AAC_RATE; f.Channels = 2; f.Pcm = pcm + 2 * i; f.PcmSamples = n;
            if (e->SendFrame(e, &f) != 0) m->failure_enc++;
        }
        else e->SendFrame(e, 0);
        while (e->ReceivePacket(e, &p) == 1)
        {
            MediaPacket q; MediaFrame o;
            m->bytes += p.Size; m->packets++;
            memset(&q, 0, sizeof(q)); q.Data = p.Data; q.Size = p.Size; q.Pts = p.Pts;
            if (d->SendPacket(d, &q) != 0) { m->failure_dec++; continue; }
            if (d->ReceiveFrame(d, &o) == 1)
            {
                m->rate_dec = o.SampleRate; m->channels_dec = o.Channels;
                for (int k = 0; k < o.PcmSamples && o.Channels == 2; k++)
                {
                    long long t = p.Pts + k;   // o tempo do pacote ja desconta o atraso do encoder
                    if (t >= 0 && t < AAC_N) { output[2 * t] = o.Pcm[2 * k]; output[2 * t + 1] = o.Pcm[2 * k + 1]; }
                }
            }
        }
        if (n <= 0) break;
    }
    if (m->packets > 0 && m->frame > 0)
    {
        m->kbps = (double)m->bytes * 8.0 / ((double)m->packets * m->frame / AAC_RATE) / 1000.0;
        for (int lag = -6000; lag <= 6000; lag++)
        {
            double c0 = correlation(pcm, output, 0, lag);
            if (c0 > best) { best = c0; m->best_lag = lag; }
        }
        m->cl = correlation(pcm, output, 0, 0); m->cr = correlation(pcm, output, 1, 0);
        m->s0 = snr_db(pcm, output, 0, m->best_lag); m->s1 = snr_db(pcm, output, 1, m->best_lag);
    }
    if (e) e->Close(e);
    if (d) d->Close(d);
    free(pcm); free(output);
}

static void round_trip(TestResult* r, int profile, int bps, int frame_expected, double snr_minimum)
{
    ThereReturn m; const char* name = profile == 5 ? "HE-AAC" : "AAC-LC";
    t_start(r);
    round_trip_measure(profile, bps, &m);
    printf("Aac.%s: %d packets of %d samples, %.1f kbps (requested %d), delay %d, best alignment at %d sample(s), correlation %.4f/%.4f, SNR %.1f/%.1f dB\n",
           profile == 5 ? "HE" : "LC", m.packets, m.frame, m.kbps, bps / 1000, m.delay, m.best_lag, m.cl, m.cr, m.s0, m.s1);
    T_ASSERT(r, m.opened_enc, "the AAC encoder did not open (%s at %d bps): the codec_aac plugin does not encode", name, bps);
    T_ASSERT(r, m.asc_len >= 2 && m.asc_len <= 64, "the encoder did not deliver the AudioSpecificConfig (%d bytes)", m.asc_len);
    T_ASSERT(r, m.aot == profile, "the AudioSpecificConfig says object type %d; requested %d", m.aot, profile);
    T_ASSERT(r, m.frame == frame_expected && m.delay > 0, "frame of %d samples and delay of %d; expected a frame of %d and delay > 0", m.frame, m.delay, frame_expected);
    T_ASSERT(r, m.opened_dec && m.accepted_asc, "the AAC decoder did not open or rejected the encoder's AudioSpecificConfig");
    T_ASSERT(r, m.failure_enc == 0 && m.failure_dec == 0, "the encoder rejected PCM %d time(s); the decoder rejected %d packet(s)", m.failure_enc, m.failure_dec);
    T_ASSERT(r, m.rate_dec == AAC_RATE && m.channels_dec == 2, "decoded at %d Hz and %d channels; expected %d Hz stereo", m.rate_dec, m.channels_dec, AAC_RATE);
    T_ASSERT(r, (long long)m.packets * m.frame >= AAC_N, "%d packets of %d samples do not cover the %d of the input", m.packets, m.frame, AAC_N);
    T_ASSERT(r, m.kbps > bps / 1000.0 * 0.80 && m.kbps < bps / 1000.0 * 1.15, "bitrate of %.1f kbps for %d requested", m.kbps, bps / 1000);
    T_ASSERT(r, m.best_lag >= -2 && m.best_lag <= 2, "the decoded audio is %d samples off the packet time (encoder delay not properly removed)", m.best_lag);
    T_ASSERT(r, m.s0 >= snr_minimum && m.s1 >= snr_minimum, "SNR of %.1f/%.1f dB, below %.0f", m.s0, m.s1, snr_minimum);
}

// ---- Aac.RoundTripLc ---------------------------------------------------------------------------
void test_round_trip_lc(TestResult* r) { round_trip(r, 2, 128000, 1024, 20.0); }

// ---- Aac.RoundTripHe ---------------------------------------------------------------------------
// HE-AAC: o nucleo e AAC-LC a meia taxa, e a banda alta e refeita pelo SBR; as varreduras ficam
// no nucleo. Quadro de 2048 amostras na taxa de entrada.
void test_round_trip_he(TestResult* r) { round_trip(r, 5, 64000, 2048, 10.0); }
