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

#include "tests.h"
#include "media_codec.h"
#include "codec_loader.h"
#include "memory_pool.h"
#include "xplatbase.h"
#include "thread_handler.h"
#include "atomics.h"
#include "codec_plugin.h"
#include "enc_select.h"
#include "gw_path.h"
#include <string.h>
#include <stdio.h>

#define MODULE "codec_opus"

// Pede o codec (o que dispara a carga) e depois procura o modulo na lista.
static int index_of_module(void)
{
    (void)media_codec_available(MEDIA_CODEC_OPUS);
    for (int i = 0, n = codec_plugins_count(); i < n; i++)
        if (strcmp(codec_plugin_module_name(i), MODULE) == 0) return i;
    return -1;
}

// Sem pedir nada: o que esta carregado NESTE instante.
static int index_now(void)
{
    for (int i = 0, n = codec_plugins_count(); i < n; i++)
        if (strcmp(codec_plugin_module_name(i), MODULE) == 0) return i;
    return -1;
}

// Abre um encoder de Opus valido, ou 0.
static MediaEncoder* open_opus(void)
{
    MediaEncoderParams p;
    memset(&p, 0, sizeof(p));
    p.Codec = MEDIA_CODEC_OPUS;
    p.SampleRate = 48000; p.Channels = 2; p.BitrateBps = 96000;
    return media_encoder_open(&p);
}

// ---- 1) o modulo e achado sozinho ------------------------------------------

void test_is_loaded(TestResult* r)
{
    int i;

    t_start(r);

    // Ninguem carregou nada a mao: perguntar pelo Opus e o que traz o modulo. Se isto
    // falhar, o .dll/.so nao foi gerado ao lado do binario.
    i = index_of_module();
    T_ASSERT(r, i >= 0, "module '%s' was not loaded (%d module(s) in the list)",
             MODULE, codec_plugins_count());

    T_ASSERT(r, media_codec_available(MEDIA_CODEC_OPUS),
             "the module loaded but Opus does not show up as available");
}

// ---- 2) o que o plugin aloca e do pool do host -----------------------------

void test_uses_the_host_pool(TestResult* r)
{
    MemPoolStats before, after;
    MediaEncoder* e;
    XplatInstanceInfo first;
    unsigned long long allocated;

    t_start(r);
    SKIP_SE_XPLATBASE_STATIC(r);

    if (index_of_module() < 0) T_SKIP(r, "module '%s' is not loaded", MODULE);

    // Nenhum modulo pode ter trazido um segundo xplatbase junto.
    T_ASSERT(r, !xplat_instance_check(&first),
             "there is a SECOND instance of xplatbase in the process (the first came from '%s')",
             first.Module);

    memop_get_stats(&before);
    e = open_opus();
    T_ASSERT(r, e != 0, "the plugin Opus encoder did not open");
    memop_get_stats(&after);
    allocated = after.alloc_count - before.alloc_count;

    e->Close(e);

    T_ASSERT(r, allocated > 0,
             "opening the encoder INSIDE the plugin did not touch the host accounting:"
             "a sign it has another pool");
}

// ---- 3) descarregar com uso vivo e recusado --------------------------------

void test_not_unloaded_while_in_use(TestResult* r)
{
    MediaEncoder* e;
    int i, rc, uses;

    t_start(r);

    i = index_of_module();
    if (i < 0) T_SKIP(r, "module '%s' is not loaded", MODULE);

    e = open_opus();
    T_ASSERT(r, e != 0, "the Opus encoder did not open");

    i = index_of_module();
    uses = codec_plugin_module_uses(i);

    rc = codec_plugin_unload(MODULE);
    if (rc == 1) { /* ja saiu: nao da para fechar o encoder */ T_ASSERT(r, 0,
        "the module was unloaded with an OPEN encoder -- the next call into it would be"
        "in memory that no longer exists"); }

    T_ASSERT(r, uses > 0, "the open encoder was not counted as module use");
    T_ASSERT(r, rc == -1, "unloading while in use returned %d, expected -1 (in use)", rc);

    e->Close(e);

    i = index_of_module();
    T_ASSERT(r, i >= 0 && codec_plugin_module_uses(i) == 0,
             "after Close the module still counts use (%d)",
             i >= 0 ? codec_plugin_module_uses(i) : -1);
}

// ---- 4) sai e volta --------------------------------------------------------

void test_unload_and_reload(TestResult* r)
{
    int rc, vanished, voltou;

    t_start(r);

    if (index_of_module() < 0) T_SKIP(r, "module '%s' is not loaded", MODULE);

    rc = codec_plugin_unload(MODULE);
    T_ASSERT(r, rc == 1, "could not unload the idle module (code %d)", rc);

    // Olhando a lista SEM pedir nada: o modulo tem de ter saido de verdade.
    vanished = (index_now() < 0);

    // E pedir o codec de novo tem de traze-lo de volta sozinho -- e o ponto da carga sob
    // demanda: o modulo entra e sai quantas vezes for preciso na vida do processo.
    voltou = index_of_module();

    T_ASSERT(r, vanished, "after unload the module stayed in the loaded list");
    T_ASSERT(r, voltou >= 0, "asking for the codec again did not bring the module back");
    T_ASSERT(r, media_codec_available(MEDIA_CODEC_OPUS),
             "Opus did not become available again");

    {
        MediaEncoder* e = open_opus();
        T_ASSERT(r, e != 0, "after reloading, the Opus encoder no longer opens");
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

#define MODULE_AAC "codec_aac"

static int index_aac_now(void)
{
    for (int i = 0, n = codec_plugins_count(); i < n; i++)
        if (strcmp(codec_plugin_module_name(i), MODULE_AAC) == 0) return i;
    return -1;
}

void test_aac_comes_from_the_registry(TestResult* r)
{
    EncBackendInfo bi[4];
    MediaDecoder* d;
    int n, i, disp, rc;

    t_start(r);

    // Ninguem carregou nada a mao: perguntar pelo decoder de AAC e o que traz o modulo. Se
    // isto falhar, o .dll/.so nao foi gerado ao lado do binario.
    disp = media_decoder_available(MEDIA_CODEC_AAC);
    i = index_aac_now();
    T_ASSERT(r, i >= 0, "module '%s' was not loaded when asking for the AAC decoder (%d module(s) in the list)",
             MODULE_AAC, codec_plugins_count());

    // O registro lista o backend de AAC, e so no papel de decode.
    memset(bi, 0, sizeof(bi));
    n = media_decoder_list(MEDIA_CODEC_AAC, bi, 4);
    T_ASSERT(r, n == 1 && bi[0].Codec == MEDIA_CODEC_AAC && bi[0].Name && strcmp(bi[0].Name, "fdk-aac") == 0,
             "expected 1 AAC decoder ('fdk-aac') in the registry; got %d, the first '%s'",
             n, (n > 0 && bi[0].Name) ? bi[0].Name : "");
    // O mesmo modulo traz o encoder (escada de audio do HLS/DASH, RELEASE.html item 2.2.3).
    n = media_encoder_list(MEDIA_CODEC_AAC, bi + 1, 3);
    T_ASSERT(r, n == 1 && bi[1].Name && strcmp(bi[1].Name, "fdk-aac") == 0 && media_codec_available(MEDIA_CODEC_AAC) == disp,
             "expected 1 AAC encoder ('fdk-aac'), available along with the decoder (%d); got %d, the first '%s', available=%d",
             disp, n, (n > 0 && bi[1].Name) ? bi[1].Name : "", media_codec_available(MEDIA_CODEC_AAC));

    d = media_decoder_open(MEDIA_CODEC_AAC);
    if (!disp)
    {
        // Sem a biblioteca: o modulo se anuncia como nao compilado, o motivo e dito e nada abre.
        T_ASSERT(r, bi[0].Available == 0 && bi[0].Why && strstr(bi[0].Why, "not built") != 0,
                 "without the library the decoder should show as unavailable with reason 'not built'; it shows available=%d, reason '%s'",
                 bi[0].Available, bi[0].Why ? bi[0].Why : "");
        T_ASSERT(r, d == 0, "without a built decoder, media_decoder_open(AAC) should return NULL");
        T_ASSERT(r, codec_plugin_module_uses(i) == 0, "nothing was opened, but the module counts %d use(s)", codec_plugin_module_uses(i));
    }
    else
    {
        static const unsigned char ASC[2] = { 0x12, 0x10 };   // AAC-LC, 44,1 kHz, 2 canais
        MediaPacket cfg;
        int uses, refuses;

        T_ASSERT(r, bi[0].Available == 1, "the decoder is built but the list marks it unavailable ('%s')", bi[0].Why ? bi[0].Why : "");
        T_ASSERT(r, d != 0, "the AAC decoder is available but did not open");

        uses = codec_plugin_module_uses(index_aac_now());
        refuses = codec_plugin_unload(MODULE_AAC);
        memset(&cfg, 0, sizeof(cfg)); cfg.Data = (uint8_t*)ASC; cfg.Size = (int)sizeof(ASC);
        rc = (refuses == 1) ? -1 : d->SendPacket(d, &cfg);   // se o modulo saiu, o decoder ja nao existe
        if (refuses != 1) d->Close(d);

        T_ASSERT(r, uses > 0, "the open decoder was not counted as module use");
        T_ASSERT(r, refuses == -1, "unloading with an open decoder returned %d, expected -1 (in use)", refuses);
        T_ASSERT(r, rc == 0, "the decoder refused a valid AudioSpecificConfig (AAC-LC, 44.1 kHz, stereo)");
        T_ASSERT(r, codec_plugin_module_uses(index_aac_now()) == 0, "after Close the module still counts use");
    }

    // Ocioso, o modulo sai; e volta sozinho quando pedem o codec de novo.
    rc = codec_plugin_unload(MODULE_AAC);
    T_ASSERT(r, rc == 1, "could not unload the idle module (code %d)", rc);
    T_ASSERT(r, index_aac_now() < 0, "after unload the module stayed in the loaded list");
    (void)media_decoder_available(MEDIA_CODEC_AAC);
    T_ASSERT(r, index_aac_now() >= 0, "asking for the AAC decoder again did not bring the module back");
}

// ---- 5) first use by several threads at once -------------------------------
//  The first page of a server lists the devices (which looks at every codec) while the session opens
//  the encoder. Whoever arrives during the load has to wait for it: going ahead found no codec.

#define TOGETHER 8
static volatile int g_go;
typedef struct { int Opened; } FirstUse;

static xthread_result_t first_use(void* arg)
{
    FirstUse* f = (FirstUse*)arg;
    while (!g_go) { }
    MediaEncoder* e = open_opus();
    if (e) { f->Opened = 1; e->Close(e); }
    return (xthread_result_t)0;
}

void test_first_use_together(TestResult* r)
{
    t_start(r);
    if (index_of_module() < 0) T_SKIP(r, "module '%s' is not loaded", MODULE);
    int failures = 0;
    for (int round = 0; round < 20; round++)
    {
        FirstUse f[TOGETHER]; Thread* th[TOGETHER]; int st = 0;
        memset(f, 0, sizeof(f));
        if (codec_plugin_unload(MODULE) != 1) { T_ASSERT(r, 0, "round %d: the idle module did not unload", round); }
        g_go = 0;
        for (int i = 0; i < TOGETHER; i++) th[i] = thread_create(first_use, &f[i], &st);
        g_go = 1;
        for (int i = 0; i < TOGETHER; i++) if (th[i]) thread_join(&th[i]);
        for (int i = 0; i < TOGETHER; i++) failures += !f[i].Opened;
    }
    T_ASSERT(r, failures == 0, "%d of %d first uses found no encoder", failures, 20 * TOGETHER);
}

// ---- 6) a codec copied to the folder with the process running --------------
//  In a folder of the test, so as not to take the file away from the others.

#ifdef _WIN32
  #include <windows.h>
  #define FILE_NAME MODULE "_plugin.dll"
  #define SLASH "\\"
  static int own_folder(char* out, int cap)
  {
      HMODULE h = GetModuleHandleA(FILE_NAME);
      DWORD n = h ? GetModuleFileNameA(h, out, (DWORD)cap) : 0;
      char* e = n ? strrchr(out, '\\') : 0;
      if (e) *e = 0;
      return e != 0;
  }
#else
  #include <unistd.h>
  #define FILE_NAME "lib" MODULE ".so"
  #define SLASH "/"
  static int own_folder(char* out, int cap)
  {
      long n = readlink("/proc/self/exe", out, (size_t)cap - 1);
      if (n <= 0) return 0;
      out[n] = 0;
      char* e = strrchr(out, '/');
      if (e) *e = 0;
      return e != 0;
  }
#endif

static int copy_file(const char* from, const char* to)
{
    static char b[1 << 16];
    FILE* f = fopen(from, "rb"), * t = f ? fopen(to, "wb") : 0;
    size_t n;
    int ok = t != 0;
    while (ok && (n = fread(b, 1, sizeof b, f)) > 0) ok = fwrite(b, 1, n, t) == n;
    if (f) fclose(f);
    if (t && fclose(t)) ok = 0;
    return ok;
}

static int listed(const char* module, CodecModuleInfo* out)
{
    CodecModuleInfo m[16];
    int n = codec_plugins_list(m, 16);
    for (int i = 0; i < n; i++) if (strcmp(m[i].Name, module) == 0) { *out = m[i]; return 1; }
    memset(out, 0, sizeof *out);
    return 0;
}

void test_codec_copied_later(TestResult* r)
{
    char from[700], dir[700], to[800], absent[320], damaged[320];
    CodecModuleInfo m;
    EncBackendInfo b[4];
    t_start(r);
    if (index_of_module() < 0 || !own_folder(from, 600)) T_SKIP(r, "module '%s' is not loaded", MODULE);
#ifdef _WIN32
    char tmp[300]; GetTempPathA(sizeof tmp, tmp);
    snprintf(dir, sizeof dir, "%sappserver-codecs-%lu", tmp, GetCurrentProcessId());
#else
    snprintf(dir, sizeof dir, "/tmp/appserver-codecs-%d", (int)getpid());
#endif
    strcat(from, SLASH FILE_NAME);
    snprintf(to, sizeof to, "%s%s%s", dir, SLASH, FILE_NAME);
    gw_mkdir_p(dir);
    T_ASSERT(r, codec_plugin_unload(MODULE) == 1, "the idle module did not unload");
    codec_plugins_folder(dir);

    // absent
    MediaEncoder* e1 = open_opus();
    snprintf(absent, sizeof absent, "%s", media_encoder_refused());
    int n1 = media_encoder_list(MEDIA_CODEC_OPUS, b, 4);
    // there, but damaged
    FILE* f = fopen(to, "wb");
    if (f) { fputs("not a library", f); fclose(f); }
    MediaEncoder* e2 = open_opus();
    snprintf(damaged, sizeof damaged, "%s", media_codec_missing(MEDIA_CODEC_OPUS));
    listed(MODULE, &m);
    int told = m.Installed && !m.Loaded && m.Error[0];
    // there
    int copied = copy_file(from, to);
    int n2 = media_encoder_list(MEDIA_CODEC_OPUS, b, 4);
    MediaEncoder* e3 = open_opus();
    int opened = e3 != 0;
    char after[320];
    snprintf(after, sizeof after, "%s", media_codec_missing(MEDIA_CODEC_OPUS));
    if (e3) e3->Close(e3);
    int out = codec_plugin_unload(MODULE), gone = remove(to) == 0;
    codec_plugins_folder(0);
    gw_rmtree(dir);
    int back = index_of_module() >= 0;

    T_ASSERT(r, !e1 && !e2, "an encoder opened without the module");
    T_ASSERT(r, strstr(absent, "not installed") != 0, "the message without the file: '%s'", absent);
    T_ASSERT(r, strstr(damaged, "did not load") != 0 && told, "the message with a damaged file: '%s' (listed with an error: %d)", damaged, told);
    T_ASSERT(r, copied && opened && !after[0], "the file copied later was not used (copied %d, opened %d, '%s')", copied, opened, after);
    T_ASSERT(r, n1 == 0 && n2 == 1, "the list of encoders showed %d before the copy and %d after it", n1, n2);
    T_ASSERT(r, out == 1 && gone, "after the unload (%d) the file could not be deleted", out);
    T_ASSERT(r, back, "the module of the usual folder did not come back");
}

// ---- 7) removal ------------------------------------------------------------

void test_blocked_codec(TestResult* r)
{
    CodecModuleInfo m;
    t_start(r);
    if (index_of_module() < 0) T_SKIP(r, "module '%s' is not loaded", MODULE);
    MediaEncoder* e = open_opus();
    T_ASSERT(r, e != 0, "the Opus encoder did not open");
    codec_plugin_block(MODULE, 1);
    MediaEncoder* other = open_opus();
    MediaDecoder* dec = media_decoder_open(MEDIA_CODEC_OPUS);
    char why[320];
    snprintf(why, sizeof why, "%s", media_encoder_refused());
    int available = media_codec_available(MEDIA_CODEC_OPUS), busy = codec_plugin_unload(MODULE);
    e->Close(e);                                    // what was open goes on, and closes as always
    int out = codec_plugin_unload(MODULE);
    MediaEncoder* late = open_opus();
    int stayed_out = index_now() < 0;
    listed(MODULE, &m);
    codec_plugin_block(MODULE, 0);
    MediaEncoder* again = open_opus();
    int back = again != 0;
    if (again) again->Close(again);

    T_ASSERT(r, !other && !dec && !available, "a blocked module opened a codec");
    T_ASSERT(r, strstr(why, "removed") != 0, "the message of a removed codec: '%s'", why);
    T_ASSERT(r, busy == -1 && out == 1, "unload in use returned %d (expected -1), and idle %d (expected 1)", busy, out);
    T_ASSERT(r, !late && stayed_out, "the module came back while blocked");
    T_ASSERT(r, m.Blocked && m.Installed && !m.Loaded, "listed as blocked %d, installed %d, loaded %d", m.Blocked, m.Installed, m.Loaded);
    T_ASSERT(r, back, "released, the codec did not open");
}

#define MANY 400

void test_many_uses_and_owners(TestResult* r)
{
    static MediaEncoder* e[MANY];
    uint32_t o[8] = { 0 };
    int opened = 0, early = 0;
    t_start(r);
    if (index_of_module() < 0) T_SKIP(r, "module '%s' is not loaded", MODULE);
    for (int i = 0; i < MANY; i++)
    {
        codec_use_owner(i % 2 ? 7u : 9u);
        e[i] = open_opus();
        opened += e[i] != 0;
    }
    codec_use_owner(0);
    int uses = codec_plugin_module_uses(index_now()), n = codec_plugin_users(MODULE, o, 8);
    int right = n == 2 && (o[0] == 7 || o[1] == 7) && (o[0] == 9 || o[1] == 9);
    for (int i = 1; i < MANY; i += 2) if (e[i]) e[i]->Close(e[i]);
    int n9 = codec_plugin_users(MODULE, o, 8), only9 = n9 == 1 && o[0] == 9;
    for (int i = 0; i < MANY; i += 2)
    {
        early += codec_plugin_unload(MODULE) != -1;
        if (e[i]) e[i]->Close(e[i]);
    }
    int out = codec_plugin_unload(MODULE);
    T_ASSERT(r, opened == MANY && uses == MANY, "%d of %d opened and %d counted", opened, MANY, uses);
    T_ASSERT(r, right && only9, "wrong owners: %d with both, %d after closing one's", n, n9);
    T_ASSERT(r, early == 0 && out == 1, "unloaded %d times in use; idle returned %d", early, out);
}

// The removal beside threads that open, ask and list all the time.
static xatomic_int g_over;
typedef struct { int Opened, Refused; } Busy;

static xthread_result_t busy_thread(void* arg)
{
    Busy* b = (Busy*)arg;
    EncBackendInfo bi[4];
    while (!atomic_get_inline(&g_over))
    {
        MediaEncoder* e = open_opus();
        if (e) { b->Opened++; e->Close(e); } else b->Refused++;
        (void)media_decoder_available(MEDIA_CODEC_OPUS);
        int n = media_encoder_list(MEDIA_CODEC_OPUS, bi, 4);
        for (int i = 0; i < n && i < 4; i++) if (!bi[i].Name || !bi[i].Name[0]) b->Refused += 1000000;
    }
    return (xthread_result_t)0;
}

void test_unload_beside_openings(TestResult* r)
{
    Busy b[6];
    Thread* th[6];
    int st = 0, out = 0, opened = 0, refused = 0;
    t_start(r);
    if (index_of_module() < 0) T_SKIP(r, "module '%s' is not loaded", MODULE);
    memset(b, 0, sizeof b);
    atomic_set_inline(&g_over, 0);
    for (int i = 0; i < 6; i++) th[i] = thread_create(busy_thread, &b[i], &st);
    for (int i = 0; i < 1500; i++) { out += codec_plugin_unload(MODULE) == 1; if (i % 8 == 0) xsleep_ms(1); }
    atomic_set_inline(&g_over, 1);
    for (int i = 0; i < 6; i++) { if (th[i]) thread_join(&th[i]); opened += b[i].Opened; refused += b[i].Refused; }
    T_ASSERT(r, out > 10, "only %d removals: the test did not provoke the race", out);
    T_ASSERT(r, refused == 0, "%d openings failed beside %d removals (%d worked)", refused, out, opened);
}

// Every module of the build leaves after having been used, and comes back.
void test_every_module_unloads(TestResult* r)
{
    static const MediaCodec C[] = { MEDIA_CODEC_H264, MEDIA_CODEC_H265, MEDIA_CODEC_VP9, MEDIA_CODEC_AV1, MEDIA_CODEC_AAC, MEDIA_CODEC_OPUS };
    static const char* const N[] = { "codec_h264", "codec_h265", "codec_vp9", "codec_av1", "codec_aac", MODULE };
    char bad[300] = "";
    int tried = 0;
    t_start(r);
    for (int round = 0; round < 2; round++)
        for (int i = 0; i < 6; i++)
        {
            MediaEncoderParams p;
            memset(&p, 0, sizeof p);
            p.Codec = C[i]; p.Accel = MEDIA_ACCEL_SOFTWARE;
            p.Width = 320; p.Height = 180; p.Fps = 30; p.BitrateBps = i < 4 ? 300000 : 96000;
            p.SampleRate = 48000; p.Channels = 2; p.SpeedPreset = 8; p.Threads = 2;
            MediaEncoder* e = media_encoder_open(&p);
            if (!e) continue;
            MediaDecoder* d = media_decoder_open(C[i]);
            if (i < 4)
            {
                static uint8_t yuv[320 * 180 * 3 / 2];
                memset(yuv, 100, sizeof yuv);
                for (int f = 0; f < 6; f++)
                {
                    MediaFrame m; MediaPacket k;
                    memset(&m, 0, sizeof m);
                    m.Kind = MEDIA_KIND_VIDEO; m.Width = 320; m.Height = 180; m.Pts = f; m.KeyFrame = f == 0;
                    m.Y = yuv; m.U = yuv + 57600; m.V = yuv + 72000; m.StrideY = 320; m.StrideU = m.StrideV = 160;
                    e->SendFrame(e, f < 5 ? &m : 0);
                    while (e->ReceivePacket(e, &k) == 1) { }
                }
            }
            e->Close(e);
            if (d) d->Close(d);
            tried++;
            int rc = codec_plugin_unload(N[i]);
            if (rc != 1) { size_t n = strlen(bad); snprintf(bad + n, sizeof bad - n, " %s (%d)", N[i], rc); }
        }
    if (!tried) T_SKIP(r, "no codec module here");
    T_ASSERT(r, !bad[0], "did not unload:%s", bad);
    T_ASSERT(r, tried % 2 == 0, "a module did not come back in the second round (%d)", tried);
}
