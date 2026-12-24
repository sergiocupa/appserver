//  Erro de gravacao em disco (RELEASE.html, item 2.1.4).
//
//  Com o disco cheio (ou qualquer erro de E/S) o preparo tem de terminar em ERRO e nao pode
//  publicar manifesto: um master.m3u8 ou .mpd apontando para segmentos cortados se apresenta
//  como pronto e o player quebra no meio. Antes deste item o retorno do fwrite nao era olhado
//  em lugar nenhum da saida.
//
//  Dois jeitos de fazer a gravacao falhar:
//    - DiscoCheioNaoPublica: o gancho gw_falha_de_gravacao_apos simula o disco enchendo em
//      varios pontos do preparo (logo no comeco, no meio, no ultimo byte), em HLS, em DASH VP9
//      (caminho paralelo por segmento) e no MP4 de arquivo unico. Roda sempre.
//    - LimiteRealDeArquivo: o proprio sistema recusa a gravacao (limite de tamanho de arquivo do
//      processo, no Linux). Nao depende de gancho nenhum, entao tambem roda contra o codigo de
//      antes. So roda pedido, porque o limite vale para o processo inteiro:
//        (trap '' XFSZ; ulimit -f 64; GRAVACAO_LIMITE_REAL=1 ./unittests Gravacao.LimiteRealDeArquivo)

#include "testes.h"
#include "media_codec.h"
#include "sync_gateway.h"
#include "gw_path.h"
#include "fonte_sintetica.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASTA_GRAV "unittests_tmp/gravacao"

typedef struct { int erro, pronto, cancelado; char msg[220]; } EvGrav;

static void ao_evento_grav(void* user, const GwEvent* e)
{
    EvGrav* ev = (EvGrav*)user;
    if (e->Kind == GW_EV_ERROR) { ev->erro = 1; if (!ev->msg[0] && e->Message) snprintf(ev->msg, sizeof(ev->msg), "%s", e->Message); }
    if (e->Kind == GW_EV_DONE) ev->pronto = 1;
    if (e->Kind == GW_EV_CANCELLED) ev->cancelado = 1;
}

typedef struct { const char* nome; Container cont; MediaCodec codec; const char* manifesto; int w, h, quadros, bps; const PipeTrack* pistas; int npistas; } Caso;

static const PipeTrack ESCADA_G[2] = { { 320, 180, 300000, 0, "180p" }, { 160, 90, 120000, 0, "90p" } };

static int roda(const Caso* k, EvGrav* ev)
{
    MediaSource* src = fonte_sintetica(k->w, k->h, 24, k->quadros);
    MediaProfile p; GwFeedback fb; int rc;
    static PipeTrack uma[1];
    if (!src) return -100;
    memset(&p, 0, sizeof(p)); p.Container = k->cont; p.VideoCodec = k->codec; p.SegmentMs = 1000; p.Mode = GW_VOD;
    if (k->cont == CONT_MP4_FILE) { p.Width = k->w; p.Height = k->h; p.BitrateBps = k->bps; }
    else if (k->pistas) { p.Renditions = k->pistas; p.RenditionCount = k->npistas; }
    else if (k->bps > 0) { uma[0].Width = k->w; uma[0].Height = k->h; uma[0].BitrateBps = k->bps; uma[0].Fps = 0; uma[0].Name = "grande"; p.Renditions = uma; p.RenditionCount = 1; }
    else { p.Renditions = ESCADA_G; p.RenditionCount = 2; }
    memset(ev, 0, sizeof(*ev)); memset(&fb, 0, sizeof(fb)); fb.Fn = ao_evento_grav; fb.User = ev;
    gw_rmtree(PASTA_GRAV); gw_mkdir_p(PASTA_GRAV);
    rc = gateway_run(src, &p, PASTA_GRAV, &fb, 0);
    src->Close(src);
    return rc;
}

static long long g_bytes;
static void soma_arquivo(void* user, const char* nome, int is_dir)
{
    char p[512]; FILE* f; (void)user;
    if (is_dir) return;
    snprintf(p, sizeof(p), "%s/%s", PASTA_GRAV, nome);
    f = fopen(p, "rb");
    if (f) { fseek(f, 0, SEEK_END); g_bytes += ftell(f); fclose(f); }
}

static int existe(const char* nome) { char p[512]; snprintf(p, sizeof(p), "%s/%s", PASTA_GRAV, nome); return gw_file_exists(p); }

// Saida inteira: o preparo diz que terminou e o manifesto esta la.
static const char* confere_ok(const Caso* k, int rc, const EvGrav* ev, char* motivo, int tam)
{
    if (rc != 0 || ev->erro || !ev->pronto) { snprintf(motivo, (size_t)tam, "%s: o preparo sem falha de gravacao nao terminou bem (codigo %d%s%s)", k->nome, rc, ev->msg[0] ? ": " : "", ev->msg); return motivo; }
    if (!existe(k->manifesto)) { snprintf(motivo, (size_t)tam, "%s: o preparo terminou bem e o %s nao esta na pasta", k->nome, k->manifesto); return motivo; }
    return 0;
}

// Gravacao que falhou: erro, nada de "pronto" e nada publicado.
static const char* confere_falha(const Caso* k, const char* onde, int rc, const EvGrav* ev, char* motivo, int tam)
{
    if (rc == 0 || ev->pronto) { snprintf(motivo, (size_t)tam, "%s, gravacao falhando %s: o preparo terminou como pronto (codigo %d)", k->nome, onde, rc); return motivo; }
    if (!ev->erro) { snprintf(motivo, (size_t)tam, "%s, gravacao falhando %s: o preparo parou sem avisar erro (codigo %d%s)", k->nome, onde, rc, ev->cancelado ? ", saiu como cancelado" : ""); return motivo; }
    if (existe(k->manifesto)) { snprintf(motivo, (size_t)tam, "%s, gravacao falhando %s: o %s foi publicado", k->nome, onde, k->manifesto); return motivo; }
    return 0;
}

// ---- Gravacao.DiscoCheioNaoPublica ---------------------------------------------------------
void teste_gravacao_disco_cheio_nao_publica(TestResult* r)
{
    static const Caso CASOS[3] = {
        { "HLS",          CONT_HLS_FMP4,  MEDIA_CODEC_H264, "master.m3u8",       320, 180, 48, 0 },
        { "DASH VP9",     CONT_DASH_WEBM, MEDIA_CODEC_VP9,  "manifest-vp9.mpd",  320, 180, 48, 0 },
        { "MP4 unico",    CONT_MP4_FILE,  MEDIA_CODEC_H264, "output.mp4",        320, 180, 48, 400000 },
    };
    char motivo[400]; const char* erro; EvGrav ev; int i, j, rc, rodados = 0;

    t_start(r);
    for (i = 0; i < 3; i++)
    {
        const Caso* k = &CASOS[i];
        long long total, cortes[5];
        if (!media_codec_available(k->codec)) continue;

        // 1) sem falha: a saida inteira, e quanto o preparo grava (pela propria gravacao conferida:
        //    inclui o que e regravado, que e o que a cota de teste conta)
        { long long b0 = gw_bytes_gravados(); rc = roda(k, &ev); total = gw_bytes_gravados() - b0; }
        erro = confere_ok(k, rc, &ev, motivo, sizeof(motivo));
        T_ASSERT(r, !erro, "%s", erro);
        g_bytes = 0; gw_dir_list(PASTA_GRAV, soma_arquivo, 0);
        T_ASSERT(r, total > 100 && g_bytes > 100, "%s: a saida tem so %lld bytes", k->nome, g_bytes);

        // 2) o disco "enche" em varios pontos: logo no comeco, no meio, perto do fim, no ultimo byte.
        //    O tamanho codificado varia um pouco de uma rodada para outra: se o preparo gravou menos
        //    que o corte (a cota sobrou), o corte vira o ultimo byte DESTA rodada e roda de novo.
        cortes[0] = 0; cortes[1] = total / 3; cortes[2] = total * 2 / 3; cortes[3] = total - total / 20; cortes[4] = total - 1;
        for (j = 0; j < 5; j++)
        {
            char onde[80]; long long corte = cortes[j], gravou = 0; int tentativa;
            for (tentativa = 0; tentativa < 5; tentativa++)
            {
                long long b0 = gw_bytes_gravados();
                gw_falha_de_gravacao_apos(corte);
                rc = roda(k, &ev);
                gravou = gw_bytes_gravados() - b0;
                if (gw_falha_de_gravacao_aconteceu()) break;
                corte = gravou > 0 ? gravou - 1 : 0;
            }
            gw_falha_de_gravacao_apos(-1);
            T_ASSERT(r, tentativa < 5, "%s: em 5 rodadas a gravacao simulada nao chegou a falhar (ultimo corte %lld, gravou %lld)", k->nome, corte, gravou);
            snprintf(onde, sizeof(onde), "depois de %lld de %lld bytes", corte, total);
            erro = confere_falha(k, onde, rc, &ev, motivo, sizeof(motivo));
            T_ASSERT(r, !erro, "%s", erro);
        }

        // 3) e o proximo preparo, com o disco de volta, sai inteiro (nada ficou marcado)
        rc = roda(k, &ev);
        erro = confere_ok(k, rc, &ev, motivo, sizeof(motivo));
        T_ASSERT(r, !erro, "depois das falhas simuladas, %s", erro);
        rodados++;
    }
    if (rodados == 0) T_SKIP(r, "nem H.264 nem VP9 compilados neste build");
    printf("Gravacao.DiscoCheioNaoPublica: %d formatos, 5 pontos de falha cada, nenhum publicou\n", rodados);
}

// ---- Gravacao.LimiteRealDeArquivo ----------------------------------------------------------
// Uma pista de 1280x720 a 8 Mbps: cada segmento de 1 s passa de 64 KB, e o sistema recusa a
// gravacao alem do limite. Sem conferencia o segmento sai cortado e o manifesto e publicado.
void teste_gravacao_limite_real_de_arquivo(TestResult* r)
{
    static const Caso HLS_GRANDE = { "HLS 720p", CONT_HLS_FMP4, MEDIA_CODEC_H264, "master.m3u8", 1280, 720, 48, 8000000 };
    char motivo[400]; const char* erro; EvGrav ev; int rc;

    t_start(r);
    if (!getenv("GRAVACAO_LIMITE_REAL"))
        T_SKIP(r, "so roda pedido, com o limite de tamanho de arquivo do processo ligado: (trap '' XFSZ; ulimit -f 64; GRAVACAO_LIMITE_REAL=1 ./unittests Gravacao.LimiteRealDeArquivo)");
    if (!media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "encoder H.264 nao compilado neste build");
    rc = roda(&HLS_GRANDE, &ev);
    erro = confere_falha(&HLS_GRANDE, "pelo limite do sistema", rc, &ev, motivo, sizeof(motivo));
    T_ASSERT(r, !erro, "%s", erro);
    printf("Gravacao.LimiteRealDeArquivo: o sistema recusou a gravacao, o preparo deu erro (%s) e nada foi publicado\n", ev.msg);
}

// ---- Saida.LarguraDeBandaCobreOPico (RELEASE.html, item 2.1.10) ----------------------------
// O player escolhe a pista pela largura declarada no master.m3u8. Declarada abaixo do que os
// segmentos de fato pedem, ele escolhe uma pista que a rede nao sustenta e trava. O BANDWIDTH tem
// de cobrir o segmento mais pesado (bits / duracao), e o AVERAGE-BANDWIDTH e o FRAME-RATE tem de
// estar la. A pista pede 100 kbps de um video com muito detalhe: o encoder passa disso.
static long long tamanho_de(const char* nome) { char p[512]; FILE* f; long long n = -1; snprintf(p, sizeof(p), "%s/%s", PASTA_GRAV, nome); f = fopen(p, "rb"); if (f) { fseek(f, 0, SEEK_END); n = ftell(f); fclose(f); } return n; }

void teste_saida_largura_de_banda_cobre_o_pico(TestResult* r)
{
    static const PipeTrack UMA[1] = { { 320, 180, 100000, 0, "180p" } };
    static const Caso HLS_BAIXA = { "HLS 100 kbps", CONT_HLS_FMP4, MEDIA_CODEC_H264, "master.m3u8", 320, 180, 96, 0, UMA, 1 };
    char motivo[400]; const char* erro; EvGrav ev; int rc; char txt[8192], linha[512]; FILE* f; size_t n;
    double dur = 0, pico = 0, total_bits = 0, total_s = 0; long long bw = 0, avg = 0; double fr = 0; char* p;

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "encoder H.264 nao compilado neste build");
    rc = roda(&HLS_BAIXA, &ev);
    erro = confere_ok(&HLS_BAIXA, rc, &ev, motivo, sizeof(motivo));
    T_ASSERT(r, !erro, "%s", erro);

    // pico e media reais, pelos segmentos da playlist da pista
    { char pl[512]; snprintf(pl, sizeof(pl), "%s/180p.m3u8", PASTA_GRAV); f = fopen(pl, "rb"); }
    T_ASSERT(r, f != 0, "sem a playlist da pista");
    while (fgets(linha, sizeof(linha), f))
    {
        if (!strncmp(linha, "#EXTINF:", 8)) dur = atof(linha + 8);
        else if (strstr(linha, ".m4s") && dur > 0)
        {
            long long b; linha[strcspn(linha, "\r\n")] = 0;
            b = tamanho_de(linha);
            if (b > 0) { double bps = (double)b * 8.0 / dur; if (bps > pico) pico = bps; total_bits += (double)b * 8.0; total_s += dur; }
            dur = 0;
        }
    }
    fclose(f);
    T_ASSERT(r, pico > 0 && total_s > 0, "nao achou segmentos na playlist da pista");

    { char mp[512]; snprintf(mp, sizeof(mp), "%s/master.m3u8", PASTA_GRAV); f = fopen(mp, "rb"); }
    T_ASSERT(r, f != 0, "sem master.m3u8");
    n = fread(txt, 1, sizeof(txt) - 1, f); fclose(f); txt[n] = 0;
    p = strstr(txt, "BANDWIDTH="); if (p && p > txt && p[-1] != '-') bw = atoll(p + 10);
    p = strstr(txt, "AVERAGE-BANDWIDTH="); if (p) avg = atoll(p + 18);
    p = strstr(txt, "FRAME-RATE="); if (p) fr = atof(p + 11);
    printf("Saida.LarguraDeBandaCobreOPico: pedido 100000, pico medido %.0f, media %.0f; declarado BANDWIDTH=%lld AVERAGE-BANDWIDTH=%lld FRAME-RATE=%.3f\n",
           pico, total_bits / total_s, bw, avg, fr);
    T_ASSERT(r, bw >= (long long)pico, "BANDWIDTH=%lld no master.m3u8, mas o segmento mais pesado pede %.0f bps: o player pode escolher uma pista que a rede nao sustenta", bw, pico);
    T_ASSERT(r, avg > 0 && avg <= bw, "AVERAGE-BANDWIDTH ausente ou maior que o BANDWIDTH (%lld, %lld)", avg, bw);
    T_ASSERT(r, fr > 23.0 && fr < 25.0, "FRAME-RATE ausente ou errado (%.3f; a fonte tem 24)", fr);
}

// ---- Saida.LarguraDeBandaDashCobreOPico (RELEASE.html, item 2.1.10) ------------------------
// O mesmo para o DASH em VP9: a bandwidth da Representation tem de cobrir o chunk mais pesado.
void teste_saida_largura_de_banda_dash_cobre_o_pico(TestResult* r)
{
    static const PipeTrack UMA[1] = { { 320, 180, 100000, 0, "180p" } };
    static const Caso DASH_BAIXA = { "DASH VP9 100 kbps", CONT_DASH_WEBM, MEDIA_CODEC_VP9, "manifest-vp9.mpd", 320, 180, 96, 0, UMA, 1 };
    char motivo[400]; const char* erro; EvGrav ev; int rc, nd = 0, k; char txt[16384]; FILE* f; size_t n; char* p;
    long long ds[256], bw = 0; double pico = 0;

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_VP9)) T_SKIP(r, "encoder VP9 nao compilado neste build");
    rc = roda(&DASH_BAIXA, &ev);
    erro = confere_ok(&DASH_BAIXA, rc, &ev, motivo, sizeof(motivo));
    T_ASSERT(r, !erro, "%s", erro);
    { char mp[512]; snprintf(mp, sizeof(mp), "%s/manifest-vp9.mpd", PASTA_GRAV); f = fopen(mp, "rb"); }
    T_ASSERT(r, f != 0, "sem o manifesto");
    n = fread(txt, 1, sizeof(txt) - 1, f); fclose(f); txt[n] = 0;
    // duracoes da linha do tempo, na ordem (S com d e repeticao r)
    for (p = strstr(txt, "<S "); p && nd < 256; p = strstr(p + 3, "<S "))
    {
        char* q = strstr(p, " d=\""); char* rr = strstr(p, " r=\""); char* fim = strstr(p, "/>"); long long d; int rep = 0;
        if (!q || !fim || q > fim) break;
        d = atoll(q + 4);
        if (rr && rr < fim) rep = atoi(rr + 4);
        for (k = 0; k <= rep && nd < 256; k++) ds[nd++] = d;
    }
    p = strstr(txt, "<Representation id=\"vp9-180p\"");
    if (p) { p = strstr(p, "bandwidth=\""); if (p) bw = atoll(p + 11); }
    for (k = 0; k < nd; k++)
    {
        char nome[64]; long long b; snprintf(nome, sizeof(nome), "chunk-vp9-180p-%d.webm", k + 1);
        b = tamanho_de(nome);
        if (b > 0 && ds[k] > 0) { double bps = (double)b * 8000.0 / (double)ds[k]; if (bps > pico) pico = bps; }
    }
    printf("Saida.LarguraDeBandaDashCobreOPico: pedido 100000, pico medido %.0f em %d chunks; declarado bandwidth=%lld\n", pico, nd, bw);
    T_ASSERT(r, nd > 0 && pico > 0, "nao achou os chunks da linha do tempo");
    T_ASSERT(r, bw >= (long long)pico, "bandwidth=%lld no manifesto, mas o chunk mais pesado pede %.0f bps", bw, pico);
}

// ---- Saida.PistaSemEncoderNaoPublica (RELEASE.html, item 2.1.5) ----------------------------
// Uma pista da escada que nenhum encoder aceita (nem o de software): o preparo tem de falhar
// inteiro e sem publicar. Antes o gateway avisava e seguia, e o manifesto listava a pista com
// a playlist vazia -- o player que a escolhesse parava.
void teste_saida_pista_sem_encoder_nao_publica(TestResult* r)
{
    static const PipeTrack DUAS[2] = { { 320, 180, 300000, 0, "180p" }, { 8192, 8192, 8000000, 0, "impossivel" } };
    static const Caso HLS_DUAS = { "HLS com uma pista sem encoder", CONT_HLS_FMP4, MEDIA_CODEC_H264, "master.m3u8", 320, 180, 48, 0, DUAS, 2 };
    char motivo[400]; const char* erro; EvGrav ev; MediaEncoderParams ep; MediaEncoder* e; int rc;

    t_start(r);
    if (!media_codec_available(MEDIA_CODEC_H264)) T_SKIP(r, "encoder H.264 nao compilado neste build");
    // a pista tem de ser recusada por TODOS os degraus: o nivel mais alto do H.264 vai ate 4096 de lado
    memset(&ep, 0, sizeof(ep)); ep.Codec = MEDIA_CODEC_H264; ep.Width = 8192; ep.Height = 8192; ep.Fps = 24; ep.BitrateBps = 8000000;
    e = media_encoder_open(&ep);
    if (e) { e->Close(e); T_SKIP(r, "algum encoder de H.264 desta maquina aceitou 8192x8192: o teste precisa de uma pista que nenhum aceite"); }

    rc = roda(&HLS_DUAS, &ev);
    erro = confere_falha(&HLS_DUAS, "por falta de encoder", rc, &ev, motivo, sizeof(motivo));
    T_ASSERT(r, !erro, "%s", erro);
    T_ASSERT(r, strstr(ev.msg, "impossivel") != 0, "o erro nao diz qual pista ficou sem encoder: \"%s\"", ev.msg);
    T_ASSERT(r, !existe("180p.m3u8") && !existe("180p-0.m4s"), "a pista boa chegou a gravar arquivos: a falha deveria vir antes de gravar qualquer coisa");
    printf("Saida.PistaSemEncoderNaoPublica: %s\n", ev.msg);
}
