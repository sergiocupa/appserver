//  Fronteiras entre as camadas do servidor, verificadas no CODIGO-FONTE.
//
//  As camadas so valem se ninguem as atravessar "so desta vez". Este teste le os fontes e
//  falha, com arquivo e linha, quando uma regra e quebrada:
//
//    L0/L1 (Core/appserver/src/net)   : unica que fala com sockets
//    L2    (Core/appserver/src/http)  : HTTP; nao conhece rotas, topicos nem jobs
//    L3    (Core/appserver/src/*.c)   : aplicacao do servidor; nao mexe em socket
//    L4    (test/appservertester): controllers; so appserver.h
//
//  Regras:
//    R1  API de socket (send/recv/accept/closesocket/shutdown/poll/epoll/select) so em net/
//    R2  linha de status HTTP ("HTTP/1.1 ...") so no formatador (http/http_response.c)
//    R3  controllers nao incluem internos (src/net, src/http, net_compat) nem usam o socket
//    R4  net/ nao conhece HTTP (nem http/, nem appserver.h, nem "HTTP/1")
//    R5  http/ nao chama a aplicacao (topicos, jobs, rotas)

#include "tests.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#ifdef _WIN32
  #include <windows.h>
#else
  #include <dirent.h>
#endif

static char g_root[1024];

// Raiz do repositorio a partir deste arquivo: <raiz>/test/unittests/test_boundaries.c
static int find_root(void)
{
    snprintf(g_root, sizeof(g_root), "%s", __FILE__);
    for (char* p = g_root; *p; p++) if (*p == '\\') *p = '/';
    for (int k = 0; k < 3; k++)
    {
        char* b = strrchr(g_root, '/');
        if (!b) return 0;
        *b = 0;
    }
    return 1;
}

typedef struct { char Arq[256]; int Line; char Snippet[120]; const char* Rule; } Violation;
static Violation g_v[64];
static int g_nv;

static void violates(const char* rule, const char* arq, int line, const char* l)
{
    if (g_nv >= 64) return;
    Violation* v = &g_v[g_nv++];
    v->Rule = rule; v->Line = line;
    snprintf(v->Arq, sizeof(v->Arq), "%s", arq + strlen(g_root) + 1);
    int n = 0; while (*l == ' ' || *l == '\t') l++;
    while (l[n] && l[n] != '\n' && l[n] != '\r' && n < 110) { v->Snippet[n] = l[n]; n++; }
    v->Snippet[n] = 0;
}

// 'tok(' como chamada: antes dele nao pode vir letra, digito, '_' nem '.' / '>' (membro).
static int chama(const char* l, const char* tok)
{
    size_t n = strlen(tok);
    for (const char* p = strstr(l, tok); p; p = strstr(p + 1, tok))
    {
        char a = p == l ? ' ' : p[-1];
        if (isalnum((unsigned char)a) || a == '_' || a == '.' || a == '>') continue;
        if (p[n] == '(') return 1;
        const char* q = p + n; while (*q == ' ') q++;
        if (*q == '(') return 1;
    }
    return 0;
}

// Linha de comentario (so o comeco importa: o codigo do projeto comenta com // no inicio).
static int comment(const char* l)
{
    while (*l == ' ' || *l == '\t') l++;
    return (l[0] == '/' && (l[1] == '/' || l[1] == '*')) || l[0] == '*';
}

typedef void (*VerifyLine)(const char* arq, int line, const char* l);

static void scan_file(const char* arq, VerifyLine fn)
{
    FILE* f = fopen(arq, "rb");
    if (!f) return;
    char l[4096]; int n = 0;
    while (fgets(l, sizeof(l), f)) { n++; if (!comment(l)) fn(arq, n, l); }
    fclose(f);
}

static int ends(const char* s, const char* suf) { size_t a = strlen(s), b = strlen(suf); return a >= b && !strcmp(s + a - b, suf); }

static void scan_folder(const char* rel, VerifyLine fn)
{
    char dir[1300]; snprintf(dir, sizeof(dir), "%s/%s", g_root, rel);
#ifdef _WIN32
    char pad[1400]; snprintf(pad, sizeof(pad), "%s/*", dir);
    WIN32_FIND_DATAA d; HANDLE h = FindFirstFileA(pad, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!ends(d.cFileName, ".c") && !ends(d.cFileName, ".h")) continue;
        char a[1700]; snprintf(a, sizeof(a), "%s/%s", dir, d.cFileName); scan_file(a, fn);
    } while (FindNextFileA(h, &d));
    FindClose(h);
#else
    DIR* d = opendir(dir); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != 0)
    {
        if (!ends(e->d_name, ".c") && !ends(e->d_name, ".h")) continue;
        char a[1700]; snprintf(a, sizeof(a), "%s/%s", dir, e->d_name); scan_file(a, fn);
    }
    closedir(d);
#endif
}

static const char* SOCKET_API[] = { "send", "recv", "accept", "closesocket", "shutdown", "WSAPoll", "select", "epoll_wait", "epoll_ctl", 0 };

static void r1(const char* arq, int n, const char* l)
{
    for (int i = 0; SOCKET_API[i]; i++) if (chama(l, SOCKET_API[i])) { violates("R1 socket outside net/", arq, n, l); return; }
}

static void r2(const char* arq, int n, const char* l)
{
    if (ends(arq, "http/http_response.c")) return;
    if (strstr(l, "\"HTTP/1.1 ")) violates("R2 HTTP response outside the formatter", arq, n, l);
}

static void r3(const char* arq, int n, const char* l)
{
    if (!strncmp(l, "#include", 8) && (strstr(l, "src/net") || strstr(l, "src/http") || strstr(l, "src/server_type") || strstr(l, "net_compat")))
        violates("R3 controller includes server internals", arq, n, l);
    if (strstr(l, "Client->Handle") || strstr(l, "Client->Net")) violates("R3 controller touches the connection", arq, n, l);
    r1(arq, n, l);
    r2(arq, n, l);
}

static void r4(const char* arq, int n, const char* l)
{
    if (!strncmp(l, "#include", 8) && (strstr(l, "http/") || strstr(l, "appserver.h") || strstr(l, "http_") || strstr(l, "server_type.h") || strstr(l, "appserver_types.h") || strstr(l, "yason")))
        violates("R4 net/ includes HTTP or application", arq, n, l);
    if (strstr(l, "\"HTTP/1")) violates("R4 net/ fala HTTP", arq, n, l);
}

static void r5(const char* arq, int n, const char* l)
{
    static const char* APP[] = { "app_publish", "app_subscribe", "app_job_", "app_topic", "binder_", "appserver_received", 0 };
    for (int i = 0; APP[i]; i++)
        if (strstr(l, APP[i])) { violates("R5 http/ calls the application", arq, n, l); return; }
    if (!strncmp(l, "#include", 8) && strstr(l, "app_topic")) violates("R5 http/ includes the application", arq, n, l);
    r1(arq, n, l);
}

// Follow local quoted includes from the public entry point. A helper header cannot
// smuggle private structures back into the API through a transitive include.
static char g_public_seen[64][1400];
static int g_public_n;
static void verify_public(const char* arq)
{
    for (int i = 0; i < g_public_n; i++) if (!strcmp(g_public_seen[i], arq)) return;
    if (g_public_n >= 64) { violates("R6 public include graph too large", arq, 1, ""); return; }
    snprintf(g_public_seen[g_public_n++], 1400, "%s", arq);
    FILE* f = fopen(arq, "rb");
    if (!f) { violates("R6 public header missing", arq, 1, ""); return; }
    char l[4096]; int n = 0;
    while (fgets(l, sizeof(l), f))
    {
        n++; if (comment(l)) continue;
        const char* p = l; while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "#include", 8)) continue;
        const char* a = strchr(p, '"'); if (!a) continue;
        const char* b = strchr(a + 1, '"'); if (!b || b - a > 500) continue;
        char name[512]; memcpy(name, a + 1, (size_t)(b - a - 1)); name[b - a - 1] = 0;
        if (strstr(name, "src/") || strstr(name, "src\\") || strstr(name, "server_type.h") || strstr(name, "xpb_compat.h") || strstr(name, "yason"))
        { violates("R6 private dependency in public API", arq, n, l); continue; }
        // Named dependencies supplied by other libraries are outside this include tree.
        char child[1400]; snprintf(child, sizeof(child), "%s", arq);
        char* sep = strrchr(child, '/'); if (!sep) continue;
        snprintf(sep + 1, sizeof(child) - (size_t)(sep + 1 - child), "%s", name);
        FILE* test = fopen(child, "rb");
        if (test) { fclose(test); verify_public(child); }
    }
    fclose(f);
}

static void l3(const char* arq, int n, const char* l) { r1(arq, n, l); r2(arq, n, l); }

void test_boundaries_between_layers(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, find_root(), "did not find the repository root from %s", __FILE__);
    char mark[1200]; snprintf(mark, sizeof(mark), "%s/Core/HttpServer/src/net/net_server.c", g_root);
    FILE* f = fopen(mark, "rb");
    if (!f) T_SKIP(r, "sources not reachable from here (%s)", mark);
    fclose(f);

    g_nv = 0;
    scan_folder("Core/HttpServer/src", l3);            // L3: nada de socket, nada de HTTP a mao
    scan_folder("Core/HttpServer/src/utils", l3);
    scan_folder("Core/HttpServer/src/http", r5);       // L2
    scan_folder("Core/HttpServer/src/net", r4);        // L1 (socket permitido)
    scan_folder("test/appservertester", r3);     // L4
    scan_folder("Core/appserver/src/media", r3);      // L4: rotas de midia do appserver
    scan_folder("Core/appserver/src/realtime_video", r3);
    scan_folder("Core/appserver/src/realtime_video/routes", r3);

    g_public_n = 0;
    char publico[1400]; snprintf(publico, sizeof(publico), "%s/Core/HttpServer/include/appserver.h", g_root);
    verify_public(publico);

    if (g_nv > 0)
    {
        char m[480]; int k = 0;
        for (int i = 0; i < g_nv && k < (int)sizeof(m) - 120; i++)
            k += snprintf(m + k, sizeof(m) - k, "%s%s:%d [%s] %s", i ? " | " : "", g_v[i].Arq, g_v[i].Line, g_v[i].Rule, g_v[i].Snippet);
        T_ASSERT(r, 0, "%d violation(s): %s", g_nv, m);
    }
}

// ============================================================================================
//  Camadas de MIDIA
//
//    codecs        (Core/codecs/media)                      codificar e decodificar
//    MediaGateway  UM projeto para toda a midia. As pastas, de baixo para cima:
//                    mp4/             leitura e montagem de MP4
//                    media/base/      alocacao, eventos, tipos, tempo, caminhos
//                    media/input/   fontes (arquivo, camera), faixa AAC, tempos do MP4
//                    media/output/     sinks (HLS, DASH, MP4, ao vivo), muxers, empacotamento
//                    media/process/  nucleo de sincronismo (gateway_run): liga a entrada a saida
//                    fragmenter/      orquestracao da fragmentacao (sessoes, escada, perfil, execucao)
//    servidor      (appserver/)  HTTP, e a coordenacao: Core/appserver/src/media (biblioteca de videos,
//                  sessoes, dispositivos, ao vivo HLS) e Core/appserver/src/realtime_video (salas, admissao,
//                  moderacao, sessoes WebRTC: core/ so logica, routes/ liga o WebRtc e o MediaGateway)
//    teste         (test/appservertester)  so prepara e chama a API publica do appserver
//
//  Cada parte so conhece as de baixo. O fragmentador ja foi um projeto a parte (MediaFragmenter)
//  que chamava o gateway e era chamado por ele: as duas bibliotecas so linkavam juntas. Hoje e
//  uma pasta do MediaGateway, e estas regras seguram a mao unica DENTRO do projeto e deixam o
//  projeto inteiro livre do servidor (quem nao precisa de servidor usa so o MediaGateway):
//
//    M1  codecs nao inclui gateway, servidor nem yason
//    M2  media/ e mp4/ nao incluem fragmenter/, servidor nem yason
//    M3  fragmenter/ nao inclui o servidor
//    M4  o nucleo HTTP do servidor (appserver/include, src, src/http, src/net, src/utils) nao
//        inclui midia (codecs, MediaGateway) nem transporte (WebRtc): so as pastas de
//        coordenacao (src/media, src/realtime_video/routes) os chamam
//    M5  as rotas de midia (Core/appserver/src/media, Core/appserver/src/realtime_video/routes) falam com a
//        midia SO pelo fragmenter/ (nao incluem cabecalho de media/, de mp4/ nem de codecs).
//        Excecoes: device_controller, live_controller, direct_controller e realtime_controller
//    M6  nenhum controller chama o processamento direto (gateway_run, abrir fonte, sink,
//        encoder ou decoder). Excecoes registradas: live_controller.c (ao vivo, reservado) e
//        direct_controller.c (sessao direta da WebRtc, 6.9: le o arquivo e manda os quadros em
//        tempo real; o fragmenter/ prepara segmentos e nao serve a esse caminho) e
//        realtime_controller.c (fases 8.3/8.4: arquivo ou camera para o navegador em tempo
//        real; le, decodifica e recodifica quadro a quadro, mesma razao da direta)
//    M7  o build acompanha: o MediaGateway nao depende do servidor (nem no CMake nem no
//        .vcxproj), e o projeto MediaFragmenter nao volta a existir
//    M9  biblioteca de codec de terceiros (openh264, x265, libvpx, SVT-AV1, dav1d, libde265,
//        opus, fdk-aac) so e incluida dentro de Core/codecs/media. O resto chega aos codecs pelo
//        registro (media_encoder_open / media_decoder_open), nunca pelo nome da biblioteca
//        nem pelo nome de uma funcao de codec. Era a situacao do decoder de AAC, chamado
//        direto (aac_dec_open); hoje ele e o plugin codec_aac
//    M11 Core/appserver/src/realtime_video/core (sessoes, salas, admissao: so logica, fase 8.1) nao
//        inclui transporte (Core/WebRtc/), midia (codecs, MediaGateway, fragmenter) nem o servidor
//        (o HTTP e as rotas): quem liga as pecas e routes/
//    M12 o servidor de teste (test/appservertester) so prepara e chama: nao inclui WebRtc,
//        midia, fragmenter nem o interno do appserver -- so o publico (appserver/include). A
//        camera simulada e uma peca a parte (test/simulated_camera), que ele so liga
//    M8  dentro de media/ a ordem e entrada -> processo -> saida: base nao inclui as outras
//        tres; entrada e saida nao incluem o processo nem uma a outra; mp4/ nao inclui nada
//        de media/. E nenhum fonte fica solto em media/, fora das quatro pastas
//
//  device_controller.c fica fora da M5 de proposito: ele ENUMERA fontes e capacidades
//  (cameras, encoders, decoders), que e orquestracao de fonte -- e continua na M6.
// ============================================================================================

#define MAXCAB 160
typedef struct { char Name[MAXCAB][48]; int N; } Headers;
static Headers g_c_codecs, g_c_gateway, g_c_frag, g_c_server, g_c_yason;
static Headers g_c_base, g_c_input, g_c_process, g_c_output, g_c_mp4;   // g_c_gateway = estas cinco juntas
static Headers g_c_libs;   // cabecalhos das bibliotecas de codec de terceiros
static Headers g_c_webrtc; // cabecalhos do WebRtc proprio
static Headers g_c_rtv_core;   // Core/appserver/src/realtime_video/core (logica pura)
static Headers g_c_internal;    // tudo de appserver/src (o que o teste nao pode incluir)

static const char* const LIBS_OF_CODEC[] = { "codec_api.h", "codec_app_def.h", "x265.h", "vpx_encoder.h", "vpx_decoder.h",
                                             "vp8cx.h", "vp8dx.h", "EbSvtAv1Enc.h", "dav1d.h", "de265.h", "opus.h",
                                             "aacdecoder_lib.h", "aacenc_lib.h", 0 };
// Funcao de codec chamada pelo nome, fora do registro.
static const char* const CODEC_BY_NAME[] = { "aac_dec_open", "aac_dec_decode", "aac_dec_close", "aac_decoder_open", "aacDecoder_Open",
                                               "opus_encoder_open", "opus_encoder_create", "x265_encoder_open", "vpx_codec_enc_init",
                                               "dav1d_open", "de265_new_decoder", "WelsCreateSVCEncoder", "WelsCreateDecoder", 0 };

static void m9(const char* arq, int n, const char* l)
{
    for (int i = 0; CODEC_BY_NAME[i]; i++)
        if (chama(l, CODEC_BY_NAME[i])) { violates("M9 codec called by name, outside the registry", arq, n, l); return; }
    if (strstr(l, "HAVE_FDK_AAC")) violates("M9 the AAC library only concerns its plugin", arq, n, l);
}

typedef void (*EachFile)(const char* file_path, const char* name, void* user);

// Arquivos .c/.h diretamente em 'rel' (sem descer em subpastas).
static void enumerate(const char* rel, EachFile fn, void* user)
{
    char dir[1300]; snprintf(dir, sizeof(dir), "%s/%s", g_root, rel);
#ifdef _WIN32
    char pad[1400]; snprintf(pad, sizeof(pad), "%s/*", dir);
    WIN32_FIND_DATAA d; HANDLE h = FindFirstFileA(pad, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!ends(d.cFileName, ".c") && !ends(d.cFileName, ".h")) continue;
        char a[1700]; snprintf(a, sizeof(a), "%s/%s", dir, d.cFileName); fn(a, d.cFileName, user);
    } while (FindNextFileA(h, &d));
    FindClose(h);
#else
    DIR* d = opendir(dir); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != 0)
    {
        if (!ends(e->d_name, ".c") && !ends(e->d_name, ".h")) continue;
        char a[1700]; snprintf(a, sizeof(a), "%s/%s", dir, e->d_name); fn(a, e->d_name, user);
    }
    closedir(d);
#endif
}

static void join_header(const char* file_path, const char* name, void* user)
{
    Headers* c = (Headers*)user; (void)file_path;
    if (!ends(name, ".h") || c->N >= MAXCAB) return;
    snprintf(c->Name[c->N++], sizeof(c->Name[0]), "%s", name);
}

// Como junta_cab, mas guarda todo fonte (.c e .h): serve para achar arquivo fora do lugar.
static void join_source(const char* file_path, const char* name, void* user)
{
    Headers* c = (Headers*)user; (void)file_path;
    if (c->N >= MAXCAB) return;
    snprintf(c->Name[c->N++], sizeof(c->Name[0]), "%s", name);
}

static int has_header(const Headers* c, const char* name)
{
    for (int i = 0; i < c->N; i++) if (!strcmp(c->Name[i], name)) return 1;
    return 0;
}

// Nome do arquivo de um  #include "pasta/arquivo.h"  ou  #include <pasta/arquivo.h>  (sem a
// pasta). 0 se a linha nao e isso.
static int name_included(const char* l, char* out, int cap)
{
    while (*l == ' ' || *l == '\t') l++;
    if (*l != '#') return 0;
    l++; while (*l == ' ' || *l == '\t') l++;
    if (strncmp(l, "include", 7)) return 0;
    const char* a = strchr(l, 34);                          // 34 = aspas
    const char* m = strchr(l, 60);                          // 60 = menor-que
    const char* b;
    if (a && (!m || a < m)) b = strchr(a + 1, 34);
    else if (m) { a = m; b = strchr(a + 1, 62); }           // 62 = maior-que
    else return 0;
    if (!b) return 0;
    const char* ini = a + 1;
    for (const char* p = ini; p < b; p++) if (*p == 47 || *p == 92) ini = p + 1;   // barra ou barra invertida
    int n = (int)(b - ini); if (n <= 0 || n >= cap) return 0;
    memcpy(out, ini, (size_t)n); out[n] = 0;
    return 1;
}

typedef struct { const Headers* Forbidden[5]; const char* Rule; const char* Saves; } RuleInc;

static void check_includes(const char* file_path, const char* name, void* user)
{
    const RuleInc* rg = (const RuleInc*)user;
    if (rg->Saves && strstr(rg->Saves, name)) return;
    FILE* f = fopen(file_path, "rb"); if (!f) return;
    char l[4096], inc[64]; int n = 0;
    while (fgets(l, sizeof(l), f))
    {
        n++;
        if (comment(l) || !name_included(l, inc, sizeof(inc))) continue;
        for (int i = 0; i < 5 && rg->Forbidden[i]; i++)
            if (has_header(rg->Forbidden[i], inc)) { violates(rg->Rule, file_path, n, l); break; }
    }
    fclose(f);
}

static const char* PROCESSING[] = { "gateway_run", "source_file_open", "source_mp4_open", "source_webm_open",
                                       "media_sink_open", "media_encoder_open", "media_decoder_open", "gw_vdec_open", 0 };

// The process schedules frames/segments; only output owns muxing, paths and manifests.
static void process_output(const char* arq, int n, const char* l)
{
    char inc[64];
    if (name_included(l, inc, sizeof(inc)) &&
        (!strncmp(inc, "mux_", 4) || !strcmp(inc, "aud_fmp4.h") || !strcmp(inc, "mpd_util.h") || !strcmp(inc, "dash_manifest.h")))
        violates("M10 process includes concrete output", arq, n, l);
    static const char* const IO[] = { "fopen", "fopen_s", "gw_fwrite", "gw_fprintf", "gw_fclose", "remove", "rename", 0 };
    for (int i = 0; IO[i]; i++) if (chama(l, IO[i])) { violates("M10 process writes output files", arq, n, l); break; }
}

static void m6(const char* arq, int n, const char* l)
{
    if (ends(arq, "/live_controller.c")) return;   // excecao registrada (ao vivo)
    if (ends(arq, "/direct_controller.c")) return;   // excecao registrada (sessao direta, tempo real)
    if (ends(arq, "/realtime_controller.c")) return; // excecao registrada (8.3/8.4, tempo real)
    for (int i = 0; PROCESSING[i]; i++)
        if (chama(l, PROCESSING[i])) { violates("M6 controller calls processing directly", arq, n, l); return; }
}

// Linhas de 'rel' que contem 'onde' nao podem conter nenhum dos 'proibidos'.
static void check_text(const char* rel, const char* where, const char* const* forbidden, const char* rule)
{
    char arq[1300]; snprintf(arq, sizeof(arq), "%s/%s", g_root, rel);
    FILE* f = fopen(arq, "rb"); if (!f) return;
    char l[8192]; int n = 0;
    while (fgets(l, sizeof(l), f))
    {
        n++;
        if (where && !strstr(l, where)) continue;
        for (int i = 0; forbidden[i]; i++) if (strstr(l, forbidden[i])) { violates(rule, arq, n, l); break; }
    }
    fclose(f);
}

void test_media_layers(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, find_root(), "did not find the repository root from %s", __FILE__);
    char mark[1200]; snprintf(mark, sizeof(mark), "%s/Core/HttpServer/src/net/net_server.c", g_root);
    FILE* f = fopen(mark, "rb");
    if (!f) T_SKIP(r, "sources not reachable from here (%s)", mark);
    fclose(f);

    // Os cabecalhos de cada camada, lidos das pastas: cabecalho novo entra na regra sozinho.
    static const char* const MEDIA[] = { "Core/MediaGateway/media/base", "Core/MediaGateway/media/input", "Core/MediaGateway/media/process", "Core/MediaGateway/media/output", 0 };
    Headers* const headers_media[] = { &g_c_base, &g_c_input, &g_c_process, &g_c_output };
    memset(&g_c_codecs, 0, sizeof(g_c_codecs)); memset(&g_c_gateway, 0, sizeof(g_c_gateway));
    memset(&g_c_frag, 0, sizeof(g_c_frag));     memset(&g_c_server, 0, sizeof(g_c_server));
    memset(&g_c_yason, 0, sizeof(g_c_yason));   memset(&g_c_mp4, 0, sizeof(g_c_mp4));
    enumerate("Core/codecs/media", join_header, &g_c_codecs);
    for (int i = 0; MEDIA[i]; i++)
    {
        memset(headers_media[i], 0, sizeof(Headers));
        enumerate(MEDIA[i], join_header, headers_media[i]);
        enumerate(MEDIA[i], join_header, &g_c_gateway);
        T_ASSERT(r, headers_media[i]->N > 0, "folder %s was not found or has no headers", MEDIA[i]);
    }
    enumerate("Core/MediaGateway/mp4", join_header, &g_c_mp4);
    enumerate("Core/MediaGateway/mp4", join_header, &g_c_gateway);
    enumerate("Core/MediaGateway/fragmenter", join_header, &g_c_frag);
    enumerate("Core/HttpServer/include", join_header, &g_c_server);
    enumerate("Core/appserver/include", join_header, &g_c_server);
    enumerate("Core/HttpServer/src", join_header, &g_c_server);
    enumerate("Core/HttpServer/src/http", join_header, &g_c_server);
    enumerate("Core/HttpServer/src/net", join_header, &g_c_server);
    enumerate("Core/HttpServer/src/utils", join_header, &g_c_server);
    // as rotas de coordenacao tambem sao "servidor" para as camadas de baixo e para o core
    enumerate("Core/appserver/src/media", join_header, &g_c_server);
    enumerate("Core/appserver/src/realtime_video", join_header, &g_c_server);
    enumerate("Core/appserver/src/realtime_video/routes", join_header, &g_c_server);
    memset(&g_c_rtv_core, 0, sizeof(g_c_rtv_core));
    enumerate("Core/appserver/src/realtime_video/core", join_header, &g_c_rtv_core);
    memset(&g_c_internal, 0, sizeof(g_c_internal));
    {
        static const char* const INTERNAL[] = { "Core/HttpServer/src", "Core/HttpServer/src/http", "Core/HttpServer/src/net", "Core/HttpServer/src/utils",
                                               "Core/appserver/src/media", "Core/appserver/src/realtime_video", "Core/appserver/src/realtime_video/core",
                                               "Core/appserver/src/realtime_video/routes", 0 };
        for (int i = 0; INTERNAL[i]; i++) enumerate(INTERNAL[i], join_header, &g_c_internal);
    }
    memset(&g_c_webrtc, 0, sizeof(g_c_webrtc));
    {
        static const char* const WRTC[] = { "Core/WebRtc/base", "Core/WebRtc/connection", "Core/WebRtc/crypto", "Core/WebRtc/datachannel", "Core/WebRtc/direct",
                                            "Core/WebRtc/dtls", "Core/WebRtc/engine", "Core/WebRtc/ice", "Core/WebRtc/media", "Core/WebRtc/media/congestion",
                                            "Core/WebRtc/media/fec", "Core/WebRtc/media/formats", "Core/WebRtc/rtp", "Core/WebRtc/sctp", "Core/WebRtc/sdp",
                                            "Core/WebRtc/srtp", "Core/WebRtc/stun", "Core/WebRtc/turn", 0 };
        for (int i = 0; WRTC[i]; i++) enumerate(WRTC[i], join_header, &g_c_webrtc);
    }
    snprintf(g_c_yason.Name[g_c_yason.N++], 48, "yason.h");
    snprintf(g_c_yason.Name[g_c_yason.N++], 48, "yason_element.h");
    snprintf(g_c_yason.Name[g_c_yason.N++], 48, "yason_compat.h");
    memset(&g_c_libs, 0, sizeof(g_c_libs));
    for (int i = 0; LIBS_OF_CODEC[i]; i++) snprintf(g_c_libs.Name[g_c_libs.N++], 48, "%s", LIBS_OF_CODEC[i]);
    T_ASSERT(r, g_c_codecs.N > 5 && g_c_gateway.N > 20 && g_c_frag.N >= 3 && g_c_server.N > 10,
             "layer folders not found (codecs=%d gateway=%d fragmenter=%d server=%d)",
             g_c_codecs.N, g_c_gateway.N, g_c_frag.N, g_c_server.N);
    // a leitura de MP4 mora em mp4/ e media/; em fragmenter/ so ha orquestracao
    T_ASSERT(r, has_header(&g_c_gateway, "Mp4Demux.h") && has_header(&g_c_gateway, "media_source.h"), "MP4 reading should be in Core/MediaGateway/mp4 and media");
    T_ASSERT(r, has_header(&g_c_frag, "frag_session.h") && has_header(&g_c_frag, "frag_process.h"), "sessions and process should be in Core/MediaGateway/fragmenter");
    T_ASSERT(r, !has_header(&g_c_gateway, "frag_session.h"), "orchestration cannot be mixed into media/ or mp4/");
    // cada coisa na sua pasta: o nucleo no processo, as fontes na entrada, os sinks na saida
    T_ASSERT(r, has_header(&g_c_process, "sync_gateway.h") && has_header(&g_c_input, "media_source.h") && has_header(&g_c_output, "media_sink.h") && has_header(&g_c_base, "gw_types.h"),
             "sync_gateway.h should be in process/, media_source.h in input/, media_sink.h in output/ and gw_types.h in base/");
    {
        Headers loose; memset(&loose, 0, sizeof(loose));
        enumerate("Core/MediaGateway/media", join_source, &loose);
        T_ASSERT(r, loose.N == 0, "M8 there are %d loose source(s) in Core/MediaGateway/media (the first: %s): every file goes into base, input, process or output", loose.N, loose.Name[0]);
    }

    g_nv = 0;
    {
        RuleInc m1 = { { &g_c_gateway, &g_c_frag, &g_c_server, &g_c_yason, 0 }, "M1 codecs includes an upper layer", 0 };
        RuleInc m2 = { { &g_c_frag, &g_c_server, &g_c_yason, 0, 0 }, "M2 media/ or mp4/ includes what is above", 0 };
        RuleInc m3 = { { &g_c_server, 0, 0, 0, 0 }, "M3 fragmenter/ includes the server", 0 };
        RuleInc m4 = { { &g_c_codecs, &g_c_gateway, &g_c_frag, &g_c_webrtc, 0 }, "M4 server HTTP core includes media or transport", 0 };
        RuleInc m5 = { { &g_c_codecs, &g_c_gateway, 0, 0, 0 }, "M5 route talks to media without going through fragmenter/",
                        "device_controller.c device_controller.h live_controller.c live_controller.h "
                        "direct_controller.c direct_controller.h realtime_controller.c realtime_controller.h" };
        // dentro de media/: entrada -> processo -> saida, com base por baixo de todas
        RuleInc m8_base    = { { &g_c_input, &g_c_process, &g_c_output, &g_c_mp4, 0 }, "M8 base/ includes what is above it", 0 };
        RuleInc m8_input = { { &g_c_process, &g_c_output, 0, 0, 0 }, "M8 input/ includes process or output", 0 };
        RuleInc m8_output   = { { &g_c_process, &g_c_input, 0, 0, 0 }, "M8 output/ includes process or input", 0 };
        RuleInc m8_mp4     = { { &g_c_base, &g_c_input, &g_c_process, &g_c_output, 0 }, "M8 mp4/ includes media/", 0 };
        enumerate("Core/codecs/media", check_includes, &m1);
        for (int i = 0; MEDIA[i]; i++) enumerate(MEDIA[i], check_includes, &m2);
        enumerate("Core/MediaGateway/mp4", check_includes, &m2);
        enumerate("Core/MediaGateway/media/base", check_includes, &m8_base);
        enumerate("Core/MediaGateway/media/input", check_includes, &m8_input);
        enumerate("Core/MediaGateway/media/output", check_includes, &m8_output);
        enumerate("Core/MediaGateway/mp4", check_includes, &m8_mp4);
        enumerate("Core/MediaGateway/fragmenter", check_includes, &m3);
        // M9: biblioteca de codec so dentro de Core/codecs/media; fora, nem o cabecalho nem a funcao pelo nome
        {
            static const char* const OUTSIDE_OF_CODECS[] = { "Core/MediaGateway/media/base", "Core/MediaGateway/media/input", "Core/MediaGateway/media/process",
                                                           "Core/MediaGateway/media/output", "Core/MediaGateway/mp4", "Core/MediaGateway/fragmenter",
                                                           "Core/HttpServer/include", "Core/appserver/include", "Core/HttpServer/src", "Core/HttpServer/src/http", "Core/HttpServer/src/net",
                                                           "Core/HttpServer/src/utils", "Core/appserver/src/media", "Core/appserver/src/realtime_video",
                                                           "Core/appserver/src/realtime_video/core", "Core/appserver/src/realtime_video/routes",
                                                           "test/appservertester", 0 };
            RuleInc m9i = { { &g_c_libs, 0, 0, 0, 0 }, "M9 codec library included outside Core/codecs/media", 0 };
            for (int i = 0; OUTSIDE_OF_CODECS[i]; i++) { enumerate(OUTSIDE_OF_CODECS[i], check_includes, &m9i); scan_folder(OUTSIDE_OF_CODECS[i], m9); }
        }
        enumerate("Core/HttpServer/include", check_includes, &m4);
        enumerate("Core/appserver/include", check_includes, &m5);
        enumerate("Core/HttpServer/src", check_includes, &m4);
        enumerate("Core/HttpServer/src/http", check_includes, &m4);
        enumerate("Core/HttpServer/src/net", check_includes, &m4);
        enumerate("Core/HttpServer/src/utils", check_includes, &m4);
        enumerate("Core/appserver/src/media", check_includes, &m5);
        enumerate("Core/appserver/src/realtime_video", check_includes, &m5);
        enumerate("Core/appserver/src/realtime_video/routes", check_includes, &m5);
        RuleInc m11 = { { &g_c_webrtc, &g_c_codecs, &g_c_gateway, &g_c_frag, &g_c_server }, "M11 realtime_video/core includes transport, media or the server", 0 };
        enumerate("Core/appserver/src/realtime_video/core", check_includes, &m11);
        RuleInc m12a = { { &g_c_webrtc, &g_c_codecs, &g_c_gateway, &g_c_frag, 0 }, "M12 the test server includes WebRtc or media", 0 };
        RuleInc m12b = { { &g_c_internal, &g_c_rtv_core, 0, 0, 0 }, "M12 the test server includes appserver internals", 0 };
        enumerate("test/appservertester", check_includes, &m12a);
        enumerate("test/appservertester", check_includes, &m12b);
        T_ASSERT(r, g_c_webrtc.N > 20, "M11: only %d WebRtc headers found (is the folder list outdated?)", g_c_webrtc.N);
        T_ASSERT(r, g_c_rtv_core.N >= 8 && g_c_internal.N > 30, "M11/M12: appserver headers not found (core %d, internal %d)", g_c_rtv_core.N, g_c_internal.N);
    }
    scan_folder("Core/appserver/src/media", m6);
    scan_folder("Core/appserver/src/realtime_video/routes", m6);
    scan_folder("test/appservertester", m6);
    scan_folder("Core/MediaGateway/media/process", process_output);
    {
        // o MediaGateway vive sem o servidor: nao o linka nem inclui as pastas dele
        static const char* const server_cmake[]   = { "appserver_lib", "httpserver", 0 };
        static const char* const server_vcxproj[] = { "appserver.vcxproj", "HttpServer.vcxproj", "appserver/include", "appserver\\include", "Core/HttpServer/include", "Core\HttpServer\\include", "Core/HttpServer/src", "Core\HttpServer\\src", "appserver\\src", 0 };
        // e a orquestracao e uma pasta dele: o projeto separado nao volta
        static const char* const project_old[]   = { "mediafragmenter", "MediaFragmenter.vcxproj", "MediaFragmenter.lib", 0 };
        check_text("CMakeLists.txt", "target_link_libraries(mediagateway", server_cmake, "M7 the MediaGateway depends on the server (CMake)");
        check_text("Core/MediaGateway/MediaGateway.vcxproj", "Include", server_vcxproj, "M7 the MediaGateway project depends on the server");
        check_text("CMakeLists.txt", "add_library(", project_old, "M7 the MediaFragmenter project came back (CMake)");
        check_text("CMakeLists.txt", "target_link_libraries(", project_old, "M7 the MediaFragmenter project came back (CMake)");
        check_text("appserver.sln", 0, project_old, "M7 the MediaFragmenter project came back (solution)");
        check_text("test/unittests/unittests.vcxproj", 0, project_old, "M7 the tests link the old project");
        check_text("test/appservertester/appservertester.vcxproj", "Include", project_old, "M7 the test server references the old project");
    }

    if (g_nv > 0)
    {
        char m[480]; int k = 0;
        for (int i = 0; i < g_nv && k < (int)sizeof(m) - 120; i++)
            k += snprintf(m + k, sizeof(m) - k, "%s%s:%d [%s] %s", i ? " | " : "", g_v[i].Arq, g_v[i].Line, g_v[i].Rule, g_v[i].Snippet);
        T_ASSERT(r, 0, "%d violation(s): %s", g_nv, m);
    }
}
