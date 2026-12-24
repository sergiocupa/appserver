//  Fronteiras entre as camadas do servidor, verificadas no CODIGO-FONTE.
//
//  As camadas so valem se ninguem as atravessar "so desta vez". Este teste le os fontes e
//  falha, com arquivo e linha, quando uma regra e quebrada:
//
//    L0/L1 (appserver/src/net)   : unica que fala com sockets
//    L2    (appserver/src/http)  : HTTP; nao conhece rotas, topicos nem jobs
//    L3    (appserver/src/*.c)   : aplicacao do servidor; nao mexe em socket
//    L4    (test/appservertester): controllers; so appserver.h
//
//  Regras:
//    R1  API de socket (send/recv/accept/closesocket/shutdown/poll/epoll/select) so em net/
//    R2  linha de status HTTP ("HTTP/1.1 ...") so no formatador (http/http_resposta.c)
//    R3  controllers nao incluem internos (src/net, src/http, net_compat) nem usam o socket
//    R4  net/ nao conhece HTTP (nem http/, nem appserver.h, nem "HTTP/1")
//    R5  http/ nao chama a aplicacao (topicos, jobs, rotas)

#include "testes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#ifdef _WIN32
  #include <windows.h>
#else
  #include <dirent.h>
#endif

static char g_raiz[1024];

// Raiz do repositorio a partir deste arquivo: <raiz>/test/unittests/test_fronteiras.c
static int acha_raiz(void)
{
    snprintf(g_raiz, sizeof(g_raiz), "%s", __FILE__);
    for (char* p = g_raiz; *p; p++) if (*p == '\\') *p = '/';
    for (int k = 0; k < 3; k++)
    {
        char* b = strrchr(g_raiz, '/');
        if (!b) return 0;
        *b = 0;
    }
    return 1;
}

typedef struct { char Arq[256]; int Linha; char Trecho[120]; const char* Regra; } Violacao;
static Violacao g_v[64];
static int g_nv;

static void viola(const char* regra, const char* arq, int linha, const char* l)
{
    if (g_nv >= 64) return;
    Violacao* v = &g_v[g_nv++];
    v->Regra = regra; v->Linha = linha;
    snprintf(v->Arq, sizeof(v->Arq), "%s", arq + strlen(g_raiz) + 1);
    int n = 0; while (*l == ' ' || *l == '\t') l++;
    while (l[n] && l[n] != '\n' && l[n] != '\r' && n < 110) { v->Trecho[n] = l[n]; n++; }
    v->Trecho[n] = 0;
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
static int comentario(const char* l)
{
    while (*l == ' ' || *l == '\t') l++;
    return (l[0] == '/' && (l[1] == '/' || l[1] == '*')) || l[0] == '*';
}

typedef void (*VerificaLinha)(const char* arq, int linha, const char* l);

static void varre_arquivo(const char* arq, VerificaLinha fn)
{
    FILE* f = fopen(arq, "rb");
    if (!f) return;
    char l[4096]; int n = 0;
    while (fgets(l, sizeof(l), f)) { n++; if (!comentario(l)) fn(arq, n, l); }
    fclose(f);
}

static int termina(const char* s, const char* suf) { size_t a = strlen(s), b = strlen(suf); return a >= b && !strcmp(s + a - b, suf); }

static void varre_pasta(const char* rel, VerificaLinha fn)
{
    char dir[1300]; snprintf(dir, sizeof(dir), "%s/%s", g_raiz, rel);
#ifdef _WIN32
    char pad[1400]; snprintf(pad, sizeof(pad), "%s/*", dir);
    WIN32_FIND_DATAA d; HANDLE h = FindFirstFileA(pad, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!termina(d.cFileName, ".c") && !termina(d.cFileName, ".h")) continue;
        char a[1700]; snprintf(a, sizeof(a), "%s/%s", dir, d.cFileName); varre_arquivo(a, fn);
    } while (FindNextFileA(h, &d));
    FindClose(h);
#else
    DIR* d = opendir(dir); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != 0)
    {
        if (!termina(e->d_name, ".c") && !termina(e->d_name, ".h")) continue;
        char a[1700]; snprintf(a, sizeof(a), "%s/%s", dir, e->d_name); varre_arquivo(a, fn);
    }
    closedir(d);
#endif
}

static const char* SOCKET_API[] = { "send", "recv", "accept", "closesocket", "shutdown", "WSAPoll", "select", "epoll_wait", "epoll_ctl", 0 };

static void r1(const char* arq, int n, const char* l)
{
    for (int i = 0; SOCKET_API[i]; i++) if (chama(l, SOCKET_API[i])) { viola("R1 socket fora de net/", arq, n, l); return; }
}

static void r2(const char* arq, int n, const char* l)
{
    if (termina(arq, "http/http_resposta.c")) return;
    if (strstr(l, "\"HTTP/1.1 ")) viola("R2 resposta HTTP fora do formatador", arq, n, l);
}

static void r3(const char* arq, int n, const char* l)
{
    if (!strncmp(l, "#include", 8) && (strstr(l, "src/net") || strstr(l, "src/http") || strstr(l, "src/server_type") || strstr(l, "net_compat")))
        viola("R3 controller inclui interno do servidor", arq, n, l);
    if (strstr(l, "Client->Handle") || strstr(l, "Client->Net")) viola("R3 controller mexe na conexao", arq, n, l);
    r1(arq, n, l);
    r2(arq, n, l);
}

static void r4(const char* arq, int n, const char* l)
{
    if (!strncmp(l, "#include", 8) && (strstr(l, "http/") || strstr(l, "appserver.h") || strstr(l, "http_") || strstr(l, "server_type.h") || strstr(l, "appserver_types.h") || strstr(l, "yason")))
        viola("R4 net/ inclui HTTP ou aplicacao", arq, n, l);
    if (strstr(l, "\"HTTP/1")) viola("R4 net/ fala HTTP", arq, n, l);
}

static void r5(const char* arq, int n, const char* l)
{
    static const char* APP[] = { "app_publicar", "app_assinar", "app_job_", "app_topico", "binder_", "appserver_received", 0 };
    for (int i = 0; APP[i]; i++)
        if (strstr(l, APP[i])) { viola("R5 http/ chama a aplicacao", arq, n, l); return; }
    if (!strncmp(l, "#include", 8) && strstr(l, "app_topico")) viola("R5 http/ inclui a aplicacao", arq, n, l);
    r1(arq, n, l);
}

// Follow local quoted includes from the public entry point. A helper header cannot
// smuggle private structures back into the API through a transitive include.
static char g_public_seen[64][1400];
static int g_public_n;
static void verifica_publico(const char* arq)
{
    for (int i = 0; i < g_public_n; i++) if (!strcmp(g_public_seen[i], arq)) return;
    if (g_public_n >= 64) { viola("R6 public include graph too large", arq, 1, ""); return; }
    snprintf(g_public_seen[g_public_n++], 1400, "%s", arq);
    FILE* f = fopen(arq, "rb");
    if (!f) { viola("R6 public header missing", arq, 1, ""); return; }
    char l[4096]; int n = 0;
    while (fgets(l, sizeof(l), f))
    {
        n++; if (comentario(l)) continue;
        const char* p = l; while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "#include", 8)) continue;
        const char* a = strchr(p, '"'); if (!a) continue;
        const char* b = strchr(a + 1, '"'); if (!b || b - a > 500) continue;
        char nome[512]; memcpy(nome, a + 1, (size_t)(b - a - 1)); nome[b - a - 1] = 0;
        if (strstr(nome, "src/") || strstr(nome, "src\\") || strstr(nome, "server_type.h") || strstr(nome, "xpb_compat.h") || strstr(nome, "yason"))
        { viola("R6 private dependency in public API", arq, n, l); continue; }
        // Named dependencies supplied by other libraries are outside this include tree.
        char filho[1400]; snprintf(filho, sizeof(filho), "%s", arq);
        char* sep = strrchr(filho, '/'); if (!sep) continue;
        snprintf(sep + 1, sizeof(filho) - (size_t)(sep + 1 - filho), "%s", nome);
        FILE* teste = fopen(filho, "rb");
        if (teste) { fclose(teste); verifica_publico(filho); }
    }
    fclose(f);
}

static void l3(const char* arq, int n, const char* l) { r1(arq, n, l); r2(arq, n, l); }

void teste_fronteiras_entre_camadas(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, acha_raiz(), "nao achou a raiz do repositorio a partir de %s", __FILE__);
    char marca[1200]; snprintf(marca, sizeof(marca), "%s/appserver/src/net/net_servidor.c", g_raiz);
    FILE* f = fopen(marca, "rb");
    if (!f) T_SKIP(r, "fontes nao acessiveis daqui (%s)", marca);
    fclose(f);

    g_nv = 0;
    varre_pasta("appserver/src", l3);            // L3: nada de socket, nada de HTTP a mao
    varre_pasta("appserver/src/utils", l3);
    varre_pasta("appserver/src/http", r5);       // L2
    varre_pasta("appserver/src/net", r4);        // L1 (socket permitido)
    varre_pasta("test/appservertester", r3);     // L4

    g_public_n = 0;
    char publico[1400]; snprintf(publico, sizeof(publico), "%s/appserver/include/appserver.h", g_raiz);
    verifica_publico(publico);

    if (g_nv > 0)
    {
        char m[480]; int k = 0;
        for (int i = 0; i < g_nv && k < (int)sizeof(m) - 120; i++)
            k += snprintf(m + k, sizeof(m) - k, "%s%s:%d [%s] %s", i ? " | " : "", g_v[i].Arq, g_v[i].Linha, g_v[i].Regra, g_v[i].Trecho);
        T_ASSERT(r, 0, "%d violacao(oes): %s", g_nv, m);
    }
}

// ============================================================================================
//  Camadas de MIDIA
//
//    codecs        (codecs/media)                      codificar e decodificar
//    MediaGateway  UM projeto para toda a midia. As pastas, de baixo para cima:
//                    mp4/             leitura e montagem de MP4
//                    media/base/      alocacao, eventos, tipos, tempo, caminhos
//                    media/entrada/   fontes (arquivo, camera), faixa AAC, tempos do MP4
//                    media/saida/     sinks (HLS, DASH, MP4, ao vivo), muxers, empacotamento
//                    media/processo/  nucleo de sincronismo (gateway_run): liga a entrada a saida
//                    fragmenter/      orquestracao da fragmentacao (sessoes, escada, perfil, execucao)
//    servidor      (appserver/, test/appservertester)  HTTP e orquestracao da fonte
//
//  Cada parte so conhece as de baixo. O fragmentador ja foi um projeto a parte (MediaFragmenter)
//  que chamava o gateway e era chamado por ele: as duas bibliotecas so linkavam juntas. Hoje e
//  uma pasta do MediaGateway, e estas regras seguram a mao unica DENTRO do projeto e deixam o
//  projeto inteiro livre do servidor (quem nao precisa de servidor usa so o MediaGateway):
//
//    M1  codecs nao inclui gateway, servidor nem yason
//    M2  media/ e mp4/ nao incluem fragmenter/, servidor nem yason
//    M3  fragmenter/ nao inclui o servidor
//    M4  a biblioteca do servidor (appserver/) nao inclui nada de midia
//    M5  as rotas de video, sessao e o main do servidor de teste falam com a midia SO pelo
//        fragmenter/ (nao incluem cabecalho de media/, de mp4/ nem de codecs)
//    M6  nenhum controller chama o processamento direto (gateway_run, abrir fonte, sink,
//        encoder ou decoder). Excecao registrada: live_controller.c (ao vivo, reservado)
//    M7  o build acompanha: o MediaGateway nao depende do servidor (nem no CMake nem no
//        .vcxproj), e o projeto MediaFragmenter nao volta a existir
//    M9  biblioteca de codec de terceiros (openh264, x265, libvpx, SVT-AV1, dav1d, libde265,
//        opus, fdk-aac) so e incluida dentro de codecs/media. O resto chega aos codecs pelo
//        registro (media_encoder_open / media_decoder_open), nunca pelo nome da biblioteca
//        nem pelo nome de uma funcao de codec. Era a situacao do decoder de AAC, chamado
//        direto (aac_dec_open); hoje ele e o plugin codec_aac
//    M8  dentro de media/ a ordem e entrada -> processo -> saida: base nao inclui as outras
//        tres; entrada e saida nao incluem o processo nem uma a outra; mp4/ nao inclui nada
//        de media/. E nenhum fonte fica solto em media/, fora das quatro pastas
//
//  device_controller.c fica fora da M5 de proposito: ele ENUMERA fontes e capacidades
//  (cameras, encoders, decoders), que e orquestracao de fonte -- e continua na M6.
// ============================================================================================

#define MAXCAB 160
typedef struct { char Nome[MAXCAB][48]; int N; } Cabs;
static Cabs g_c_codecs, g_c_gateway, g_c_frag, g_c_servidor, g_c_yason;
static Cabs g_c_base, g_c_entrada, g_c_processo, g_c_saida, g_c_mp4;   // g_c_gateway = estas cinco juntas
static Cabs g_c_libs;   // cabecalhos das bibliotecas de codec de terceiros

static const char* const LIBS_DE_CODEC[] = { "codec_api.h", "codec_app_def.h", "x265.h", "vpx_encoder.h", "vpx_decoder.h",
                                             "vp8cx.h", "vp8dx.h", "EbSvtAv1Enc.h", "dav1d.h", "de265.h", "opus.h",
                                             "aacdecoder_lib.h", "aacenc_lib.h", 0 };
// Funcao de codec chamada pelo nome, fora do registro.
static const char* const CODEC_PELO_NOME[] = { "aac_dec_open", "aac_dec_decode", "aac_dec_close", "aac_decoder_open", "aacDecoder_Open",
                                               "opus_encoder_open", "opus_encoder_create", "x265_encoder_open", "vpx_codec_enc_init",
                                               "dav1d_open", "de265_new_decoder", "WelsCreateSVCEncoder", "WelsCreateDecoder", 0 };

static void m9(const char* arq, int n, const char* l)
{
    for (int i = 0; CODEC_PELO_NOME[i]; i++)
        if (chama(l, CODEC_PELO_NOME[i])) { viola("M9 codec chamado pelo nome, fora do registro", arq, n, l); return; }
    if (strstr(l, "HAVE_FDK_AAC")) viola("M9 a biblioteca de AAC so interessa ao plugin dela", arq, n, l);
}

typedef void (*CadaArquivo)(const char* caminho, const char* nome, void* user);

// Arquivos .c/.h diretamente em 'rel' (sem descer em subpastas).
static void enumera(const char* rel, CadaArquivo fn, void* user)
{
    char dir[1300]; snprintf(dir, sizeof(dir), "%s/%s", g_raiz, rel);
#ifdef _WIN32
    char pad[1400]; snprintf(pad, sizeof(pad), "%s/*", dir);
    WIN32_FIND_DATAA d; HANDLE h = FindFirstFileA(pad, &d);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!termina(d.cFileName, ".c") && !termina(d.cFileName, ".h")) continue;
        char a[1700]; snprintf(a, sizeof(a), "%s/%s", dir, d.cFileName); fn(a, d.cFileName, user);
    } while (FindNextFileA(h, &d));
    FindClose(h);
#else
    DIR* d = opendir(dir); if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != 0)
    {
        if (!termina(e->d_name, ".c") && !termina(e->d_name, ".h")) continue;
        char a[1700]; snprintf(a, sizeof(a), "%s/%s", dir, e->d_name); fn(a, e->d_name, user);
    }
    closedir(d);
#endif
}

static void junta_cab(const char* caminho, const char* nome, void* user)
{
    Cabs* c = (Cabs*)user; (void)caminho;
    if (!termina(nome, ".h") || c->N >= MAXCAB) return;
    snprintf(c->Nome[c->N++], sizeof(c->Nome[0]), "%s", nome);
}

// Como junta_cab, mas guarda todo fonte (.c e .h): serve para achar arquivo fora do lugar.
static void junta_fonte(const char* caminho, const char* nome, void* user)
{
    Cabs* c = (Cabs*)user; (void)caminho;
    if (c->N >= MAXCAB) return;
    snprintf(c->Nome[c->N++], sizeof(c->Nome[0]), "%s", nome);
}

static int tem_cab(const Cabs* c, const char* nome)
{
    for (int i = 0; i < c->N; i++) if (!strcmp(c->Nome[i], nome)) return 1;
    return 0;
}

// Nome do arquivo de um  #include "pasta/arquivo.h"  ou  #include <pasta/arquivo.h>  (sem a
// pasta). 0 se a linha nao e isso.
static int nome_incluido(const char* l, char* out, int cap)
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

typedef struct { const Cabs* Proibido[5]; const char* Regra; const char* Poupa; } RegraInc;

static void confere_includes(const char* caminho, const char* nome, void* user)
{
    const RegraInc* rg = (const RegraInc*)user;
    if (rg->Poupa && strstr(rg->Poupa, nome)) return;
    FILE* f = fopen(caminho, "rb"); if (!f) return;
    char l[4096], inc[64]; int n = 0;
    while (fgets(l, sizeof(l), f))
    {
        n++;
        if (comentario(l) || !nome_incluido(l, inc, sizeof(inc))) continue;
        for (int i = 0; i < 5 && rg->Proibido[i]; i++)
            if (tem_cab(rg->Proibido[i], inc)) { viola(rg->Regra, caminho, n, l); break; }
    }
    fclose(f);
}

static const char* PROCESSAMENTO[] = { "gateway_run", "source_file_open", "source_mp4_open", "source_webm_open",
                                       "media_sink_open", "media_encoder_open", "media_decoder_open", "gw_vdec_open", 0 };

// The process schedules frames/segments; only output owns muxing, paths and manifests.
static void processo_saida(const char* arq, int n, const char* l)
{
    char inc[64];
    if (nome_incluido(l, inc, sizeof(inc)) &&
        (!strncmp(inc, "mux_", 4) || !strcmp(inc, "aud_fmp4.h") || !strcmp(inc, "mpd_util.h") || !strcmp(inc, "dash_manifest.h")))
        viola("M10 process includes concrete output", arq, n, l);
    static const char* const IO[] = { "fopen", "fopen_s", "gw_fwrite", "gw_fprintf", "gw_fclose", "remove", "rename", 0 };
    for (int i = 0; IO[i]; i++) if (chama(l, IO[i])) { viola("M10 process writes output files", arq, n, l); break; }
}

static void m6(const char* arq, int n, const char* l)
{
    if (termina(arq, "/live_controller.c")) return;   // excecao registrada (ao vivo)
    for (int i = 0; PROCESSAMENTO[i]; i++)
        if (chama(l, PROCESSAMENTO[i])) { viola("M6 controller chama o processamento direto", arq, n, l); return; }
}

// Linhas de 'rel' que contem 'onde' nao podem conter nenhum dos 'proibidos'.
static void confere_texto(const char* rel, const char* onde, const char* const* proibidos, const char* regra)
{
    char arq[1300]; snprintf(arq, sizeof(arq), "%s/%s", g_raiz, rel);
    FILE* f = fopen(arq, "rb"); if (!f) return;
    char l[8192]; int n = 0;
    while (fgets(l, sizeof(l), f))
    {
        n++;
        if (onde && !strstr(l, onde)) continue;
        for (int i = 0; proibidos[i]; i++) if (strstr(l, proibidos[i])) { viola(regra, arq, n, l); break; }
    }
    fclose(f);
}

void teste_camadas_de_midia(TestResult* r)
{
    t_start(r);
    T_ASSERT(r, acha_raiz(), "nao achou a raiz do repositorio a partir de %s", __FILE__);
    char marca[1200]; snprintf(marca, sizeof(marca), "%s/appserver/src/net/net_servidor.c", g_raiz);
    FILE* f = fopen(marca, "rb");
    if (!f) T_SKIP(r, "fontes nao acessiveis daqui (%s)", marca);
    fclose(f);

    // Os cabecalhos de cada camada, lidos das pastas: cabecalho novo entra na regra sozinho.
    static const char* const MEDIA[] = { "MediaGateway/media/base", "MediaGateway/media/entrada", "MediaGateway/media/processo", "MediaGateway/media/saida", 0 };
    Cabs* const cabs_media[] = { &g_c_base, &g_c_entrada, &g_c_processo, &g_c_saida };
    memset(&g_c_codecs, 0, sizeof(g_c_codecs)); memset(&g_c_gateway, 0, sizeof(g_c_gateway));
    memset(&g_c_frag, 0, sizeof(g_c_frag));     memset(&g_c_servidor, 0, sizeof(g_c_servidor));
    memset(&g_c_yason, 0, sizeof(g_c_yason));   memset(&g_c_mp4, 0, sizeof(g_c_mp4));
    enumera("codecs/media", junta_cab, &g_c_codecs);
    for (int i = 0; MEDIA[i]; i++)
    {
        memset(cabs_media[i], 0, sizeof(Cabs));
        enumera(MEDIA[i], junta_cab, cabs_media[i]);
        enumera(MEDIA[i], junta_cab, &g_c_gateway);
        T_ASSERT(r, cabs_media[i]->N > 0, "a pasta %s nao foi encontrada ou esta sem cabecalhos", MEDIA[i]);
    }
    enumera("MediaGateway/mp4", junta_cab, &g_c_mp4);
    enumera("MediaGateway/mp4", junta_cab, &g_c_gateway);
    enumera("MediaGateway/fragmenter", junta_cab, &g_c_frag);
    enumera("appserver/include", junta_cab, &g_c_servidor);
    enumera("appserver/src", junta_cab, &g_c_servidor);
    enumera("appserver/src/http", junta_cab, &g_c_servidor);
    enumera("appserver/src/net", junta_cab, &g_c_servidor);
    enumera("appserver/src/utils", junta_cab, &g_c_servidor);
    snprintf(g_c_yason.Nome[g_c_yason.N++], 48, "yason.h");
    snprintf(g_c_yason.Nome[g_c_yason.N++], 48, "yason_element.h");
    snprintf(g_c_yason.Nome[g_c_yason.N++], 48, "yason_compat.h");
    memset(&g_c_libs, 0, sizeof(g_c_libs));
    for (int i = 0; LIBS_DE_CODEC[i]; i++) snprintf(g_c_libs.Nome[g_c_libs.N++], 48, "%s", LIBS_DE_CODEC[i]);
    T_ASSERT(r, g_c_codecs.N > 5 && g_c_gateway.N > 20 && g_c_frag.N >= 3 && g_c_servidor.N > 10,
             "pastas das camadas nao encontradas (codecs=%d gateway=%d fragmentador=%d servidor=%d)",
             g_c_codecs.N, g_c_gateway.N, g_c_frag.N, g_c_servidor.N);
    // a leitura de MP4 mora em mp4/ e media/; em fragmenter/ so ha orquestracao
    T_ASSERT(r, tem_cab(&g_c_gateway, "Mp4Demux.h") && tem_cab(&g_c_gateway, "media_source.h"), "a leitura de MP4 devia estar em MediaGateway/mp4 e media");
    T_ASSERT(r, tem_cab(&g_c_frag, "frag_session.h") && tem_cab(&g_c_frag, "frag_process.h"), "sessoes e processo deviam estar em MediaGateway/fragmenter");
    T_ASSERT(r, !tem_cab(&g_c_gateway, "frag_session.h"), "a orquestracao nao pode estar misturada em media/ nem em mp4/");
    // cada coisa na sua pasta: o nucleo no processo, as fontes na entrada, os sinks na saida
    T_ASSERT(r, tem_cab(&g_c_processo, "sync_gateway.h") && tem_cab(&g_c_entrada, "media_source.h") && tem_cab(&g_c_saida, "media_sink.h") && tem_cab(&g_c_base, "gw_types.h"),
             "sync_gateway.h devia estar em processo/, media_source.h em entrada/, media_sink.h em saida/ e gw_types.h em base/");
    {
        Cabs soltos; memset(&soltos, 0, sizeof(soltos));
        enumera("MediaGateway/media", junta_fonte, &soltos);
        T_ASSERT(r, soltos.N == 0, "M8 ha %d fonte(s) solto(s) em MediaGateway/media (o primeiro: %s): todo arquivo vai em base, entrada, processo ou saida", soltos.N, soltos.Nome[0]);
    }

    g_nv = 0;
    {
        RegraInc m1 = { { &g_c_gateway, &g_c_frag, &g_c_servidor, &g_c_yason, 0 }, "M1 codecs inclui camada de cima", 0 };
        RegraInc m2 = { { &g_c_frag, &g_c_servidor, &g_c_yason, 0, 0 }, "M2 media/ ou mp4/ inclui o que esta acima", 0 };
        RegraInc m3 = { { &g_c_servidor, 0, 0, 0, 0 }, "M3 fragmenter/ inclui o servidor", 0 };
        RegraInc m4 = { { &g_c_codecs, &g_c_gateway, &g_c_frag, 0, 0 }, "M4 biblioteca do servidor inclui midia", 0 };
        RegraInc m5 = { { &g_c_codecs, &g_c_gateway, 0, 0, 0 }, "M5 rota fala com a midia sem passar pelo fragmenter/",
                        "device_controller.c device_controller.h live_controller.c live_controller.h" };
        // dentro de media/: entrada -> processo -> saida, com base por baixo de todas
        RegraInc m8_base    = { { &g_c_entrada, &g_c_processo, &g_c_saida, &g_c_mp4, 0 }, "M8 base/ inclui o que esta acima dela", 0 };
        RegraInc m8_entrada = { { &g_c_processo, &g_c_saida, 0, 0, 0 }, "M8 entrada/ inclui processo ou saida", 0 };
        RegraInc m8_saida   = { { &g_c_processo, &g_c_entrada, 0, 0, 0 }, "M8 saida/ inclui processo ou entrada", 0 };
        RegraInc m8_mp4     = { { &g_c_base, &g_c_entrada, &g_c_processo, &g_c_saida, 0 }, "M8 mp4/ inclui media/", 0 };
        enumera("codecs/media", confere_includes, &m1);
        for (int i = 0; MEDIA[i]; i++) enumera(MEDIA[i], confere_includes, &m2);
        enumera("MediaGateway/mp4", confere_includes, &m2);
        enumera("MediaGateway/media/base", confere_includes, &m8_base);
        enumera("MediaGateway/media/entrada", confere_includes, &m8_entrada);
        enumera("MediaGateway/media/saida", confere_includes, &m8_saida);
        enumera("MediaGateway/mp4", confere_includes, &m8_mp4);
        enumera("MediaGateway/fragmenter", confere_includes, &m3);
        // M9: biblioteca de codec so dentro de codecs/media; fora, nem o cabecalho nem a funcao pelo nome
        {
            static const char* const FORA_DOS_CODECS[] = { "MediaGateway/media/base", "MediaGateway/media/entrada", "MediaGateway/media/processo",
                                                           "MediaGateway/media/saida", "MediaGateway/mp4", "MediaGateway/fragmenter",
                                                           "appserver/include", "appserver/src", "appserver/src/http", "appserver/src/net",
                                                           "appserver/src/utils", "test/appservertester", 0 };
            RegraInc m9i = { { &g_c_libs, 0, 0, 0, 0 }, "M9 biblioteca de codec incluida fora de codecs/media", 0 };
            for (int i = 0; FORA_DOS_CODECS[i]; i++) { enumera(FORA_DOS_CODECS[i], confere_includes, &m9i); varre_pasta(FORA_DOS_CODECS[i], m9); }
        }
        enumera("appserver/include", confere_includes, &m4);
        enumera("appserver/src", confere_includes, &m4);
        enumera("appserver/src/http", confere_includes, &m4);
        enumera("appserver/src/net", confere_includes, &m4);
        enumera("appserver/src/utils", confere_includes, &m4);
        enumera("test/appservertester", confere_includes, &m5);
    }
    varre_pasta("test/appservertester", m6);
    varre_pasta("MediaGateway/media/processo", processo_saida);
    {
        // o MediaGateway vive sem o servidor: nao o linka nem inclui as pastas dele
        static const char* const servidor_cmake[]   = { "appserver_lib", 0 };
        static const char* const servidor_vcxproj[] = { "appserver.vcxproj", "appserver/include", "appserver\\include", "appserver/src", "appserver\\src", 0 };
        // e a orquestracao e uma pasta dele: o projeto separado nao volta
        static const char* const projeto_antigo[]   = { "mediafragmenter", "MediaFragmenter.vcxproj", "MediaFragmenter.lib", 0 };
        confere_texto("CMakeLists.txt", "target_link_libraries(mediagateway", servidor_cmake, "M7 o MediaGateway depende do servidor (CMake)");
        confere_texto("MediaGateway/MediaGateway.vcxproj", "Include", servidor_vcxproj, "M7 o projeto do MediaGateway depende do servidor");
        confere_texto("CMakeLists.txt", "add_library(", projeto_antigo, "M7 o projeto MediaFragmenter voltou (CMake)");
        confere_texto("CMakeLists.txt", "target_link_libraries(", projeto_antigo, "M7 o projeto MediaFragmenter voltou (CMake)");
        confere_texto("appserver.sln", 0, projeto_antigo, "M7 o projeto MediaFragmenter voltou (solucao)");
        confere_texto("test/unittests/unittests.vcxproj", 0, projeto_antigo, "M7 os testes linkam o projeto antigo");
        confere_texto("test/appservertester/appservertester.vcxproj", "Include", projeto_antigo, "M7 o servidor de teste referencia o projeto antigo");
    }

    if (g_nv > 0)
    {
        char m[480]; int k = 0;
        for (int i = 0; i < g_nv && k < (int)sizeof(m) - 120; i++)
            k += snprintf(m + k, sizeof(m) - k, "%s%s:%d [%s] %s", i ? " | " : "", g_v[i].Arq, g_v[i].Linha, g_v[i].Regra, g_v[i].Trecho);
        T_ASSERT(r, 0, "%d violacao(oes): %s", g_nv, m);
    }
}
