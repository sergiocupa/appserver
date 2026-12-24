//  Arquivo grande (RELEASE.html, item 2.1.11).
//
//  O MP4 de arquivo unico e a leitura de MP4 tem de funcionar acima de 2 GB (posicao em 'long',
//  que no Windows tem 32 bits) e acima de 4 GB (tamanho do mdat e posicao de chunk em 32 bits no
//  formato). O teste nao grava gigabytes: o muxer deixa um trecho ESPARSO de 4,3 GB no comeco do
//  mdat (gancho mp4_teste_lacuna_no_mdat), entao as amostras, o audio e o moov ficam alem de 4 GB
//  com poucos KB de disco de verdade. O arquivo e lido de volta pela fonte, e o que sai tem de ser
//  o que entrou.

#include "testes.h"
#include "media_source.h"
#include "mux_mp4.h"
#include "mp4_timing.h"
#include "frag_process.h"
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PASTA_GRANDE "unittests_tmp/grande"
#define NV 12
#define NA 10
#define LACUNA 4300000000LL

static void p32(unsigned char* p, unsigned long v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }

// amostra de video i: um NAL (IDR na primeira) com corpo que identifica o quadro
static int amostra(unsigned char* p, int i)
{
    int k, n = 2 + 40 + i;
    p32(p, (unsigned long)n);
    p[4] = i == 0 ? 0x65 : 0x41; p[5] = 0x88;
    for (k = 0; k < n - 2; k++) p[6 + k] = (unsigned char)(0x80 | ((i * 31 + k * 7) & 0x7F));
    return 4 + n;
}

static void audio_de(unsigned char* q, int i, int* n) { int k; *n = 16 + (i % 5); for (k = 0; k < *n; k++) q[k] = (unsigned char)(0x10 + i * 3 + k); }

void teste_grande_mp4_acima_de_4gb(TestResult* r)
{
    static const unsigned char SPS[] = { 0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0xC8 };
    static const unsigned char PPS[] = { 0x68, 0xCE, 0x3C, 0x80 };
    static const unsigned char ASC[] = { 0x12, 0x10 };
    unsigned char cfg[64], s[256], q[32]; int n = 0, i, nq, video = 0, audio = 0, ruins = 0, rc;
    char path[300]; Mp4Mux* mux; MediaSource* src; GwPacket pk; FragPlan pl; long long tam;

    t_start(r);
    gw_mkdir_p(PASTA_GRANDE);
    snprintf(path, sizeof(path), "%s/grande.mp4", PASTA_GRANDE);
    cfg[n++] = 1; cfg[n++] = 0x42; cfg[n++] = 0xC0; cfg[n++] = 0x1E; cfg[n++] = 0xFF; cfg[n++] = 0xE1;
    cfg[n++] = 0; cfg[n++] = sizeof(SPS); memcpy(cfg + n, SPS, sizeof(SPS)); n += sizeof(SPS);
    cfg[n++] = 1; cfg[n++] = 0; cfg[n++] = sizeof(PPS); memcpy(cfg + n, PPS, sizeof(PPS)); n += sizeof(PPS);

    mp4_teste_lacuna_no_mdat(LACUNA);
    mux = mp4_open2(path, 320, 240, cfg, n, ASC, (int)sizeof(ASC), 44100, 2);
    T_ASSERT(r, mux != 0, "nao abriu o muxer");
    for (i = 0; i < NV; i++) { int ns = amostra(s, i); mp4_write_video(mux, (int64_t)i * 40, i == 0, s, ns); }
    for (i = 0; i < NA; i++) { audio_de(q, i, &nq); mp4_write_audio(mux, 1024, q, nq); }
    rc = mp4_close(mux);
    { FILE* f = gw_fopen_rb(path); tam = -1; if (f) { gw_fseek64(f, 0, SEEK_END); tam = gw_ftell64(f); fclose(f); } }
    if (rc != 0 || tam < LACUNA) { remove(path); T_ASSERT(r, 0, "o muxer nao gravou o arquivo de %lld bytes (fechamento %d, tamanho %lld)", LACUNA, rc, tam); }

    // leitura: plano, e a fonte inteira -- o que sai tem de ser o que entrou
    memset(&pl, 0, sizeof(pl));
    if (!frag_plan(path, &pl)) { remove(path); T_ASSERT(r, 0, "o arquivo de %lld bytes nao gerou plano (o moov fica alem de 4 GB)", tam); }
    src = source_file_open(path);
    if (!src) { remove(path); T_ASSERT(r, 0, "o arquivo de %lld bytes nao abriu como fonte", tam); }
    while (src->Read(src, &pk) == 1)
    {
        if (pk.Stream == 0)
        {
            int ns = amostra(s, video);   // o fim do pacote (Annex-B) tem de ser o corpo do NAL original
            if (pk.Size < ns - 4 || memcmp(pk.Data + pk.Size - (ns - 4), s + 4, (size_t)(ns - 4)) != 0) ruins++;
            video++;
        }
        else
        {
            audio_de(q, audio, &nq);
            if (pk.Size != nq || memcmp(pk.Data, q, (size_t)nq) != 0) ruins++;
            audio++;
        }
    }
    src->Close(src);
    remove(path);
    printf("Grande.Mp4AcimaDe4GB: arquivo de %lld bytes; %d quadros e %d pacotes de audio lidos, %d diferentes do original\n", tam, video, audio, ruins);
    T_ASSERT(r, video == NV && audio == NA, "do arquivo de %lld bytes sairam %d quadros e %d pacotes de audio (gravados %d e %d)", tam, video, audio, NV, NA);
    T_ASSERT(r, ruins == 0, "%d pacotes lidos do arquivo de %lld bytes nao sao o que foi gravado", ruins, tam);
}
