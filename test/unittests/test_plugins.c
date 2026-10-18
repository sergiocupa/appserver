//  Codec carregado em tempo de execucao: o ciclo de vida do modulo.
//
//  O Opus saiu do binario e virou plugin (codec_opus_plugin.dll / libcodec_opus.so). Estes
//  testes cobrem o que so aparece quando o codec vem de um arquivo:
//    - ele e achado e entra na mesma lista dos embutidos;
//    - o que ele aloca cai no pool do HOST -- e a instancia unica do xplatbase valendo na
//      pratica, que e a razao de toda a prep-xplatbase;
//    - o modulo NAO se descarrega enquanto ha encoder aberto. Descarregar com uso vivo
//      derruba o processo na chamada seguinte, e foi assim que o executor de testes morria
//      antes de o xplatbase fixar o proprio modulo.
//
//  A carga e SOB DEMANDA: nao ha comando para chamar antes. Quem pede o codec (abrir um
//  encoder, perguntar se esta disponivel) e que traz o modulo. Por isso os testes abaixo
//  perguntam pelo codec primeiro e so entao olham a lista de modulos carregados -- se
//  olhassem a lista antes, veriam a verdade de antes da pergunta.

#include "testes.h"
#include "media_codec.h"
#include "codec_loader.h"
#include "memory_pool.h"
#include "xplatbase.h"
#include <string.h>
#include <stdio.h>

#define MODULO "codec_opus"

// Pede o codec (o que dispara a carga) e depois procura o modulo na lista.
static int indice_do_modulo(void)
{
    (void)media_codec_available(MEDIA_CODEC_OPUS);
    for (int i = 0, n = codec_plugins_count(); i < n; i++)
        if (strcmp(codec_plugin_module_name(i), MODULO) == 0) return i;
    return -1;
}

// Sem pedir nada: o que esta carregado NESTE instante.
static int indice_agora(void)
{
    for (int i = 0, n = codec_plugins_count(); i < n; i++)
        if (strcmp(codec_plugin_module_name(i), MODULO) == 0) return i;
    return -1;
}

// Abre um encoder de Opus valido, ou 0.
static MediaEncoder* abre_opus(void)
{
    MediaEncoderParams p;
    memset(&p, 0, sizeof(p));
    p.Codec = MEDIA_CODEC_OPUS;
    p.SampleRate = 48000; p.Channels = 2; p.BitrateBps = 96000;
    return media_encoder_open(&p);
}

// ---- 1) o modulo e achado sozinho ------------------------------------------

void teste_plugin_e_carregado(TestResult* r)
{
    int i;

    t_start(r);

    // Ninguem carregou nada a mao: perguntar pelo Opus e o que traz o modulo. Se isto
    // falhar, o .dll/.so nao foi gerado ao lado do binario.
    i = indice_do_modulo();
    T_ASSERT(r, i >= 0, "o modulo '%s' nao foi carregado (%d modulo(s) na lista)",
             MODULO, codec_plugins_count());

    T_ASSERT(r, media_codec_available(MEDIA_CODEC_OPUS),
             "o modulo carregou mas o Opus nao aparece como disponivel");
}

// ---- 2) o que o plugin aloca e do pool do host -----------------------------

void teste_plugin_usa_o_pool_do_host(TestResult* r)
{
    MemPoolStats antes, depois;
    MediaEncoder* e;
    XplatInstanceInfo first;
    unsigned long long alocou;

    t_start(r);
    PULA_SE_XPLATBASE_ESTATICO(r);

    if (indice_do_modulo() < 0) T_SKIP(r, "o modulo '%s' nao esta carregado", MODULO);

    // Nenhum modulo pode ter trazido um segundo xplatbase junto.
    T_ASSERT(r, !xplat_instance_check(&first),
             "ha uma SEGUNDA instancia do xplatbase no processo (a primeira veio de '%s')",
             first.Module);

    memop_get_stats(&antes);
    e = abre_opus();
    T_ASSERT(r, e != 0, "o encoder de Opus do plugin nao abriu");
    memop_get_stats(&depois);
    alocou = depois.alloc_count - antes.alloc_count;

    e->Close(e);

    T_ASSERT(r, alocou > 0,
             "abrir o encoder DENTRO do plugin nao mexeu na contabilidade do host: "
             "sinal de que ele tem outro pool");
}

// ---- 3) descarregar com uso vivo e recusado --------------------------------

void teste_plugin_nao_sai_em_uso(TestResult* r)
{
    MediaEncoder* e;
    int i, rc, usos;

    t_start(r);

    i = indice_do_modulo();
    if (i < 0) T_SKIP(r, "o modulo '%s' nao esta carregado", MODULO);

    e = abre_opus();
    T_ASSERT(r, e != 0, "o encoder de Opus nao abriu");

    i = indice_do_modulo();
    usos = codec_plugin_module_uses(i);

    rc = codec_plugin_unload(MODULO);
    if (rc == 1) { /* ja saiu: nao da para fechar o encoder */ T_ASSERT(r, 0,
        "o modulo foi descarregado com um encoder ABERTO -- a proxima chamada nele seria "
        "em memoria que ja nao existe"); }

    T_ASSERT(r, usos > 0, "o encoder aberto nao foi contado como uso do modulo");
    T_ASSERT(r, rc == -1, "descarregar em uso devolveu %d, esperado -1 (em uso)", rc);

    e->Close(e);

    i = indice_do_modulo();
    T_ASSERT(r, i >= 0 && codec_plugin_module_uses(i) == 0,
             "depois do Close o modulo continua contando uso (%d)",
             i >= 0 ? codec_plugin_module_uses(i) : -1);
}

// ---- 4) sai e volta --------------------------------------------------------

void teste_plugin_descarrega_e_volta(TestResult* r)
{
    int rc, sumiu, voltou;

    t_start(r);

    if (indice_do_modulo() < 0) T_SKIP(r, "o modulo '%s' nao esta carregado", MODULO);

    rc = codec_plugin_unload(MODULO);
    T_ASSERT(r, rc == 1, "nao foi possivel descarregar o modulo ocioso (codigo %d)", rc);

    // Olhando a lista SEM pedir nada: o modulo tem de ter saido de verdade.
    sumiu = (indice_agora() < 0);

    // E pedir o codec de novo tem de traze-lo de volta sozinho -- e o ponto da carga sob
    // demanda: o modulo entra e sai quantas vezes for preciso na vida do processo.
    voltou = indice_do_modulo();

    T_ASSERT(r, sumiu, "depois do unload o modulo continuou na lista de carregados");
    T_ASSERT(r, voltou >= 0, "pedir o codec de novo nao trouxe o modulo de volta");
    T_ASSERT(r, media_codec_available(MEDIA_CODEC_OPUS),
             "o Opus nao voltou a ficar disponivel");

    {
        MediaEncoder* e = abre_opus();
        T_ASSERT(r, e != 0, "depois de recarregar, o encoder de Opus nao abre mais");
        e->Close(e);
    }
}

// ---- 5) o AAC tambem e plugin ------------------------------------------------
//
//  O decoder de AAC era o unico codec chamado pelo nome (aac_dec_open), de dentro do gateway.
//  Agora vem do registro como os outros: pedir o codec traz o modulo codec_aac, e o que o
//  modulo diz de si (compilado ou nao) e o que o nucleo responde.
//
//  A biblioteca fdk-aac nao esta no repositorio, entao o estado normal aqui e "modulo
//  presente, decoder nao compilado". O teste cobre os dois estados: sem a biblioteca confere
//  que nada abre e que o motivo e dito; com ela, que o decoder abre, aceita a configuracao e
//  segura o modulo enquanto esta aberto.

#include "enc_select.h"   // media_decoder_list / media_encoder_list

#define MODULO_AAC "codec_aac"

static int indice_aac_agora(void)
{
    for (int i = 0, n = codec_plugins_count(); i < n; i++)
        if (strcmp(codec_plugin_module_name(i), MODULO_AAC) == 0) return i;
    return -1;
}

void teste_plugin_aac_vem_do_registro(TestResult* r)
{
    EncBackendInfo bi[4];
    MediaDecoder* d;
    int n, i, disp, rc;

    t_start(r);

    // Ninguem carregou nada a mao: perguntar pelo decoder de AAC e o que traz o modulo. Se
    // isto falhar, o .dll/.so nao foi gerado ao lado do binario.
    disp = media_decoder_available(MEDIA_CODEC_AAC);
    i = indice_aac_agora();
    T_ASSERT(r, i >= 0, "o modulo '%s' nao foi carregado ao pedir o decoder de AAC (%d modulo(s) na lista)",
             MODULO_AAC, codec_plugins_count());

    // O registro lista o backend de AAC, e so no papel de decode.
    memset(bi, 0, sizeof(bi));
    n = media_decoder_list(MEDIA_CODEC_AAC, bi, 4);
    T_ASSERT(r, n == 1 && bi[0].Codec == MEDIA_CODEC_AAC && bi[0].Name && strcmp(bi[0].Name, "fdk-aac") == 0,
             "esperava 1 decoder de AAC ('fdk-aac') no registro; vieram %d, o primeiro '%s'",
             n, (n > 0 && bi[0].Name) ? bi[0].Name : "");
    // O mesmo modulo traz o encoder (escada de audio do HLS/DASH, RELEASE.html item 2.2.3).
    n = media_encoder_list(MEDIA_CODEC_AAC, bi + 1, 3);
    T_ASSERT(r, n == 1 && bi[1].Name && strcmp(bi[1].Name, "fdk-aac") == 0 && media_codec_available(MEDIA_CODEC_AAC) == disp,
             "esperava 1 encoder de AAC ('fdk-aac'), disponivel junto com o decoder (%d); vieram %d, o primeiro '%s', disponivel=%d",
             disp, n, (n > 0 && bi[1].Name) ? bi[1].Name : "", media_codec_available(MEDIA_CODEC_AAC));

    d = media_decoder_open(MEDIA_CODEC_AAC);
    if (!disp)
    {
        // Sem a biblioteca: o modulo se anuncia como nao compilado, o motivo e dito e nada abre.
        T_ASSERT(r, bi[0].Available == 0 && bi[0].Why && strstr(bi[0].Why, "nao compilado") != 0,
                 "sem a biblioteca o decoder devia aparecer indisponivel com o motivo 'nao compilado'; aparece disponivel=%d, motivo '%s'",
                 bi[0].Available, bi[0].Why ? bi[0].Why : "");
        T_ASSERT(r, d == 0, "sem decoder compilado, media_decoder_open(AAC) devia devolver NULL");
        T_ASSERT(r, codec_plugin_module_uses(i) == 0, "nada foi aberto, mas o modulo conta %d uso(s)", codec_plugin_module_uses(i));
    }
    else
    {
        static const unsigned char ASC[2] = { 0x12, 0x10 };   // AAC-LC, 44,1 kHz, 2 canais
        MediaPacket cfg;
        int usos, recusa;

        T_ASSERT(r, bi[0].Available == 1, "o decoder esta compilado mas a lista o da como indisponivel ('%s')", bi[0].Why ? bi[0].Why : "");
        T_ASSERT(r, d != 0, "o decoder de AAC esta disponivel mas nao abriu");

        usos = codec_plugin_module_uses(indice_aac_agora());
        recusa = codec_plugin_unload(MODULO_AAC);
        memset(&cfg, 0, sizeof(cfg)); cfg.Data = (uint8_t*)ASC; cfg.Size = (int)sizeof(ASC);
        rc = (recusa == 1) ? -1 : d->SendPacket(d, &cfg);   // se o modulo saiu, o decoder ja nao existe
        if (recusa != 1) d->Close(d);

        T_ASSERT(r, usos > 0, "o decoder aberto nao foi contado como uso do modulo");
        T_ASSERT(r, recusa == -1, "descarregar com decoder aberto devolveu %d, esperado -1 (em uso)", recusa);
        T_ASSERT(r, rc == 0, "o decoder recusou um AudioSpecificConfig valido (AAC-LC, 44,1 kHz, estereo)");
        T_ASSERT(r, codec_plugin_module_uses(indice_aac_agora()) == 0, "depois do Close o modulo continua contando uso");
    }

    // Ocioso, o modulo sai; e volta sozinho quando pedem o codec de novo.
    rc = codec_plugin_unload(MODULO_AAC);
    T_ASSERT(r, rc == 1, "nao foi possivel descarregar o modulo ocioso (codigo %d)", rc);
    T_ASSERT(r, indice_aac_agora() < 0, "depois do unload o modulo continuou na lista de carregados");
    (void)media_decoder_available(MEDIA_CODEC_AAC);
    T_ASSERT(r, indice_aac_agora() >= 0, "pedir o decoder de AAC de novo nao trouxe o modulo de volta");
}
