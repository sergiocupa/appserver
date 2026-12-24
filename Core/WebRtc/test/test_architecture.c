//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  Grupo Arquitetura (etapa 0.4): a regra de camadas do projeto WebRtc.
//
//  Le todos os .c/.h das pastas de camada (WEBRTC_ROOT vem do build) e confere:
//    - um arquivo so inclui "camada/..." de camada de nivel MENOR ou da propria camada;
//    - so crypto/ inclui <openssl/...> (a BoringSSL fica atras da nossa camada);
//    - toda pasta da raiz com fonte C e uma camada conhecida (pasta nova tem de entrar aqui);
//    - todo .c que define um destrutor publico (void wrtc_..._destroi/_fecha) tem contador de
//      objetos vivos, e cada tipo conta mesmo (cria +1, destroi volta).
//  Antes de olhar o projeto, o verificador e testado com linhas forjadas: um verificador
//  que nunca acusa daria verde para sempre.

#ifndef _CRT_SECURE_IN_WARNINGS
#define _CRT_SECURE_IN_WARNINGS
#endif

#include "cases.h"
#include "base/wrtc_base.h"
#include "crypto/wrtc_crypto.h"
#include "base/wrtc_udp.h"
#include "base/wrtc_timer.h"
#include "sdp/wrtc_sdp.h"
#include "turn/wrtc_turn.h"
#include "ice/wrtc_ice.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

#ifndef WEBRTC_ROOT
#error "WEBRTC_ROOT (WebRtc folder) must come from the build"
#endif

typedef struct { const char* folder; int level; } Layer;

static const Layer LAYERS[] = {
    { "base", 0 }, { "crypto", 1 },
    { "stun", 2 }, { "sdp", 2 }, { "rtp", 2 }, { "sctp", 2 },
    { "turn", 3 }, { "dtls", 3 }, { "srtp", 3 }, { "media", 3 }, { "datachannel", 3 },
    { "ice", 4 }, { "engine", 4 },
    { "connection", 5 }, { "direct", 5 },
};

/* A biblioteca do cliente da sessao direta (fase 6) leva base, cripto, rtp, srtp, midia, motor e
 * direto: direct/ nao pode depender das camadas que so o WebRTC usa. */
static const char* OUTSIDE_OF_DIRECT[] = { "stun", "sdp", "sctp", "turn", "dtls", "datachannel", "ice", "connection" };
/* Camadas da biblioteca do cliente (wrtc_client, 6.7): nenhuma inclui as de cima, nem o motor DTLS
 * da crypto/ (que fica so no WebRtc completo). */
static const char* CLIENT[] = { "base", "crypto", "rtp", "srtp", "media", "engine", "direct" };
#define NCLIENTE ((int)(sizeof(CLIENT) / sizeof(CLIENT[0])))
static const char* g_file = "";                       /* nome do arquivo que esta sendo conferido */
static int of_client(const char* owner)
{
    for (int i = 0; i < NCLIENTE; i++) if (strcmp(owner, CLIENT[i]) == 0) return 1;
    return 0;
}
#define NFORA_DIRECT ((int)(sizeof(OUTSIDE_OF_DIRECT) / sizeof(OUTSIDE_OF_DIRECT[0])))
#define NCAMADAS ((int)(sizeof(LAYERS) / sizeof(LAYERS[0])))

/* Pastas da raiz que nao sao camada. */
static const char* OUTSIDE[] = { "test", "third_party", "x64", "cmake", "build", "docs", ".vs" };
#define NFORA ((int)(sizeof(OUTSIDE) / sizeof(OUTSIDE[0])))

static int level_of(const char* folder, size_t n)
{
    for (int i = 0; i < NCAMADAS; i++)
        if (strlen(LAYERS[i].folder) == n && strncmp(LAYERS[i].folder, folder, n) == 0) return LAYERS[i].level;
    return -1;
}

static int ends_with_h(const char* s) { size_t a = strlen(s); return a >= 2 && strcmp(s + a - 2, ".h") == 0; }

/* Confere uma linha de um arquivo da camada 'dona'. Devolve 0 se ok, ou 1 e escreve o motivo. */
static int check_line(const char* owner, const char* line, char* reason, size_t cap)
{
    const char* p = line;
    while (*p == ' ' || *p == '\t') p++;
    /* A1 (pendencia 4.7): cabecalho da biblioteca nao declara funcao "de teste" (wrtc_..._teste...);
     * o que os testes precisam da biblioteca e diagnostico com nome e contrato (wrtc_..._diag_...). */
    if (ends_with_h(g_file) && strncmp(p, "#", 1) != 0 && strstr(p, "wrtc_") && strchr(p, '('))
    {
        const char* w = strstr(p, "wrtc_");
        const char* par = strchr(w, '(');
        const char* t = strstr(w, "test");
        if (t && t < par)
        {
            snprintf(reason, cap, "%s/%s declares a test function (%.*s): use a diagnostic with a name and a contract", owner, g_file, (int)(par - w), w);
            return 1;
        }
    }
    if (*p != '#') return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "include", 7) != 0) return 0;
    p += 7;
    while (*p == ' ' || *p == '\t') p++;

    int level_owner = level_of(owner, strlen(owner));
    if (*p == '<')
    {
        if (strncmp(p + 1, "openssl/", 8) == 0 && strcmp(owner, "crypto") != 0)
        {
            snprintf(reason, cap, "%s/ includes BoringSSL (%s): only crypto/ may", owner, p);
            return 1;
        }
        return 0;
    }
    if (*p != '"') return 0;
    p++;
    const char* slash = strchr(p, '/');
    const char* end = strchr(p, '"');
    if (!slash || !end || slash > end) return 0;          /* sem camada no caminho (xplatbase etc.) */
    if (strncmp(p, "test/", 5) == 0)
    {
        snprintf(reason, cap, "%s/ includes test/ (%.*s): the library does not depend on the tests", owner, (int)(end - p), p);
        return 1;
    }
    if (of_client(owner))
    {
        for (int i = 0; i < NFORA_DIRECT; i++)
            if ((size_t)(slash - p) == strlen(OUTSIDE_OF_DIRECT[i]) && strncmp(p, OUTSIDE_OF_DIRECT[i], (size_t)(slash - p)) == 0)
            {
                snprintf(reason, cap, "%s/ includes %s/: the client library (wrtc_client) does not take WebRTC", owner, OUTSIDE_OF_DIRECT[i]);
                return 1;
            }
        if (strncmp(p, "crypto/wrtc_dtls_engine.h\"", 25) == 0 && strcmp(g_file, "wrtc_dtls_engine.c") != 0)
        {
            snprintf(reason, cap, "%s/ includes the DTLS engine: the client library (wrtc_client) does not take it", owner);
            return 1;
        }
    }
    int level_target = level_of(p, (size_t)(slash - p));
    if (level_target < 0) return 0;                          /* pasta que nao e camada */
    if ((size_t)(slash - p) == strlen(owner) && strncmp(p, owner, strlen(owner)) == 0) return 0;  /* propria camada */
    if (level_target < level_owner) return 0;
    snprintf(reason, cap, "%s/ (level %d) includes %.*s/ (level %d)", owner, level_owner, (int)(slash - p), p, level_target);
    return 1;
}

typedef struct { int files; int violations; char first[400]; int only_openssl; int counters; int destructors; } Scan;

/* Define (nao so declara) um destrutor publico: linha "void wrtc_..._destroi(" ou "_fecha(" sem ';'. */
static int define_destructor(const char* text)
{
    for (const char* line = text; line && *line; )
    {
        const char* end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line) : strlen(line);
        if (n > 10 && strncmp(line, "void wrtc_", 10) == 0)
        {
            const char* par = (const char*)memchr(line, '(', n);
            int prototype = memchr(line, ';', n) != NULL;
            if (par && !prototype && ((par - line >= 8 && strncmp(par - 8, "_destroy", 8) == 0) ||
                                      (par - line >= 6 && strncmp(par - 6, "_close", 6) == 0)))
                return 1;
        }
        line = end ? end + 1 : NULL;
    }
    return 0;
}

static int missing_counter(const char* text) { return define_destructor(text) && !strstr(text, "WRTC_COUNTER("); }

static void check_counter(const char* path, Scan* v)
{
    FILE* f = fopen(path, "rb");
    if (!f) return;
    char* text = (char*)malloc(512 * 1024);
    size_t n = text ? fread(text, 1, 512 * 1024 - 1, f) : 0;
    fclose(f);
    if (!text) return;
    text[n] = '\0';
    v->files++;
    if (define_destructor(text)) v->destructors++;
    if (missing_counter(text))
    {
        v->violations++;
        const char* base = strrchr(path, '/');
        if (strlen(v->first) < sizeof(v->first) - 80)
        {
            if (v->first[0]) strcat(v->first, ", ");
            strncat(v->first, base ? base + 1 : path, 60);
        }
    }
    free(text);
}

static int ends_with(const char* s, const char* suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

static void check_file(const char* owner, const char* path, Scan* v)
{
    if (v->counters)
    {
        if (ends_with(path, ".c")) check_counter(path, v);
        return;
    }
    FILE* f = fopen(path, "rb");
    char line[1024], reason[256];
    int n = 0;
    if (!f) return;
    v->files++;
    const char* name = strrchr(path, '/');
    g_file = name ? name + 1 : path;
    while (fgets(line, sizeof line, f))
    {
        n++;
        if (check_line(owner, line, reason, sizeof reason))
        {
            if (v->only_openssl && !strstr(reason, "BoringSSL")) continue;
            if (!v->only_openssl && strstr(reason, "BoringSSL")) continue;
            v->violations++;
            if (strlen(v->first) < sizeof(v->first) - 120)
            {
                const char* base = strrchr(path, '/');
                char item[200];
                snprintf(item, sizeof item, "%s%.60s:%d %.120s", v->first[0] ? "; " : "", base ? base + 1 : path, n, reason);
                strcat(v->first, item);
            }
        }
    }
    fclose(f);
}

/* Percorre a pasta (recursiva) e confere os .c/.h. */
static void scan(const char* owner, const char* folder, Scan* v)
{
    char path[1024];
#ifdef _WIN32
    WIN32_FIND_DATAA d;
    snprintf(path, sizeof path, "%s/*", folder);
    HANDLE h = FindFirstFileA(path, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (d.cFileName[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s", folder, d.cFileName);
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) scan(owner, path, v);
        else if (ends_with(d.cFileName, ".c") || ends_with(d.cFileName, ".h")) check_file(owner, path, v);
    } while (FindNextFileA(h, &d));
    FindClose(h);
#else
    DIR* dir = opendir(folder);
    struct dirent* e;
    struct stat st;
    if (!dir) return;
    while ((e = readdir(dir)) != NULL)
    {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%s/%s", folder, e->d_name);
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) scan(owner, path, v);
        else if (ends_with(e->d_name, ".c") || ends_with(e->d_name, ".h")) check_file(owner, path, v);
    }
    closedir(dir);
#endif
}

static void scan_project(Scan* v)
{
    char folder[1024];
    for (int i = 0; i < NCAMADAS; i++)
    {
        snprintf(folder, sizeof folder, "%s/%s", WEBRTC_ROOT, LAYERS[i].folder);
        scan(LAYERS[i].folder, folder, v);
    }
}

/* Pastas da raiz que tem fonte C mas nao sao camada nem estao em FORA. */
static int pastas_odd(char* list, size_t cap)
{
    int n = 0;
    list[0] = '\0';
#ifdef _WIN32
    char path[1024];
    WIN32_FIND_DATAA d;
    snprintf(path, sizeof path, "%s/*", WEBRTC_ROOT);
    HANDLE h = FindFirstFileA(path, &d);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        const char* name = d.cFileName;
        if (name[0] == '.' || !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
#else
    DIR* dir = opendir(WEBRTC_ROOT);
    struct dirent* e;
    struct stat st;
    char path[1024];
    if (!dir) return 0;
    while ((e = readdir(dir)) != NULL)
    {
        const char* name = e->d_name;
        snprintf(path, sizeof path, "%s/%s", WEBRTC_ROOT, name);
        if (name[0] == '.' || stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
#endif
        int known = level_of(name, strlen(name)) >= 0;
        for (int i = 0; i < NFORA && !known; i++) if (strcmp(name, OUTSIDE[i]) == 0) known = 1;
        if (!known)
        {
            Scan v;
            char folder[1024];
            memset(&v, 0, sizeof v);
            snprintf(folder, sizeof folder, "%s/%s", WEBRTC_ROOT, name);
            scan("?", folder, &v);
            if (v.files > 0)
            {
                n++;
                if (strlen(list) + strlen(name) + 3 < cap) { if (list[0]) strcat(list, ", "); strcat(list, name); }
            }
        }
#ifdef _WIN32
    } while (FindNextFileA(h, &d));
    FindClose(h);
#else
    }
    closedir(dir);
#endif
    return n;
}

void test_architecture_layers(TestResult* r)
{
    char reason[256], odd[256];
    Scan v;
    t_start(r);

    /* o verificador acusa o que deve (e nao acusa o que pode) */
    T_ASSERT(r, check_line("base", "#include \"connection/x.h\"", reason, sizeof reason) == 1, "the checker did not report base/ including connection/");
    T_ASSERT(r, check_line("stun", "  #  include \"sdp/x.h\"", reason, sizeof reason) == 1, "the checker did not report stun/ including sdp/ (same level)");
    T_ASSERT(r, check_line("ice", "#include \"turn/x.h\"", reason, sizeof reason) == 0, "verificador acusou ice/ incluindo turn/ (permitido)");
    T_ASSERT(r, check_line("srtp", "#include \"srtp/y.h\"", reason, sizeof reason) == 0, "the checker reported the layer itself");
    T_ASSERT(r, check_line("base", "#include \"xplatbase.h\"", reason, sizeof reason) == 0, "the checker reported an include without a layer");
    T_ASSERT(r, check_line("connection", "#include \"test/x.h\"", reason, sizeof reason) == 1, "the checker did not report connection/ including test/");
    T_ASSERT(r, check_line("direct", "#include \"ice/x.h\"", reason, sizeof reason) == 1, "the checker did not report direct/ including ice/");
    T_ASSERT(r, check_line("direct", "#include \"connection/x.h\"", reason, sizeof reason) == 1, "the checker did not report direct/ including connection/ (same level and outside the client)");
    T_ASSERT(r, check_line("direct", "#include \"engine/x.h\"", reason, sizeof reason) == 0, "verificador acusou direct/ incluindo engine/ (permitido)");
    T_ASSERT(r, check_line("direct", "#include \"media/x.h\"", reason, sizeof reason) == 0, "verificador acusou direct/ incluindo media/ (permitido)");
    T_ASSERT(r, check_line("connection", "#include \"engine/x.h\"", reason, sizeof reason) == 0, "verificador acusou connection/ incluindo engine/ (permitido)");
    /* biblioteca do cliente: media/ incluindo sdp/ passaria pelo nivel, mas a wrtc_client nao leva o sdp */
    T_ASSERT(r, check_line("media", "#include \"sdp/x.h\"", reason, sizeof reason) == 1, "the checker did not report media/ including sdp/ (outside the client library)");
    g_file = "wrtc_connection.h";
    T_ASSERT(r, check_line("connection", "int wrtc_connection_test_prepare(WrtcConnection* c);", reason, sizeof reason) == 1, "the checker did not report a test function in a header");
    T_ASSERT(r, check_line("connection", "int wrtc_connection_diag_near_wrap(WrtcConnection* c);", reason, sizeof reason) == 0, "the checker reported a diagnostic");
    T_ASSERT(r, check_line("connection", "    int test_;   /* wrtc_x(...) */", reason, sizeof reason) == 0, "the checker reported a field with 'test' before the function name");
    g_file = "wrtc_connection.c";
    T_ASSERT(r, check_line("connection", "static int wrtc_test_internal(void) { return 0; }", reason, sizeof reason) == 0, "checker flagged a function in a .c (only the header counts)");
    g_file = "wrtc_srtp.c";
    T_ASSERT(r, check_line("srtp", "#include \"crypto/wrtc_dtls_engine.h\"", reason, sizeof reason) == 1, "the checker did not report srtp/ including the DTLS engine");
    T_ASSERT(r, check_line("dtls", "#include \"crypto/wrtc_dtls_engine.h\"", reason, sizeof reason) == 0, "the checker reported dtls/ including the DTLS engine (allowed)");
    g_file = "wrtc_dtls_engine.c";
    T_ASSERT(r, check_line("crypto", "#include \"crypto/wrtc_dtls_engine.h\"", reason, sizeof reason) == 0, "the checker reported the DTLS engine itself");

    memset(&v, 0, sizeof v);
    scan_project(&v);
    T_ASSERT(r, v.files >= 4, "only %d file(s) read in %s: is the root right?", v.files, WEBRTC_ROOT);
    T_ASSERT(r, v.violations == 0, "%d layer violation(s): %s", v.violations, v.first);
    T_ASSERT(r, pastas_odd(odd, sizeof odd) == 0, "folder with C sources that is not a layer (register it in CAMADAS): %s", odd);
}

void test_architecture_only_crypto_includes_boringssl(TestResult* r)
{
    char reason[256];
    Scan v;
    t_start(r);
    T_ASSERT(r, check_line("srtp", "#include <openssl/aes.h>", reason, sizeof reason) == 1, "the checker did not report srtp/ including BoringSSL");
    T_ASSERT(r, check_line("crypto", "#include <openssl/aes.h>", reason, sizeof reason) == 0, "the checker reported crypto/ including BoringSSL");

    memset(&v, 0, sizeof v);
    v.only_openssl = 1;
    scan_project(&v);
    T_ASSERT(r, v.files >= 4, "only %d file(s) read", v.files);
    T_ASSERT(r, v.violations == 0, "%d BoringSSL include(s) outside crypto/: %s", v.violations, v.first);
}

void test_architecture_destructor_has_counter(TestResult* r)
{
    Scan v;
    t_start(r);
    /* o verificador acusa o que deve */
    T_ASSERT(r, missing_counter("int x;\nvoid wrtc_x_destroy(X* x)\n{\n}\n") == 1, "did not report destroy without a counter");
    T_ASSERT(r, missing_counter("void wrtc_y_close(Y* y)\n{\n}\n") == 1, "did not report close without a counter");
    T_ASSERT(r, missing_counter("static WrtcCounter g = WRTC_COUNTER(\"X\");\nvoid wrtc_x_destroy(X* x)\n{\n}\n") == 0, "reported one with a counter");
    T_ASSERT(r, missing_counter("void wrtc_x_destroy(X* x);\n") == 0, "reported a prototype");
    T_ASSERT(r, missing_counter("int wrtc_x_close(X* x)\n{\n}\nvoid wrtc_x_count(void)\n") == 0, "reported what is not a destructor");

    memset(&v, 0, sizeof v);
    v.counters = 1;
    scan_project(&v);
    T_ASSERT(r, v.destructors >= 6, "only %d file(s) with a destructor: is the scan right?", v.destructors);
    T_ASSERT(r, v.violations == 0, "destructor without a live object counter in: %s", v.first);
}

static long long alive(const char* name) { return wrtc_counter_live(wrtc_counter_find(name)); }

/* Fotografia de varios contadores de uma vez. */
#define NOMES_CRYPTO 7
static const char* CRYPTO[NOMES_CRYPTO] = { "WrtcCertificate", "BoringSSL X509", "BoringSSL EVP_PKEY", "BoringSSL EVP_PKEY_CTX",
                                            "BoringSSL BIGNUM", "BoringSSL buffer DER", "WrtcHmac" };

void test_architecture_each_type_count(TestResult* r)
{
    long long a, d, f;
    t_start(r);
#define CHECK(name, create, destroy) do { a = alive(name); create; d = alive(name); destroy; f = alive(name); \
        T_ASSERT(r, d == a + 1 && f == a, "%s: before %lld, created %lld, destroyed %lld", name, a, d, f); } while (0)

    WrtcAddress l;
    int error = 0;
    wrtc_address_loopback(&l, 4, 0);
    WrtcUdp* u = NULL;
    CHECK("WrtcUdp", u = wrtc_udp_open(&l, &error), wrtc_udp_close(u));
    WrtcTimers* t = NULL;
    CHECK("WrtcTimers", t = wrtc_timers_create(), wrtc_timers_destroy(t));
    WrtcSdp* s = NULL;
    CHECK("WrtcSdp", s = wrtc_sdp_create(), wrtc_sdp_destroy(s));
    WrtcTurnClient* tc = NULL;
    CHECK("WrtcTurnClient", tc = wrtc_turn_create(&l, "u", "p"), wrtc_turn_destroy(tc));
    WrtcAesCtr* ac = NULL;
    static const uint8_t k16[16] = { 1, 2, 3 };
    CHECK("WrtcAesCtr", ac = wrtc_aes_ctr_create(k16, 16), wrtc_aes_ctr_destroy(ac));

    /* objetos com BoringSSL dentro: o nosso e o dela sobem e voltam juntos */
    long long g0 = alive("WrtcAead"), b0 = alive("BoringSSL EVP_AEAD_CTX");
    WrtcAead* ae = wrtc_aead_gcm_create(k16, 16);
    T_ASSERT(r, ae && alive("WrtcAead") == g0 + 1 && alive("BoringSSL EVP_AEAD_CTX") == b0 + 1, "WrtcAead and EVP_AEAD_CTX counted");
    wrtc_aead_destroy(ae);
    T_ASSERT(r, alive("WrtcAead") == g0 && alive("BoringSSL EVP_AEAD_CTX") == b0, "and returned");

    long long h0 = alive("WrtcHmac"), hb0 = alive("BoringSSL HMAC_CTX");
    WrtcHmac* h = wrtc_hmac_sha1_create(k16, 16);
    T_ASSERT(r, h && alive("WrtcHmac") == h0 + 1 && alive("BoringSSL HMAC_CTX") == hb0 + 1, "WrtcHmac and HMAC_CTX counted");
    wrtc_hmac_destroy(h);
    T_ASSERT(r, alive("WrtcHmac") == h0 && alive("BoringSSL HMAC_CTX") == hb0, "and returned");

    long long c0[NOMES_CRYPTO];
    for (int i = 0; i < NOMES_CRYPTO; i++) c0[i] = alive(CRYPTO[i]);
    WrtcCertificate* cert = wrtc_certificate_generate();
    T_ASSERT(r, cert != NULL, "gerar certificado");
    T_ASSERT(r, alive("WrtcCertificate") == c0[0] + 1 && alive("BoringSSL X509") == c0[1] + 1 && alive("BoringSSL EVP_PKEY") == c0[2] + 1,
             "live certificate: ours, the X509 and the key");
    T_ASSERT(r, alive("BoringSSL EVP_PKEY_CTX") == c0[3] && alive("BoringSSL BIGNUM") == c0[4] && alive("BoringSSL buffer DER") == c0[5],
             "the generation temporaries already returned");
    T_ASSERT(r, wrtc_counter_find("BoringSSL EVP_PKEY_CTX") && wrtc_counter_find("BoringSSL BIGNUM") && wrtc_counter_find("BoringSSL buffer DER"),
             "and were counted (the type exists in the list)");
    wrtc_certificate_destroy(cert);
    for (int i = 0; i < NOMES_CRYPTO; i++)
        T_ASSERT(r, alive(CRYPTO[i]) == c0[i], "%s did not return to the previous value", CRYPTO[i]);

    /* aninhado: o agente ICE cria um cliente TURN por base x servidor e o destroi junto */
    long long i0 = alive("WrtcIceAgent"), t0 = alive("WrtcTurnClient");
    WrtcIceAgent* ag = wrtc_ice_create(NULL);
    WrtcAddress b, srv;
    wrtc_address_from_text(&b, "192.0.2.1", 5000);
    wrtc_address_from_text(&srv, "198.51.100.1", 3478);
    T_ASSERT(r, ag && wrtc_ice_add_base(ag, &b) == 0 && wrtc_ice_server_turn(ag, &srv, "u", "p") == 0 && wrtc_ice_gather(ag, 0) == WRTC_OK, "agente");
    T_ASSERT(r, alive("WrtcIceAgent") == i0 + 1 && alive("WrtcTurnClient") == t0 + 1, "the agent and its TURN client");
    wrtc_ice_destroy(ag);
    T_ASSERT(r, alive("WrtcIceAgent") == i0 && alive("WrtcTurnClient") == t0, "destroying the agent takes the TURN client");
#undef CHECK
}

void test_architecture_liga_boringssl(TestResult* r)
{
    t_start(r);
    const char* b = wrtc_crypto_library();
    T_ASSERT(r, b && strncmp(b, "BoringSSL", 9) == 0, "unexpected crypto library: %s", b ? b : "(null)");
}
