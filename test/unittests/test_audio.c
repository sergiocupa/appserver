//  Escada de audio do HLS e do DASH (RELEASE.html, item 2.2.3).
//
//  Decidido pelo dono do projeto em 2026-10-14: duas faixas AAC -- 128 kbps (AAC-LC) para as
//  pistas maiores e 64 kbps (HE-AAC) para as de 240p e 144p --, copia sem recodificar quando o AAC
//  da fonte ja cabe na faixa, e aviso (o video segue sem audio) quando a fonte tem audio que nao e
//  AAC. Antes o AAC da fonte ia copiado numa faixa so para todas as pistas: os 260 kbps de uma
//  fonte eram metade da banda da pista de 144p.
//
//  Fonte: video sintetico (quadros crus) com AAC de verdade (fonte_sintetica_aac), no bitrate que
//  cada caso precisa. A sincronia e conferida decodificando o audio de SAIDA e comparando com o PCM
//  que gerou a fonte: o deslocamento achado pela correlacao tem de ser de no maximo 2 amostras.

#include "testes.h"
#include "fonte_sintetica.h"
#include "media_codec.h"
#include "sync_gateway.h"
#include "frag_process.h"
#include "mp4_timing.h"
#include "gw_path.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASTA_AUDIO "unittests_tmp/audio"
#define SEG_QUADROS 96                     // 4 s a 24 qps
#define AMOSTRAS_4S (4 * FONTE_SINT_TAXA)

typedef struct { int erro, pronto, avisos; char msg[300], aviso[300]; } EvAud;

static void ao_evento_aud(void* user, const GwEvent* e)
{
    EvAud* ev = (EvAud*)user;
    if (e->Kind == GW_EV_ERROR) { ev->erro = 1; if (!ev->msg[0] && e->Message) snprintf(ev->msg, sizeof(ev->msg), "%s", e->Message); }
    if (e->Kind == GW_EV_WARNING) { ev->avisos++; if (!ev->aviso[0] && e->Message) snprintf(ev->aviso, sizeof(ev->aviso), "%s", e->Message); }
    if (e->Kind == GW_EV_DONE) ev->pronto = 1;
}

static void ao_frag_aud(void* user, const FragRun* run, const GwEvent* e) { (void)run; ao_evento_aud(user, e); }

static unsigned char* le(const char* dir, const char* nome, long* n)
{
    char p[900]; FILE* f; unsigned char* d;
    snprintf(p, sizeof(p), "%s/%s", dir, nome);
    f = fopen(p, "rb"); *n = 0;
    if (!f) return 0;
    fseek(f, 0, SEEK_END); *n = ftell(f); fseek(f, 0, SEEK_SET);
    d = (unsigned char*)malloc((size_t)*n + 1);
    if (d && fread(d, 1, (size_t)*n, f) != (size_t)*n) { free(d); d = 0; }
    if (d) d[*n] = 0;
    fclose(f);
    return d;
}

static int existe(const char* dir, const char* nome) { char p[900]; snprintf(p, sizeof(p), "%s/%s", dir, nome); return gw_file_exists(p); }

static uint32_t be32(const unsigned char* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static long acha(const unsigned char* d, long n, const char* tipo, long de)
{
    for (long i = de; i + 4 <= n; i++) if (!memcmp(d + i, tipo, 4)) return i;
    return -1;
}

// Linha da playlist mestre que comeca por 'ini' e contem 'tem' (0 = qualquer).
static int linha_com(const char* txt, const char* ini, const char* tem1, const char* tem2)
{
    for (const char* l = txt; l && *l; )
    {
        const char* fim = strchr(l, '\n'); size_t n = fim ? (size_t)(fim - l) : strlen(l);
        char b[600]; if (n >= sizeof(b)) n = sizeof(b) - 1; memcpy(b, l, n); b[n] = 0;
        if (!strncmp(b, ini, strlen(ini)) && (!tem1 || strstr(b, tem1)) && (!tem2 || strstr(b, tem2))) return 1;
        l = fim ? fim + 1 : 0;
    }
    return 0;
}

// A variante (EXT-X-STREAM-INF) cuja playlist e '<pista>.m3u8' anuncia este grupo e este codec?
static int variante(const char* master, const char* pista, const char* grupo, const char* codec)
{
    char alvo[64]; snprintf(alvo, sizeof(alvo), "\n%s.m3u8", pista);
    const char* p = strstr(master, alvo);
    if (!p) return 0;
    const char* ini = p; while (ini > master && ini[-1] != '\n') ini--;   // inicio da linha do STREAM-INF
    if (ini > master) { ini--; while (ini > master && ini[-1] != '\n') ini--; }
    char l[600]; size_t n = (size_t)(p - ini); if (n >= sizeof(l)) n = sizeof(l) - 1; memcpy(l, ini, n); l[n] = 0;
    return strstr(l, grupo) && strstr(l, codec);
}

// Tipo de objeto do AudioSpecificConfig gravado no init (esds, DecSpecificInfo).
static int aot_do_init(const char* dir, const char* nome)
{
    long n; unsigned char* d = le(dir, nome, &n); int aot = -1;
    long e = d ? acha(d, n, "esds", 0) : -1;
    if (e >= 0)
        for (long i = e + 8; i + 2 < n && i < e + 80; i++)
            if (d[i] == 0x05) { long j = i + 1; while (j < n && (d[j] & 0x80)) j++; if (j + 1 < n) aot = d[j + 1] >> 3; break; }
    free(d);
    return aot;
}

typedef struct { int n; long long bytes; double dur_s; } Faixa;

// Soma dos segmentos <prefixo>-N.m4s (tamanho e duracao, da tfdt/trun) -- o que o player baixa.
static void mede_faixa(const char* dir, const char* prefixo, int escala, Faixa* f)
{
    memset(f, 0, sizeof(*f));
    for (int k = 0; k < 1000; k++)
    {
        char nome[96]; long n; unsigned char* d;
        snprintf(nome, sizeof(nome), "%s-%d.m4s", prefixo, k);
        d = le(dir, nome, &n);
        if (!d) break;
        long t = acha(d, n, "trun", 0);
        if (t >= 0 && t + 16 <= n)
        {
            uint32_t fl = be32(d + t + 4) & 0xFFFFFF, cnt = be32(d + t + 8);
            long p = t + 12 + ((fl & 1) ? 4 : 0) + ((fl & 4) ? 4 : 0);
            for (uint32_t i = 0; i < cnt && p + 4 <= n; i++)
            {
                if (fl & 0x100) { f->dur_s += (double)be32(d + p) / escala; p += 4; }
                if (fl & 0x200) p += 4;
                if (fl & 0x400) p += 4;
                if (fl & 0x800) p += 4;
            }
        }
        f->bytes += n; f->n++;
        free(d);
    }
}

// Decodifica a faixa de saida (init + segmentos) e poe o PCM no tempo de cada amostra (tfdt +
// duracoes). 'pcm' tem AMOSTRAS_4S amostras por canal, estereo.
static int decodifica_faixa(const char* dir, const char* prefixo, float* pcm, long long* primeiro_t)
{
    char nome[96]; long n; unsigned char* d; int quadros = 0;
    MediaDecoder* dec = media_decoder_open(MEDIA_CODEC_AAC);
    *primeiro_t = -1;
    snprintf(nome, sizeof(nome), "init-%s.mp4", prefixo);
    d = le(dir, nome, &n);
    if (!dec || !d) { if (dec) dec->Close(dec); free(d); return -1; }
    {
        long e = acha(d, n, "esds", 0), i; MediaPacket cfg; int ok = 0;
        for (i = e + 8; e >= 0 && i + 2 < n && i < e + 80; i++)
            if (d[i] == 0x05) { long j = i + 1; int sz = 0; while (j < n && (d[j] & 0x80)) { sz = (sz << 7) | (d[j] & 0x7F); j++; } sz = (sz << 7) | (d[j] & 0x7F);
                                memset(&cfg, 0, sizeof(cfg)); cfg.Data = d + j + 1; cfg.Size = sz; ok = dec->SendPacket(dec, &cfg) == 0; break; }
        free(d);
        if (!ok) { dec->Close(dec); return -1; }
    }
    for (int k = 0; k < 1000; k++)
    {
        snprintf(nome, sizeof(nome), "%s-%d.m4s", prefixo, k);
        d = le(dir, nome, &n);
        if (!d) break;
        long tf = acha(d, n, "tfdt", 0), tr = acha(d, n, "trun", 0), moof = acha(d, n, "moof", 0) - 4;
        if (tf >= 0 && tr >= 0 && moof >= 0)
        {
            long long t = ((long long)be32(d + tf + 8) << 32) | be32(d + tf + 12);
            uint32_t fl = be32(d + tr + 4) & 0xFFFFFF, cnt = be32(d + tr + 8);
            long dado = moof + (long)be32(d + tr + 12), p = tr + 16 + ((fl & 4) ? 4 : 0);
            if (*primeiro_t < 0) *primeiro_t = t;
            for (uint32_t i = 0; i < cnt && p + 12 <= n; i++)
            {
                uint32_t dur = be32(d + p), tam = be32(d + p + 4); p += 12 + ((fl & 0x800) ? 4 : 0);
                MediaPacket q; MediaFrame o;
                memset(&q, 0, sizeof(q)); q.Data = d + dado; q.Size = (int)tam;
                if (dado + (long)tam <= n && dec->SendPacket(dec, &q) == 0 && dec->ReceiveFrame(dec, &o) == 1 && o.Channels == 2)
                    for (int s = 0; s < o.PcmSamples; s++)
                    { long long at = t + s; if (at >= 0 && at < AMOSTRAS_4S) { pcm[2 * at] = o.Pcm[2 * s]; pcm[2 * at + 1] = o.Pcm[2 * s + 1]; } }
                dado += tam; t += dur; quadros++;
            }
        }
        free(d);
    }
    dec->Close(dec);
    return quadros;
}

// Deslocamento (amostras) entre o PCM da fonte e o de saida, pela correlacao no trecho 1 s..3 s.
static int deslocamento(const float* saida, double* corr)
{
    int16_t* ref = (int16_t*)malloc(sizeof(int16_t) * 2 * AMOSTRAS_4S); int melhor = 0; double m = -2;
    if (!ref) return 99999;
    fonte_sintetica_pcm(ref, 0, AMOSTRAS_4S);
    for (int lag = -4000; lag <= 4000; lag++)
    {
        double s = 0, ea = 0, eb = 0;
        for (int i = FONTE_SINT_TAXA; i < 3 * FONTE_SINT_TAXA; i += 2)
        { int j = i + lag; if (j < 0 || j >= AMOSTRAS_4S) continue; double x = ref[2 * i], y = saida[2 * j]; s += x * y; ea += x * x; eb += y * y; }
        double c = (ea > 0 && eb > 0) ? s / sqrt(ea * eb) : 0;
        if (c > m) { m = c; melhor = lag; }
    }
    free(ref); *corr = m;
    return melhor;
}

static const PipeTrack ESCADA_3[3] = { { 640, 360, 600000, 0, "360p" }, { 426, 240, 300000, 0, "240p" }, { 256, 144, 200000, 0, "144p" } };

static void perfil_escada(MediaProfile* p, Container c, MediaCodec v, int fonte_bps)
{
    memset(p, 0, sizeof(*p));
    p->Container = c; p->VideoCodec = v; p->AudioCodec = c == CONT_DASH_WEBM ? MEDIA_CODEC_OPUS : MEDIA_CODEC_AAC;
    p->SegmentMs = 2000; p->Mode = GW_VOD; p->Renditions = ESCADA_3; p->RenditionCount = 3;
    p->AudioMainBps = FRAG_AUDIO_BPS; p->AudioLowBps = FRAG_AUDIO_BAIXO_BPS; p->AudioLowSide = FRAG_AUDIO_BAIXO_LADO; p->AudioSourceBps = fonte_bps;
}

static int prepara(const char* sub, int fonte_bps, Container c, MediaCodec v, char* dir, int dir_tam, EvAud* ev)
{
    MediaSource* src = fonte_sintetica_aac(640, 360, 24, SEG_QUADROS, fonte_bps);
    MediaProfile p; GwFeedback fb; int rc;
    snprintf(dir, (size_t)dir_tam, "%s/%s", PASTA_AUDIO, sub);
    gw_rmtree(dir); gw_mkdir_p(dir);
    memset(ev, 0, sizeof(*ev));
    if (!src) { snprintf(ev->msg, sizeof(ev->msg), "sem encoder de AAC para montar a fonte"); return -100; }
    perfil_escada(&p, c, v, fonte_bps);
    memset(&fb, 0, sizeof(fb)); fb.Fn = ao_evento_aud; fb.User = ev;
    rc = gateway_run(src, &p, dir, &fb, 0);
    src->Close(src);
    return rc;
}

// ---- Audio.DuasFaixasNaEscadaHls -------------------------------------------------------------
// Fonte com AAC a 192 kbps (nao cabe em faixa nenhuma): AAC-LC a 128 kbps para a 360p e HE-AAC a
// 64 kbps para a 240p e a 144p, cada uma no seu grupo do master; o master.mpd com as duas.
void teste_audio_duas_faixas_na_escada_hls(TestResult* r)
{
    char dir[400]; EvAud ev; long n; char* master; char* mpd; Faixa a, b; int rc, aot_a, aot_b;
    t_start(r);
    rc = prepara("duas_hls", 192000, CONT_HLS_FMP4, MEDIA_CODEC_H264, dir, sizeof(dir), &ev);
    T_ASSERT(r, rc == 0 && ev.pronto && !ev.erro, "o preparo falhou (codigo %d): %s", rc, ev.msg);
    T_ASSERT(r, existe(dir, "audio.m3u8") && existe(dir, "init-audio.mp4") && existe(dir, "audio-he.m3u8") && existe(dir, "init-audio-he.mp4"),
             "faltam as duas faixas de audio (audio e audio-he) em %s", dir);
    master = (char*)le(dir, "master.m3u8", &n);
    T_ASSERT(r, master != 0, "sem master.m3u8");
    {
        int ok_grupos = linha_com(master, "#EXT-X-MEDIA:TYPE=AUDIO", "GROUP-ID=\"aud\"", "URI=\"audio.m3u8\"") &&
                        linha_com(master, "#EXT-X-MEDIA:TYPE=AUDIO", "GROUP-ID=\"aud-audio-he\"", "URI=\"audio-he.m3u8\"");
        int ok_360 = variante(master, "360p", "AUDIO=\"aud\"", "mp4a.40.2");
        int ok_240 = variante(master, "240p", "AUDIO=\"aud-audio-he\"", "mp4a.40.5");
        int ok_144 = variante(master, "144p", "AUDIO=\"aud-audio-he\"", "mp4a.40.5");
        free(master);
        T_ASSERT(r, ok_grupos, "o master devia ter um grupo de audio para cada faixa (aud e aud-audio-he)");
        T_ASSERT(r, ok_360 && ok_240 && ok_144, "a 360p devia levar o grupo aud (mp4a.40.2) e a 240p e a 144p o aud-audio-he (mp4a.40.5): 360p %d, 240p %d, 144p %d", ok_360, ok_240, ok_144);
    }
    aot_a = aot_do_init(dir, "init-audio.mp4"); aot_b = aot_do_init(dir, "init-audio-he.mp4");
    T_ASSERT(r, aot_a == 2 && aot_b == 5, "o init da faixa principal devia ser AAC-LC (2) e o da baixa HE-AAC (5); veio %d e %d", aot_a, aot_b);
    mede_faixa(dir, "audio", FONTE_SINT_TAXA, &a); mede_faixa(dir, "audio-he", FONTE_SINT_TAXA, &b);
    {
        double ka = a.dur_s > 0 ? a.bytes * 8.0 / a.dur_s / 1000.0 : 0, kb = b.dur_s > 0 ? b.bytes * 8.0 / b.dur_s / 1000.0 : 0;
        printf("Audio.DuasFaixasNaEscadaHls: principal %d segmentos, %.3f s, %.1f kbps; baixa %d segmentos, %.3f s, %.1f kbps\n", a.n, a.dur_s, ka, b.n, b.dur_s, kb);
        T_ASSERT(r, ka > 128 * 0.85 && ka < 128 * 1.20, "a faixa principal saiu com %.1f kbps (pedidos 128)", ka);
        T_ASSERT(r, kb > 64 * 0.85 && kb < 64 * 1.25, "a faixa baixa saiu com %.1f kbps (pedidos 64)", kb);
        T_ASSERT(r, fabs(a.dur_s - 4.0) < 0.1 && fabs(b.dur_s - 4.0) < 0.1, "as faixas tem %.3f s e %.3f s para 4 s de video", a.dur_s, b.dur_s);
    }
    mpd = (char*)le(dir, "master.mpd", &n);
    T_ASSERT(r, mpd != 0, "sem master.mpd");
    {
        int ok = strstr(mpd, "id=\"audio\" codecs=\"mp4a.40.2\"") && strstr(mpd, "id=\"audio-he\" codecs=\"mp4a.40.5\"") && strstr(mpd, "init-audio-he.mp4");
        free(mpd);
        T_ASSERT(r, ok, "o master.mpd devia listar as duas faixas de audio (audio em mp4a.40.2 e audio-he em mp4a.40.5)");
    }
}

// ---- Audio.EmSincroniaComOVideo --------------------------------------------------------------
// As faixas recodificadas comecam no zero e trazem o audio da fonte no tempo certo: decodificadas,
// caem em cima do PCM que gerou a fonte (no maximo 2 amostras de diferenca).
void teste_audio_em_sincronia_com_o_video(TestResult* r)
{
    char dir[400]; EvAud ev; int rc, qa, qb, la, lb; long long ta, tb; double ca, cb;
    float* pa = (float*)calloc((size_t)2 * AMOSTRAS_4S, sizeof(float));
    float* pb = (float*)calloc((size_t)2 * AMOSTRAS_4S, sizeof(float));
    t_start(r);
    T_ASSERT(r, pa && pb, "sem memoria");
    rc = prepara("sincronia", 192000, CONT_HLS_FMP4, MEDIA_CODEC_H264, dir, sizeof(dir), &ev);
    if (rc != 0 || !ev.pronto) { free(pa); free(pb); }
    T_ASSERT(r, rc == 0 && ev.pronto && !ev.erro, "o preparo falhou (codigo %d): %s", rc, ev.msg);
    qa = decodifica_faixa(dir, "audio", pa, &ta); qb = decodifica_faixa(dir, "audio-he", pb, &tb);
    la = deslocamento(pa, &ca); lb = deslocamento(pb, &cb);
    free(pa); free(pb);
    printf("Audio.EmSincroniaComOVideo: principal %d quadros desde %lld, deslocamento %d (correlacao %.3f); baixa %d quadros desde %lld, deslocamento %d (correlacao %.3f)\n",
           qa, ta, la, ca, qb, tb, lb, cb);
    T_ASSERT(r, qa > 0 && qb > 0, "nao decodificou as faixas de saida (%d e %d quadros)", qa, qb);
    T_ASSERT(r, ta == 0 && tb == 0, "as faixas deviam comecar no zero; comecam em %lld e %lld amostras", ta, tb);
    T_ASSERT(r, la >= -2 && la <= 2 && ca > 0.8, "a faixa principal esta %d amostras fora do tempo da fonte (correlacao %.3f)", la, ca);
    T_ASSERT(r, lb >= -2 && lb <= 2 && cb > 0.8, "a faixa baixa esta %d amostras fora do tempo da fonte (correlacao %.3f)", lb, cb);
}

// ---- Audio.CopiaQuandoCabe -------------------------------------------------------------------
// Fonte AAC a 96 kbps: cabe na faixa principal, que e COPIA (os mesmos bytes da fonte); a baixa
// continua HE-AAC a 64 kbps. Fonte a 48 kbps: cabe nas duas, entao fica uma faixa so, copiada,
// para todas as pistas.
void teste_audio_copia_quando_cabe(TestResult* r)
{
    char dir[400]; EvAud ev; long n; char* master; int rc, iguais = 0, total = 0, difere = 0;
    t_start(r);
    rc = prepara("copia96", 96000, CONT_HLS_FMP4, MEDIA_CODEC_H264, dir, sizeof(dir), &ev);
    T_ASSERT(r, rc == 0 && ev.pronto && !ev.erro, "o preparo falhou (codigo %d): %s", rc, ev.msg);
    T_ASSERT(r, existe(dir, "audio-he.m3u8"), "fonte a 96 kbps: a faixa baixa (HE-AAC) devia existir");
    {
        // os pacotes da fonte, na ordem, contra as amostras da faixa principal
        MediaSource* ref = fonte_sintetica_aac(640, 360, 24, SEG_QUADROS, 96000); GwPacket pk; int k = 0, seg = 0;
        long dn = 0, p = 0, dado = 0; unsigned char* d = 0; uint32_t cnt = 0, i = 0, fl = 0; long tr = -1;
        while (ref && ref->Read(ref, &pk) == 1)
        {
            if (pk.Stream != 1) continue;
            total++;
            while (!d || i >= cnt)
            {
                char nome[64]; free(d); d = 0;
                snprintf(nome, sizeof(nome), "audio-%d.m4s", seg++);
                d = le(dir, nome, &dn); if (!d) break;
                tr = acha(d, dn, "trun", 0); fl = be32(d + tr + 4) & 0xFFFFFF; cnt = be32(d + tr + 8);
                dado = acha(d, dn, "moof", 0) - 4 + (long)be32(d + tr + 12); p = tr + 16 + ((fl & 4) ? 4 : 0); i = 0;
            }
            if (!d) { difere++; break; }
            uint32_t tam = be32(d + p + 4); p += 12 + ((fl & 0x800) ? 4 : 0); i++;
            if ((int)tam == pk.Size && dado + (long)tam <= dn && !memcmp(d + dado, pk.Data, tam)) iguais++; else difere++;
            dado += tam; k++;
        }
        free(d);
        if (ref) ref->Close(ref);
        printf("Audio.CopiaQuandoCabe: fonte a 96 kbps, %d de %d pacotes iguais na faixa principal\n", iguais, total);
        T_ASSERT(r, total > 0 && iguais == total && difere == 0, "a faixa principal devia ser a copia da fonte: %d de %d pacotes iguais", iguais, total);
    }

    rc = prepara("copia48", 48000, CONT_HLS_FMP4, MEDIA_CODEC_H264, dir, sizeof(dir), &ev);
    T_ASSERT(r, rc == 0 && ev.pronto && !ev.erro, "o preparo da fonte a 48 kbps falhou (codigo %d): %s", rc, ev.msg);
    master = (char*)le(dir, "master.m3u8", &n);
    T_ASSERT(r, master != 0, "sem master.m3u8");
    {
        int ok = !existe(dir, "audio-he.m3u8") && variante(master, "360p", "AUDIO=\"aud\"", "mp4a.40.2") && variante(master, "144p", "AUDIO=\"aud\"", "mp4a.40.2");
        free(master);
        T_ASSERT(r, ok, "fonte a 48 kbps: devia ficar uma faixa so (aud), copiada, para todas as pistas");
    }
}

// ---- Audio.DuasFaixasNoDash ------------------------------------------------------------------
// DASH: as duas faixas como Representations do mesmo AdaptationSet, nos dois caminhos do gateway
// (VP9 pelo paralelo por segmento, AV1 pelo quadro a quadro).
void teste_audio_duas_faixas_no_dash(TestResult* r)
{
    static const struct { MediaCodec c; const char* mpd; const char* nome; } CASOS[2] =
        { { MEDIA_CODEC_VP9, "manifest-vp9.mpd", "VP9" }, { MEDIA_CODEC_AV1, "manifest-av1.mpd", "AV1" } };
    t_start(r);
    for (int k = 0; k < 2; k++)
    {
        char dir[400], sub[32]; EvAud ev; long n; char* mpd; int rc, ok;
        if (!media_codec_available(CASOS[k].c)) continue;
        snprintf(sub, sizeof(sub), "dash_%s", CASOS[k].nome);
        rc = prepara(sub, 192000, CONT_DASH_WEBM, CASOS[k].c, dir, sizeof(dir), &ev);
        T_ASSERT(r, rc == 0 && ev.pronto && !ev.erro, "DASH %s: o preparo falhou (codigo %d): %s", CASOS[k].nome, rc, ev.msg);
        mpd = (char*)le(dir, CASOS[k].mpd, &n);
        T_ASSERT(r, mpd != 0, "DASH %s: sem %s", CASOS[k].nome, CASOS[k].mpd);
        ok = strstr(mpd, "id=\"dash-audio\" codecs=\"mp4a.40.2\"") && strstr(mpd, "id=\"dash-audio-he\" codecs=\"mp4a.40.5\"");
        free(mpd);
        T_ASSERT(r, ok, "DASH %s: o manifesto devia listar dash-audio (mp4a.40.2) e dash-audio-he (mp4a.40.5)", CASOS[k].nome);
        T_ASSERT(r, existe(dir, "init-dash-audio-he.mp4") && existe(dir, "dash-audio-he-0.m4s"), "DASH %s: faltam os arquivos da faixa baixa", CASOS[k].nome);
        printf("Audio.DuasFaixasNoDash: %s com as duas faixas\n", CASOS[k].nome);
    }
}

// ---- Audio.FonteComOutroAudioAvisa -----------------------------------------------------------
// Pela orquestracao (frag_plan, frag_process_hls), com um MP4 de verdade. AAC: o plano diz "aac" e
// mede o bitrate. O mesmo arquivo com o audio marcado como MP3 (objectTypeIndication 0x6B no
// esds): o plano diz "mp3", o preparo avisa e o video sai sem audio. Antes o plano dizia "aac"
// para qualquer audio, e o leitor de AAC aceitava a faixa.
void teste_audio_fonte_com_outro_audio_avisa(TestResult* r)
{
    char raiz[400], dir[900], fonte[900], arq[900], id[80]; EvAud ev; FragPlan pl; long n; unsigned char* d; int rc;
    MediaSource* src; MediaProfile p; GwFeedback fb;
    t_start(r);
    snprintf(raiz, sizeof(raiz), "%s/outro", PASTA_AUDIO);
    gw_rmtree(raiz); gw_mkdir_p(raiz);

    // um MP4 com H.264 e AAC a 160 kbps, gravado pelo proprio gateway (arquivo unico)
    src = fonte_sintetica_aac(320, 240, 24, 48, 160000);
    T_ASSERT(r, src != 0, "sem encoder de AAC para montar a fonte");
    memset(&p, 0, sizeof(p)); p.Container = CONT_MP4_FILE; p.VideoCodec = MEDIA_CODEC_H264; p.AudioCodec = MEDIA_CODEC_AAC; p.SegmentMs = 2000; p.Mode = GW_VOD;
    memset(&ev, 0, sizeof(ev)); memset(&fb, 0, sizeof(fb)); fb.Fn = ao_evento_aud; fb.User = &ev;
    rc = gateway_run(src, &p, raiz, &fb, 0);
    src->Close(src);
    T_ASSERT(r, rc == 0 && ev.pronto, "nao gravou o MP4 de teste (codigo %d): %s", rc, ev.msg);
    snprintf(arq, sizeof(arq), "%s/output.mp4", raiz);

    T_ASSERT(r, frag_plan(arq, &pl) == 1, "frag_plan recusou o MP4 de teste");
    printf("Audio.FonteComOutroAudioAvisa: AAC -> plano '%s', %d bps\n", pl.AudioCodec, pl.AudioBitrate);
    T_ASSERT(r, !strcmp(pl.AudioCodec, "aac") && pl.AudioBitrate > 160000 * 0.90 && pl.AudioBitrate < 160000 * 1.10,
             "o plano do MP4 com AAC a 160 kbps diz '%s' a %d bps", pl.AudioCodec, pl.AudioBitrate);

    // o mesmo arquivo, com o audio marcado como MP3
    d = le(raiz, "output.mp4", &n);
    T_ASSERT(r, d != 0, "nao leu o MP4 de teste");
    {
        long e = acha(d, n, "esds", 0), i; int trocou = 0;
        for (i = e + 8; e >= 0 && i + 2 < n && i < e + 60; i++)
            if (d[i] == 0x04) { long j = i + 1; while (j < n && (d[j] & 0x80)) j++; if (j + 1 < n && d[j + 1] == 0x40) { d[j + 1] = 0x6B; trocou = 1; } break; }
        if (!trocou) free(d);
        T_ASSERT(r, trocou, "nao achou o objectTypeIndication do AAC no esds");
    }

    // sessao com essa fonte
    snprintf(raiz, sizeof(raiz), "%s/outro_sessao", PASTA_AUDIO);
    gw_rmtree(raiz);
    rc = frag_session_init(raiz) == 1 && frag_session_create("audio", id, sizeof(id)) == 1 && frag_session_dir(id, dir, sizeof(dir)) == 1 &&
         frag_session_source_path(id, fonte, sizeof(fonte)) == 1;
    if (rc) { FILE* f = fopen(fonte, "wb"); rc = f && fwrite(d, 1, (size_t)n, f) == (size_t)n; if (f) fclose(f); }
    free(d);
    T_ASSERT(r, rc, "nao montou a sessao com a fonte");
    T_ASSERT(r, frag_plan(fonte, &pl) == 1 && !strcmp(pl.AudioCodec, "mp3"), "com o audio marcado como MP3, o plano devia dizer 'mp3', diz '%s'", pl.AudioCodec);
    memset(&ev, 0, sizeof(ev));
    rc = frag_process_hls(id, ao_frag_aud, &ev);
    printf("Audio.FonteComOutroAudioAvisa: MP3 -> preparo %d, %d aviso(s): %s\n", rc, ev.avisos, ev.aviso);
    T_ASSERT(r, rc == 0 && ev.pronto && !ev.erro, "o preparo HLS da fonte com MP3 devia publicar (sem audio), devolveu %d: %s", rc, ev.msg);
    T_ASSERT(r, ev.avisos == 1 && strstr(ev.aviso, "mp3"), "o preparo devia avisar uma vez que o audio (mp3) nao e convertido; avisos: %d '%s'", ev.avisos, ev.aviso);
    {
        char* master = (char*)le(dir, "master.m3u8", &n);
        int sem_audio = master && !strstr(master, "TYPE=AUDIO") && !strstr(master, "mp4a");
        free(master);
        T_ASSERT(r, sem_audio && !existe(dir, "audio.m3u8"), "a fonte com MP3 devia sair sem audio");
    }
}
