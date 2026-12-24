//  Sessoes em disco (RELEASE.html, item 2.1.7).
//
//  O session.json e lido, alterado e regravado a cada mudanca de estado, de formato, de
//  resultado. Com duas alteracoes ao mesmo tempo (o job gravando o progresso e a tela pedindo
//  outra coisa) nenhum campo pode se perder, e quem le no meio de uma gravacao nunca pode ver o
//  arquivo vazio ou pela metade.

#include "testes.h"
#include "frag_session.h"
#include "yason_build.h"   // yb_free: o Element lido e de quem leu
#include "gw_path.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef HANDLE Fio;
#define FIO_FN(nome) static DWORD WINAPI nome(LPVOID arg)
static Fio  fio_inicia(LPTHREAD_START_ROUTINE fn, void* arg) { return CreateThread(0, 0, fn, arg, 0, 0); }
static void fio_espera(Fio f) { WaitForSingleObject(f, INFINITE); CloseHandle(f); }
#else
#include <pthread.h>
typedef pthread_t Fio;
#define FIO_FN(nome) static void* nome(void* arg)
static Fio  fio_inicia(void* (*fn)(void*), void* arg) { pthread_t t; pthread_create(&t, 0, fn, arg); return t; }
static void fio_espera(Fio f) { pthread_join(f, 0); }
#endif

#define RAIZ_SESSAO "unittests_tmp/sessoes"
#define VOLTAS 60

typedef struct { const char* id; char prefixo; int falhas; volatile int parar; int lidas, ruins; } Trabalho;

FIO_FN(grava_formatos)
{
    Trabalho* w = (Trabalho*)arg; int i; char chave[16], url[64];
    for (i = 0; i < VOLTAS; i++)
    {
        snprintf(chave, sizeof(chave), "%c%02d", w->prefixo, i);
        snprintf(url, sizeof(url), "/hls/%s/%s.mp4", w->id, chave);
        if (frag_session_set_format(w->id, chave, url) != 1) w->falhas++;
    }
    return 0;
}

static int sessao_nova(char* id, size_t tam)
{
    gw_rmtree(RAIZ_SESSAO);
    return frag_session_init(RAIZ_SESSAO) == 1 && frag_session_create("sessao de teste", id, tam) == 1;
}

// ---- Sessao.EdicoesSimultaneasNaoPerdemCampo -------------------------------------------------
// Duas threads gravam, cada uma, 60 formatos diferentes na mesma sessao. No fim os 120 tem de
// estar la: leitura-alteracao-gravacao sem trava perde o que a outra gravou no meio.
void teste_sessao_edicoes_simultaneas_nao_perdem_campo(TestResult* r)
{
    char id[80], dir[600], arq[700]; Trabalho a, b; Fio fa, fb; Element* raiz; char* txt = 0; long n = 0; FILE* f; int i, faltam = 0; char primeira[24] = "";

    t_start(r);
    T_ASSERT(r, sessao_nova(id, sizeof(id)), "nao criou a sessao");
    memset(&a, 0, sizeof(a)); memset(&b, 0, sizeof(b));
    a.id = id; a.prefixo = 'a'; b.id = id; b.prefixo = 'b';
    fa = fio_inicia(grava_formatos, &a); fb = fio_inicia(grava_formatos, &b);
    fio_espera(fa); fio_espera(fb);
    T_ASSERT(r, a.falhas == 0 && b.falhas == 0, "%d gravacoes de formato falharam", a.falhas + b.falhas);

    frag_session_dir(id, dir, sizeof(dir));
    snprintf(arq, sizeof(arq), "%s/session.json", dir);
    raiz = frag_session_read(id);
    T_ASSERT(r, raiz != 0, "o session.json ficou ilegivel depois das gravacoes simultaneas");
    yb_free(raiz);
    f = fopen(arq, "rb");
    T_ASSERT(r, f != 0, "sem session.json");
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    txt = (char*)malloc((size_t)n + 1);
    n = (long)fread(txt, 1, (size_t)n, f); fclose(f); txt[n] = 0;
    for (i = 0; i < VOLTAS * 2; i++)
    {
        char chave[24]; snprintf(chave, sizeof(chave), "\"%c%02d\"", i < VOLTAS ? 'a' : 'b', i % VOLTAS);
        if (!strstr(txt, chave)) { if (!faltam) snprintf(primeira, sizeof(primeira), "%s", chave); faltam++; }
    }
    free(txt);
    frag_session_delete(id);
    T_ASSERT(r, faltam == 0, "%d de %d formatos gravados por duas threads ao mesmo tempo se perderam (o primeiro: %s)", faltam, VOLTAS * 2, primeira);
}

FIO_FN(le_sem_parar)
{
    Trabalho* w = (Trabalho*)arg;
    while (!w->parar)
    {
        Element* e = frag_session_read(w->id);
        w->lidas++;
        if (!e) w->ruins++; else yb_free(e);
    }
    return 0;
}

// ---- Sessao.InterrompidaNaQuedaVoltaComoErro (RELEASE.html, item 2.1.8) -----------------------
// O processo cai no meio de um preparo: o session.json fica "running" e a pasta com a saida pela
// metade. Na subida seguinte (frag_session_init com a raiz) nada roda nesta sessao, entao ela tem
// de virar erro, sem a saida parcial e com a fonte preservada; e sessao que nao estava rodando
// fica como estava.
static void cria_arquivo(const char* dir, const char* nome)
{
    char p[800]; FILE* f; snprintf(p, sizeof(p), "%s/%s", dir, nome);
    f = fopen(p, "wb"); if (f) { fputs("x", f); fclose(f); }
}
static int tem_arquivo(const char* dir, const char* nome) { char p[800]; snprintf(p, sizeof(p), "%s/%s", dir, nome); return gw_file_exists(p); }

void teste_sessao_interrompida_na_queda_volta_como_erro(TestResult* r)
{
    char caiu[80], pronta[80], dcaiu[600], dpronta[600], estado[32] = "", msg[256] = "";
    Element* raiz;

    t_start(r);
    T_ASSERT(r, sessao_nova(caiu, sizeof(caiu)), "nao criou a sessao");
    T_ASSERT(r, frag_session_create("pronta", pronta, sizeof(pronta)) == 1, "nao criou a segunda sessao");
    frag_session_dir(caiu, dcaiu, sizeof(dcaiu)); frag_session_dir(pronta, dpronta, sizeof(dpronta));

    // a que caiu: fonte, saida pela metade, gravacao de session.json interrompida, estado "running" sem job
    cria_arquivo(dcaiu, "source.mp4"); cria_arquivo(dcaiu, "180p-0.m4s"); cria_arquivo(dcaiu, "180p.m3u8"); cria_arquivo(dcaiu, "init-180p.mp4");
    cria_arquivo(dcaiu, "session.json.tmp");
    T_ASSERT(r, frag_session_set_state(caiu, FRAG_RUNNING, "") == 1, "nao marcou a sessao como rodando");
    // a pronta: terminou antes, tem saida
    cria_arquivo(dpronta, "source.mp4"); cria_arquivo(dpronta, "master.m3u8");
    T_ASSERT(r, frag_session_set_state(pronta, FRAG_DONE, "") == 1, "nao marcou a segunda sessao como pronta");

    // "reinicio": o servidor sobe de novo sobre a mesma raiz
    T_ASSERT(r, frag_session_init(RAIZ_SESSAO) == 1, "a subida falhou");

    raiz = frag_session_read(caiu);
    T_ASSERT(r, raiz != 0, "a sessao que caiu ficou ilegivel");
    {
        Element* e = yason_find_element(raiz, "state");
        if (e && e->Value.Content) snprintf(estado, sizeof(estado), "%s", e->Value.Content);
        e = yason_find_element(raiz, "message");
        if (e && e->Value.Content) snprintf(msg, sizeof(msg), "%s", e->Value.Content);
    }
    yb_free(raiz);
    T_ASSERT(r, strcmp(estado, "running") != 0, "depois de reiniciar, a sessao que caiu no meio do preparo continua \"running\" sem nada rodando");
    T_ASSERT(r, strcmp(estado, "error") == 0 && strstr(msg, "interromp") != 0, "a sessao que caiu devia ficar como erro, dizendo que foi interrompida (ficou \"%s\": \"%s\")", estado, msg);
    T_ASSERT(r, !tem_arquivo(dcaiu, "180p-0.m4s") && !tem_arquivo(dcaiu, "180p.m3u8") && !tem_arquivo(dcaiu, "init-180p.mp4"), "a saida pela metade continua na pasta");
    T_ASSERT(r, !tem_arquivo(dcaiu, "session.json.tmp"), "a gravacao interrompida do session.json continua na pasta");
    T_ASSERT(r, tem_arquivo(dcaiu, "source.mp4"), "a fonte foi apagada junto com a saida parcial: o usuario teria de mandar o video de novo");
    T_ASSERT(r, tem_arquivo(dpronta, "master.m3u8") && tem_arquivo(dpronta, "source.mp4"), "a sessao que nao estava rodando perdeu arquivos na subida");
    frag_session_delete(caiu); frag_session_delete(pronta);
}

// ---- Sessao.LeituraDuranteGravacaoVeArquivoInteiro -------------------------------------------
// Uma thread le o session.json sem parar enquanto outra o regrava 300 vezes. Toda leitura tem
// de achar um arquivo inteiro (o de antes ou o de depois): gravar por cima, truncando primeiro,
// deixa uma janela em que o arquivo esta vazio ou pela metade.
void teste_sessao_leitura_durante_gravacao_ve_arquivo_inteiro(TestResult* r)
{
    char id[80]; Trabalho leitor; Fio fl; int i, falhas = 0;

    t_start(r);
    T_ASSERT(r, sessao_nova(id, sizeof(id)), "nao criou a sessao");
    memset(&leitor, 0, sizeof(leitor)); leitor.id = id;
    fl = fio_inicia(le_sem_parar, &leitor);
    for (i = 0; i < 300; i++)
        if (frag_session_set_state(id, (i & 1) ? FRAG_RUNNING : FRAG_IDLE, (i & 1) ? "uma mensagem de estado um pouco mais comprida" : "") != 1) falhas++;
    leitor.parar = 1;
    fio_espera(fl);
    frag_session_delete(id);
    T_ASSERT(r, falhas == 0, "%d de 300 gravacoes falharam com um leitor ao mesmo tempo", falhas);
    T_ASSERT(r, leitor.lidas > 0, "o leitor nao chegou a ler");
    T_ASSERT(r, leitor.ruins == 0, "%d de %d leituras feitas durante as gravacoes acharam o session.json vazio ou pela metade", leitor.ruins, leitor.lidas);
}

// ---- Persistencia: erros reais do estado nao podem virar sucesso ----------------------------
static int campo_igual(Element* root, const char* nome, const char* valor)
{
    Element* e = root ? yason_find_element(root, nome) : 0;
    return e && e->Value.Content && strcmp(e->Value.Content, valor) == 0;
}

static int arquivo_tem(const char* dir, const char* nome, const char* texto)
{
    char p[800], b[128] = ""; snprintf(p, sizeof(p), "%s/%s", dir, nome);
    FILE* f = fopen(p, "rb"); if (!f) return 0;
    size_t n = fread(b, 1, sizeof(b) - 1, f); fclose(f); b[n] = 0;
    return strcmp(b, texto) == 0;
}

static void arquivo_texto(const char* dir, const char* nome, const char* texto)
{
    char p[800]; snprintf(p, sizeof(p), "%s/%s", dir, nome);
    FILE* f = fopen(p, "wb"); if (f) { fputs(texto, f); fclose(f); }
}

void teste_sessao_inicio_exige_estado_persistido(TestResult* r)
{
    char id[80], dir[600], bloco[800]; int iniciou, livre, iniciou_depois, terminou = 0;
    t_start(r);
    T_ASSERT(r, sessao_nova(id, sizeof(id)), "nao criou a sessao");
    frag_session_dir(id, dir, sizeof(dir));
    snprintf(bloco, sizeof(bloco), "%s/session.json.tmp", dir);
    T_ASSERT(r, gw_mkdir_p(bloco), "nao criou o bloqueio da gravacao de estado");
    iniciou = frag_session_job_begin(id) != 0;
    livre = !frag_session_running(id);
    gw_rmtree(bloco);
    if (iniciou) frag_session_job_end(id, FRAG_ERROR, "limpeza do teste");
    iniciou_depois = frag_session_job_begin(id) != 0;
    if (iniciou_depois) terminou = frag_session_job_end(id, FRAG_CANCELLED, "teste");
    frag_session_delete(id);
    T_ASSERT(r, !iniciou && livre, "o job iniciou mesmo sem poder persistir RUNNING, ou deixou uma vaga presa");
    T_ASSERT(r, iniciou_depois && terminou, "a falha de inicio deixou a sessao ou a vaga inutilizavel");
}

void teste_sessao_fim_atomico_e_falha_sem_resultado_parcial(TestResult* r)
{
    char id[80], dir[600], bloco[800]; int falhou, livre, sem_parcial, preservou, ok;
    Element* e;
    FragSessionResult res = { "hls", "/hls/teste/master.m3u8", 1.2,
                              { "hls", "dash" }, { "/hls/teste/master.m3u8", "/hls/teste/master.mpd" } };
    t_start(r);
    T_ASSERT(r, sessao_nova(id, sizeof(id)), "nao criou a sessao");
    frag_session_dir(id, dir, sizeof(dir));
    T_ASSERT(r, frag_session_set_format(id, "anterior", "/anterior.mpd"), "nao preparou o formato anterior");
    cria_arquivo(dir, "source.mp4"); cria_arquivo(dir, "master.m3u8"); cria_arquivo(dir, "master.mpd");
    T_ASSERT(r, frag_session_job_begin(id) != 0, "nao iniciou o job");
    snprintf(bloco, sizeof(bloco), "%s/session.final.json", dir);
    T_ASSERT(r, gw_mkdir_p(bloco), "nao criou o bloqueio da gravacao final");
    falhou = !frag_session_job_finish(id, FRAG_DONE, "", &res);
    livre = !frag_session_running(id);
    e = frag_session_read(id);
    Element* formatos = e ? yason_find_element(e, "formats") : 0;
    sem_parcial = campo_igual(e, "state", "error") && campo_igual(formatos, "anterior", "/anterior.mpd")
                   && !yason_find_element(e, "playlist") && !yason_find_element(formatos, "hls") && !yason_find_element(formatos, "dash");
    if (e) yb_free(e);
    gw_rmtree(bloco);
    frag_session_init(RAIZ_SESSAO);
    preservou = tem_arquivo(dir, "source.mp4") && tem_arquivo(dir, "master.m3u8") && tem_arquivo(dir, "master.mpd");
    ok = frag_session_job_begin(id) != 0 && frag_session_job_finish(id, FRAG_DONE, "", &res);
    e = frag_session_read(id); formatos = e ? yason_find_element(e, "formats") : 0;
    ok = ok && campo_igual(e, "state", "done") && campo_igual(e, "playlist", res.Playlist)
         && campo_igual(formatos, "hls", res.FormatUrl[0]) && campo_igual(formatos, "dash", res.FormatUrl[1]);
    if (e) yb_free(e);
    frag_session_delete(id);
    T_ASSERT(r, falhou && livre, "a gravacao final falhou mas o job informou sucesso ou reteve a vaga");
    T_ASSERT(r, sem_parcial, "a falha publicou so parte dos novos metadados ou perdeu o formato anterior");
    T_ASSERT(r, preservou, "o reinicio apagou a fonte ou a saida completa depois de falha de metadados");
    T_ASSERT(r, ok, "a tentativa seguinte nao publicou estado, resultado e formatos juntos");
}

void teste_sessao_journal_recupera_sem_inventar_sucesso(TestResult* r)
{
    char id[80], dir[600], texto[1600]; Element* e; int recuperou, preservou, erro;
    t_start(r);
    T_ASSERT(r, sessao_nova(id, sizeof(id)), "nao criou a sessao");
    frag_session_dir(id, dir, sizeof(dir));
    cria_arquivo(dir, "source.mp4"); cria_arquivo(dir, "master.m3u8");
    T_ASSERT(r, frag_session_set_state(id, FRAG_RUNNING, ""), "nao marcou a interrupcao");
    snprintf(texto, sizeof(texto), "{\"id\":\"%s\",\"state\":\"done\",\"protocol\":\"hls\",\"playlist\":\"/hls/%s/master.m3u8\",\"formats\":{\"hls\":\"/hls/%s/master.m3u8\"}}", id, id, id);
    arquivo_texto(dir, "session.final.json", texto);
    frag_session_init(RAIZ_SESSAO);
    e = frag_session_read(id);
    recuperou = campo_igual(e, "state", "done") && yason_find_element(e, "formats") && !tem_arquivo(dir, "session.final.json");
    if (e) yb_free(e);
    preservou = tem_arquivo(dir, "source.mp4") && tem_arquivo(dir, "master.m3u8");
    // Sem candidato completo, manifesto existente (inclusive stale) so autoriza preservar.
    frag_session_set_state(id, FRAG_RUNNING, "");
    arquivo_texto(dir, "session.final.json", "{\"state\":\"done\"");
    frag_session_init(RAIZ_SESSAO);
    e = frag_session_read(id); erro = campo_igual(e, "state", "error"); if (e) yb_free(e);
    preservou = preservou && tem_arquivo(dir, "source.mp4") && tem_arquivo(dir, "master.m3u8");
    frag_session_delete(id);
    T_ASSERT(r, recuperou, "o journal completo nao recuperou os metadados finais");
    T_ASSERT(r, erro && preservou, "manifesto sem journal valido virou sucesso ou perdeu arquivos");
}

void teste_sessao_clone_falha_nao_publica_sessao_incompleta(TestResult* r)
{
    char id[80], probe[80], clone[80] = "nao_alterado"; long long bytes; int rc, iguais; Element* e;
    t_start(r);
    T_ASSERT(r, sessao_nova(id, sizeof(id)), "nao criou a sessao");
    T_ASSERT(r, frag_session_set_input(id, "file", "configuracao-que-tem-de-ser-clonada-sem-ser-perdida-quando-o-segundo-write-falhar-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx", "h264", 640, 360, 24, 2), "nao gravou a configuracao");
    bytes = gw_bytes_gravados();
    T_ASSERT(r, frag_session_create(0, probe, sizeof(probe)), "nao criou a referencia do tamanho inicial");
    bytes = gw_bytes_gravados() - bytes;
    frag_session_delete(probe);
    Element* lista = frag_session_list(); Element* arr = yason_find_element(lista, "sessions");
    int antes = arr ? (int)arr->Children.Count : -1; yb_free(lista);
    // A primeira gravacao (sessao vazia) cabe; a copia da configuracao, maior, nao.
    gw_falha_de_gravacao_apos(bytes + 32);
    rc = frag_session_fork(id, clone, sizeof(clone));
    gw_falha_de_gravacao_apos(-1);
    lista = frag_session_list(); arr = yason_find_element(lista, "sessions");
    iguais = arr && (int)arr->Children.Count == antes; yb_free(lista);
    e = frag_session_read(id); int fonte_inteira = e && yason_find_element(e, "input"); if (e) yb_free(e);
    if (rc && clone[0]) frag_session_delete(clone);
    frag_session_delete(id);
    T_ASSERT(r, !rc && !clone[0] && iguais, "fork informou sucesso ou deixou clone vazio depois de perder a configuracao");
    T_ASSERT(r, fonte_inteira, "falha ao clonar alterou a sessao original");
}

void teste_sessao_adocao_falha_preserva_ambos_os_videos(TestResult* r)
{
    char de[80], para[80], dde[600], dpara[600]; int rc, intactos, mudou; Element* e;
    t_start(r);
    T_ASSERT(r, sessao_nova(de, sizeof(de)), "nao criou a origem");
    T_ASSERT(r, frag_session_create("destino", para, sizeof(para)), "nao criou o destino");
    frag_session_dir(de, dde, sizeof(dde)); frag_session_dir(para, dpara, sizeof(dpara));
    arquivo_texto(dde, "source.mp4", "fonte nova"); arquivo_texto(dpara, "source.mp4", "fonte antiga");
    arquivo_texto(dpara, "master.m3u8", "saida antiga");
    frag_session_set_output(de, "hls", "h265", 640, 360, 24, 300000);
    frag_session_set_state(para, FRAG_DONE, ""); frag_session_set_format(para, "hls", "/antiga.m3u8");
    gw_falha_de_gravacao_apos(0);
    rc = frag_session_adopt(de, para);
    gw_falha_de_gravacao_apos(-1);
    intactos = frag_session_exists(de) && frag_session_exists(para) && arquivo_tem(dde, "source.mp4", "fonte nova")
               && arquivo_tem(dpara, "source.mp4", "fonte antiga") && arquivo_tem(dpara, "master.m3u8", "saida antiga");
    e = frag_session_read(para); intactos = intactos && campo_igual(e, "state", "done") && campo_igual(e, "id", para); if (e) yb_free(e);
    mudou = !rc && intactos && frag_session_adopt(de, para) == 1;
    e = frag_session_read(para); Element* o = e ? yason_find_element(e, "output") : 0;
    mudou = mudou && !frag_session_exists(de) && arquivo_tem(dpara, "source.mp4", "fonte nova")
            && !tem_arquivo(dpara, "master.m3u8") && campo_igual(e, "id", para) && campo_igual(e, "state", "ready") && campo_igual(o, "codec", "h265");
    if (e) yb_free(e);
    frag_session_delete(de); frag_session_delete(para);
    T_ASSERT(r, rc == 0 && intactos, "a falha de metadados apagou/moveu dados de uma das sessoes ou retornou sucesso");
    T_ASSERT(r, mudou, "a tentativa seguinte nao transferiu fonte, identidade e configuracao sem resultado antigo");
}

void teste_sessao_troca_final_falha_recupera_journal(TestResult* r)
{
    t_start(r);
#ifdef _WIN32
    char id[80], dir[600], arq[800]; Element* e; int rc, candidato, recuperou;
    FragSessionResult res = { "hls", "/final/master.m3u8", 0.5, { "hls", 0 }, { "/final/master.m3u8", 0 } };
    T_ASSERT(r, sessao_nova(id, sizeof(id)), "nao criou a sessao");
    frag_session_dir(id, dir, sizeof(dir));
    cria_arquivo(dir, "source.mp4"); cria_arquivo(dir, "master.m3u8");
    T_ASSERT(r, frag_session_job_begin(id) != 0, "nao iniciou o job");
    snprintf(arq, sizeof(arq), "%s/session.json", dir);
    // Permite ler os metadados, mas nega a remocao/troca do arquivo atual. O candidato
    // inteiro cabe no disco: a falha real esta apenas na publicacao atomica dele.
    HANDLE trava = CreateFileA(arq, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (trava == INVALID_HANDLE_VALUE)
    { frag_session_job_end(id, FRAG_ERROR, "limpeza do teste"); frag_session_delete(id); T_ASSERT(r, 0, "nao bloqueou a troca do arquivo"); }
    rc = frag_session_job_finish(id, FRAG_DONE, "", &res);
    candidato = tem_arquivo(dir, "session.final.json") && !frag_session_running(id);
    CloseHandle(trava);
    frag_session_init(RAIZ_SESSAO);
    e = frag_session_read(id);
    recuperou = campo_igual(e, "state", "done") && campo_igual(e, "playlist", res.Playlist)
                && !tem_arquivo(dir, "session.final.json") && tem_arquivo(dir, "source.mp4") && tem_arquivo(dir, "master.m3u8");
    if (e) yb_free(e);
    frag_session_delete(id);
    T_ASSERT(r, !rc && candidato, "troca atomica falhou mas nao reteve o candidato completo ou retornou sucesso");
    T_ASSERT(r, recuperou, "nao recuperou o journal apos liberar o arquivo, ou apagou a saida pronta");
#else
    T_SKIP(r, "a negacao de compartilhamento para trocar arquivo e especifica do Windows; recuperacao do journal e coberta no teste portavel");
#endif
}
