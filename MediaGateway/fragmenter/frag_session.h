//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  frag_session: sessao de fragmentacao. Cada sessao e uma subpasta sob a raiz de videos,
//  com os arquivos gerados (init/chunks/manifesto) e um `session.json` (renderizado pelo
//  yason) descrevendo entrada, saida, estado e pistas.
//
//  Por que existe: antes a "sessao" era so o nome de uma pasta vindo de um header HTTP.
//  Nao havia listagem, nao havia como cancelar, e um processo interrompido no meio deixava
//  a pasta num estado meio-escrito que a proxima fragmentacao herdava. Aqui o estado mora
//  em DISCO (nada global no processo), entao reiniciar o servidor nao perde nem confunde
//  nada, e cada sessao e independente da anterior.
//
//  Concorrencia: o registro de jobs (id -> GwControl) e protegido por mutex. O cancelamento
//  so levanta a flag; quem observa e o gateway, que aborta de forma cooperativa e limpa.

#pragma once

#include <stddef.h>
#include "sync_gateway.h"   // GwControl

// StringX/ListX antes do yason: o gw_base.h (puxado pelo sync_gateway) liga
// XPB_SKIP_UMBRELLA, entao o xplatbase.h que o yason inclui nao traz mais esses tipos.
#include "list_hander.h"
#include "string_handler.h"
#include "yason_element.h"  // Element
#include "mp4_timing.h"     // Mp4Meta

typedef enum
{
    FRAG_IDLE = 0,      // criada, sem fonte processada
    FRAG_READY,         // fonte carregada e sondada; pronta para fragmentar
    FRAG_RUNNING,       // fragmentacao em andamento
    FRAG_DONE,          // saida publicada
    FRAG_CANCELLED,     // interrompida; a saida NAO foi publicada
    FRAG_ERROR
}
FragState;

const char* frag_state_name(FragState s);

// Define a raiz onde as sessoes vivem (ex.: "web/hls") e cria a pasta se faltar.
// Idempotente; chamar uma vez no boot. 1 = ok.
int  frag_session_init(const char* root);

// Cria uma sessao: gera o id, cria a pasta e grava o session.json inicial.
// 'name' e um rotulo humano opcional. out_id recebe o id gerado. 1 = ok.
int  frag_session_create(const char* name, char* out_id, size_t id_size);

int  frag_session_exists(const char* id);
int  frag_session_delete(const char* id);     // cancela o job em voo (se houver) e apaga a pasta

// Caminho da pasta da sessao (ex.: "web/hls/<id>"). 1 = ok.
int  frag_session_dir(const char* id, char* out, size_t size);

// Onde fica a fonte da sessao: "<pasta da sessao>/source.mp4". 1 = ok.
int  frag_session_source_path(const char* id, char* out, size_t size);

// Deixa a pasta 'id' pronta para receber uma fonte NOVA: garante a raiz, tira o que havia
// (numa sessao o session.json fica e so sai o que foi gerado; numa pasta avulsa sai tudo) e
// cria a pasta. E o que quem recebe um upload chama antes de gravar a fonte. Devolve
// FRAG_DIR_OK ou o passo que falhou.
#define FRAG_DIR_OK          1
#define FRAG_DIR_SEM_RAIZ    0    // nao criou a raiz das sessoes
#define FRAG_DIR_EM_USO     (-1)  // nao limpou a saida anterior (arquivo em uso)
#define FRAG_DIR_SEM_PASTA  (-2)  // nome invalido ou a pasta nao pode ser criada
int  frag_session_prepare_dir(const char* id);

// Remove os arquivos gerados da sessao (init/chunks/manifesto/source) preservando o
// session.json. Refragmentar apagando a pasta inteira destruiria o proprio estado da
// sessao -- e um upload novo tem que comecar de uma pasta limpa, senao sobram segmentos
// da configuracao anterior e o player mistura as duas. 1 = pasta limpa ao final.
int  frag_session_clear_output(const char* id);

// Estado em disco. O Element devolvido pertence ao chamador (yb_free).
// frag_session_read: o session.json da sessao. NULL se nao existir.
// frag_session_list: {"sessions":[ ... ]} — sempre um objeto, nunca NULL.
Element* frag_session_read(const char* id);
Element* frag_session_list(void);

// Grava/atualiza campos do session.json. Os setters leem, alteram e regravam:
// o arquivo e pequeno e assim nunca fica meio escrito por um caminho de erro.
int frag_session_set_state(const char* id, FragState state, const char* message);
int frag_session_set_input(const char* id, const char* kind, const char* device, const char* codec,
                           int width, int height, double fps, double duration);
int frag_session_set_output(const char* id, const char* protocol, const char* codec,
                            int width, int height, double fps, int bitrate);
// Resultado publicado: protocolo ("hls"/"dash"/"mp4") e a URL do manifesto (ou do arquivo).
// E o que a biblioteca de videos usa para abrir a reproducao sem fragmentar de novo.
int frag_session_set_result(const char* id, const char* protocol, const char* playlist, double elapsed_sec);

// Formatos prontos para tocar: objeto "formats" { chave: url do manifesto }. O mesmo video pode
// ter mais de um na mesma pasta ("hls", "dash" -- os dois sobre os MESMOS segmentos fMP4 --,
// "dash-vp9", "dash-av1"); o set_result guarda so o ultimo preparado. url vazia remove a chave.
int frag_session_set_format(const char* id, const char* key, const char* url);

// Arquivo cortado sem recodificar: "recode", "smart", "copy" ou "showall" (ver GwCutMode; os
// tres primeiros valem no pedido de copia, "showall" em qualquer saida). Campo "cutFiles" do session.json; vazio = a sessao nao escolheu e vale o do
// servidor. O get devolve 1 se a sessao existe (out fica vazio quando ela nao escolheu).
int frag_session_set_cut_mode(const char* id, const char* modo);
int frag_session_get_cut_mode(const char* id, char* out, size_t size);

// ---- biblioteca: cada video na pasta do PROPRIO hash -----------------------------------
// Identidade do video, que vira o nome da pasta (16 hex): hash dos metadados DESCRITIVOS
// (titulo, autor, album, data, descricao, mais duracao e resolucao, para que dois cortes com
// o mesmo titulo nao colidam); sem eles, hash do CONTEUDO do arquivo inteiro. FNV-1a de 64
// bits: identifica, nao protege (nao e uso criptografico). *por_metadados: 1/0. 'meta' recebe
// os metadados lidos (pode ser NULL). 1 = ok; 0 = arquivo ilegivel.
int frag_video_id(const char* source_path, char* out, size_t size, int* por_metadados, Mp4Meta* meta);

// 1 se a sessao ja guarda um video (tem os metadados de um upload).
int frag_session_has_media(const char* id);

// Sessao nova com a CONFIGURACAO de 'id' (entrada/saida), sem o video nem o resultado. E onde
// um upload entra quando a sessao selecionada ja guarda outro video: o video preparado antes
// nao pode ser sobrescrito. 1 = ok, out_id recebe o id novo.
int frag_session_fork(const char* id, char* out_id, size_t id_size);

// Passa a sessao 'id' para a pasta 'novo_id' (o hash do video). Pasta nova: renomeia (e o
// "id" do session.json). Pasta ja existente (o mesmo video, preparado antes): a fonte recem-
// enviada e a configuracao da sessao vao para ela, a saida antiga e limpa, e a sessao
// temporaria some. 1 = ok; 0 = falhou; -1 = o video ja esta sendo preparado (job em voo).
int frag_session_adopt(const char* id, const char* novo_id);

// Metadados exibidos pela biblioteca: os do MP4 e o nome do arquivo enviado (fallback do
// titulo). por_metadados diz de onde veio o hash ("metadata"/"content").
int frag_session_set_media(const char* id, const Mp4Meta* meta, const char* file_name, int por_metadados,
                           double duration, int width, int height);
// Liga a varredura de alcancabilidade (mem_leak_watch da xplatbase) ao FIM de cada job.
// O monitor ja e iniciado pelo platform_init, mas com limiares de 70%/90% da RAM fisica:
// na pratica ele nunca dispara sozinho. Forcar o scan exatamente na fronteira da sessao e
// o que produz um relatorio util -- e caro (suspende as threads uma a uma), por isso fica
// sob demanda, nao ligado no uso normal.
void frag_session_set_leak_scan(int on);

// Balanco do memory_pool medido ENTRE o inicio e o fim do job desta sessao. E o
// instrumento que responde "a ferramenta acumula memoria de uma sessao para a outra?":
// se 'live' cresce um valor parecido a cada sessao, alguma coisa nao esta sendo liberada.
int frag_session_set_memory(const char* id, long long live_delta, long long os_reserved_delta,
                            unsigned long long allocs, unsigned long long frees);

// Le de volta o que a UI gravou. Campos ausentes ou vazios saem como 0/"" -- e a
// convencao de "nao escolhido, herda da entrada" que o MediaProfile ja entende.
// Retorna 1 se a sessao existe.
int frag_session_get_output(const char* id, char* codec, size_t codec_size,
                            int* width, int* height, double* fps, int* bitrate);
int frag_session_get_input(const char* id, char* kind, size_t kind_size,
                           char* device, size_t device_size, char* codec, size_t codec_size,
                           int* width, int* height, double* fps);

int frag_session_add_track(const char* id, const char* name, int width, int height, int bandwidth);
int frag_session_clear_tracks(const char* id);

// ---- Registro de jobs em execucao ----------------------------------------
// begin: marca a sessao como RUNNING e devolve o GwControl a passar ao gateway_run.
// NULL se ja tem job, faltam vagas ou o RUNNING de uma sessao existente nao pode ser salvo.
// Pasta avulsa (sem session.json) continua exclusiva/cancelavel. Sempre parear com end/finish.
GwControl* frag_session_job_begin(const char* id);

// Metadados da publicacao: resultado, formatos, estado e memoria sao uma gravacao so.
// Os ponteiros so precisam valer durante job_finish. FormatKey vazio nao altera o formato.
typedef struct
{
    const char* Protocol;
    const char* Playlist;
    double      Elapsed;
    const char* FormatKey[2];
    const char* FormatUrl[2];
} FragSessionResult;

// 1 = estado final salvo (ou pasta avulsa); 0 = falha de persistencia, nunca sinalizar DONE.
// Fonte/encoder devem estar fechados antes. O job so sai do registro depois da gravacao ou
// do registro recuperavel da falha. Candidato final completo fica em session.final.json se
// a troca atomica falhar; a subida seguinte tenta conclui-la preservando a saida pronta.
int frag_session_job_finish(const char* id, FragState final_state, const char* message,
                            const FragSessionResult* result);
int frag_session_job_end(const char* id, FragState final_state, const char* message);

// Pede o cancelamento cooperativo. 1 = havia job em voo e a flag foi levantada.
int        frag_session_cancel(const char* id);

// Encerramento do processo: cancela todo job em voo e espera ate 'timeout_ms' eles sairem (cada
// sessao fica "cancelled", sem saida publicada). Devolve quantos ainda rodavam no fim do prazo.
int        frag_session_cancel_all(int timeout_ms);
int        frag_session_running(const char* id);
