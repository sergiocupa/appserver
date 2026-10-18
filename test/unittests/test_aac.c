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

#include "testes.h"
#include "media_codec.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AAC_TAXA   48000
#define AAC_N      (AAC_TAXA * 2)                // amostras por canal da entrada (2 s)
#define PI_        3.14159265358979323846

static void varreduras(int16_t* pcm)
{
    double fase_e = 0, fase_d = 0;
    for (int i = 0; i < AAC_N; i++)
    {
        double t = (double)i / AAC_N, fe = 200.0 + 3800.0 * t, fd = 4000.0 - 3800.0 * t;
        fase_e += 2.0 * PI_ * fe / AAC_TAXA; fase_d += 2.0 * PI_ * fd / AAC_TAXA;
        pcm[2 * i]     = (int16_t)(12000.0 * sin(fase_e));
        pcm[2 * i + 1] = (int16_t)(12000.0 * sin(fase_d));
    }
}

// Correlacao entre a entrada e a saida deslocada de 'lag' amostras, no trecho do meio (canal c).
static double correlacao(const int16_t* a, const float* b, int c, int lag)
{
    double s = 0, ea = 0, eb = 0;
    for (int i = AAC_TAXA / 4; i < AAC_N - AAC_TAXA / 4; i++)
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
    double sinal = 0, ruido = 0;
    for (int i = AAC_TAXA / 4; i < AAC_N - AAC_TAXA / 4; i++)
    { int j = i + lag; double x = a[2 * i + c], d = x - ((j >= 0 && j < AAC_N) ? b[2 * j + c] : 0); sinal += x * x; ruido += d * d; }
    return ruido > 0 ? 10.0 * log10(sinal / ruido) : 200.0;
}

typedef struct
{
    int abriu_enc, abriu_dec, aceitou_asc, asc_len, aot, quadro, atraso;
    int pacotes, falha_dec, falha_enc, taxa_dec, canais_dec, melhor_lag;
    long long bytes;
    double kbps, cl, cr, s0, s1;
}
IdaVolta;

// Codifica, decodifica e mede. Fecha tudo antes de voltar: quem confere e o chamador (um assert
// no meio deixaria o modulo "em uso" para os casos seguintes).
static void ida_e_volta_mede(int perfil, int bps, IdaVolta* m)
{
    MediaEncoderParams ep; MediaEncoder* e; MediaDecoder* d = 0; MediaFrame f; MediaPacket p, cfg;
    int16_t* pcm = (int16_t*)malloc(sizeof(int16_t) * 2 * AAC_N);
    float*   saida = (float*)calloc((size_t)2 * AAC_N, sizeof(float));
    uint8_t asc[64]; int i; double melhor = -2;

    memset(m, 0, sizeof(*m));
    if (!pcm || !saida) { free(pcm); free(saida); return; }
    varreduras(pcm);
    memset(&ep, 0, sizeof(ep));
    ep.Codec = MEDIA_CODEC_AAC; ep.SampleRate = AAC_TAXA; ep.Channels = 2; ep.BitrateBps = bps; ep.AudioProfile = perfil;
    e = media_encoder_open(&ep);
    if (e)
    {
        m->abriu_enc = 1;
        m->asc_len = e->ExtraLen; m->quadro = e->FrameSamples; m->atraso = e->DelaySamples;
        if (e->Extra && e->ExtraLen >= 2 && e->ExtraLen <= 64) { memcpy(asc, e->Extra, (size_t)e->ExtraLen); m->aot = asc[0] >> 3; }
        d = media_decoder_open(MEDIA_CODEC_AAC);
    }
    if (d)
    {
        m->abriu_dec = 1;
        memset(&cfg, 0, sizeof(cfg)); cfg.Data = asc; cfg.Size = m->asc_len;
        m->aceitou_asc = m->aot > 0 && d->SendPacket(d, &cfg) == 0;
    }
    // a entrada vai em pedacos de 1000 amostras (nao bate com o quadro), e no fim o encoder esvazia
    for (i = 0; m->aceitou_asc && i <= AAC_N; i += 1000)
    {
        int n = AAC_N - i < 1000 ? AAC_N - i : 1000;
        if (n > 0)
        {
            memset(&f, 0, sizeof(f)); f.Kind = MEDIA_KIND_AUDIO; f.SampleRate = AAC_TAXA; f.Channels = 2; f.Pcm = pcm + 2 * i; f.PcmSamples = n;
            if (e->SendFrame(e, &f) != 0) m->falha_enc++;
        }
        else e->SendFrame(e, 0);
        while (e->ReceivePacket(e, &p) == 1)
        {
            MediaPacket q; MediaFrame o;
            m->bytes += p.Size; m->pacotes++;
            memset(&q, 0, sizeof(q)); q.Data = p.Data; q.Size = p.Size; q.Pts = p.Pts;
            if (d->SendPacket(d, &q) != 0) { m->falha_dec++; continue; }
            if (d->ReceiveFrame(d, &o) == 1)
            {
                m->taxa_dec = o.SampleRate; m->canais_dec = o.Channels;
                for (int k = 0; k < o.PcmSamples && o.Channels == 2; k++)
                {
                    long long t = p.Pts + k;   // o tempo do pacote ja desconta o atraso do encoder
                    if (t >= 0 && t < AAC_N) { saida[2 * t] = o.Pcm[2 * k]; saida[2 * t + 1] = o.Pcm[2 * k + 1]; }
                }
            }
        }
        if (n <= 0) break;
    }
    if (m->pacotes > 0 && m->quadro > 0)
    {
        m->kbps = (double)m->bytes * 8.0 / ((double)m->pacotes * m->quadro / AAC_TAXA) / 1000.0;
        for (int lag = -6000; lag <= 6000; lag++)
        {
            double c0 = correlacao(pcm, saida, 0, lag);
            if (c0 > melhor) { melhor = c0; m->melhor_lag = lag; }
        }
        m->cl = correlacao(pcm, saida, 0, 0); m->cr = correlacao(pcm, saida, 1, 0);
        m->s0 = snr_db(pcm, saida, 0, m->melhor_lag); m->s1 = snr_db(pcm, saida, 1, m->melhor_lag);
    }
    if (e) e->Close(e);
    if (d) d->Close(d);
    free(pcm); free(saida);
}

static void ida_e_volta(TestResult* r, int perfil, int bps, int quadro_esperado, double snr_minimo)
{
    IdaVolta m; const char* nome = perfil == 5 ? "HE-AAC" : "AAC-LC";
    t_start(r);
    ida_e_volta_mede(perfil, bps, &m);
    printf("Aac.%s: %d pacotes de %d amostras, %.1f kbps (pedido %d), atraso %d, melhor alinhamento em %d amostra(s), correlacao %.4f/%.4f, SNR %.1f/%.1f dB\n",
           perfil == 5 ? "HE" : "LC", m.pacotes, m.quadro, m.kbps, bps / 1000, m.atraso, m.melhor_lag, m.cl, m.cr, m.s0, m.s1);
    T_ASSERT(r, m.abriu_enc, "nao abriu o encoder de AAC (%s a %d bps): o plugin codec_aac nao codifica", nome, bps);
    T_ASSERT(r, m.asc_len >= 2 && m.asc_len <= 64, "o encoder nao entregou o AudioSpecificConfig (%d bytes)", m.asc_len);
    T_ASSERT(r, m.aot == perfil, "o AudioSpecificConfig diz tipo de objeto %d; pedido %d", m.aot, perfil);
    T_ASSERT(r, m.quadro == quadro_esperado && m.atraso > 0, "quadro de %d amostras e atraso de %d; esperava quadro de %d e atraso > 0", m.quadro, m.atraso, quadro_esperado);
    T_ASSERT(r, m.abriu_dec && m.aceitou_asc, "o decoder de AAC nao abriu ou recusou o AudioSpecificConfig do encoder");
    T_ASSERT(r, m.falha_enc == 0 && m.falha_dec == 0, "o encoder recusou PCM %d vez(es); o decoder recusou %d pacote(s)", m.falha_enc, m.falha_dec);
    T_ASSERT(r, m.taxa_dec == AAC_TAXA && m.canais_dec == 2, "decodificado em %d Hz e %d canais; esperava %d Hz em estereo", m.taxa_dec, m.canais_dec, AAC_TAXA);
    T_ASSERT(r, (long long)m.pacotes * m.quadro >= AAC_N, "%d pacotes de %d amostras nao cobrem as %d da entrada", m.pacotes, m.quadro, AAC_N);
    T_ASSERT(r, m.kbps > bps / 1000.0 * 0.80 && m.kbps < bps / 1000.0 * 1.15, "bitrate de %.1f kbps para %d pedidos", m.kbps, bps / 1000);
    T_ASSERT(r, m.melhor_lag >= -2 && m.melhor_lag <= 2, "o audio decodificado cai %d amostras fora do tempo dos pacotes (atraso do encoder mal descontado)", m.melhor_lag);
    T_ASSERT(r, m.s0 >= snr_minimo && m.s1 >= snr_minimo, "SNR de %.1f/%.1f dB, abaixo de %.0f", m.s0, m.s1, snr_minimo);
}

// ---- Aac.IdaEVoltaLc ---------------------------------------------------------------------------
void teste_aac_ida_e_volta_lc(TestResult* r) { ida_e_volta(r, 2, 128000, 1024, 20.0); }

// ---- Aac.IdaEVoltaHe ---------------------------------------------------------------------------
// HE-AAC: o nucleo e AAC-LC a meia taxa, e a banda alta e refeita pelo SBR; as varreduras ficam
// no nucleo. Quadro de 2048 amostras na taxa de entrada.
void teste_aac_ida_e_volta_he(TestResult* r) { ida_e_volta(r, 5, 64000, 2048, 10.0); }
