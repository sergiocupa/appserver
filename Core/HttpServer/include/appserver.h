//  MIT License � Modified for Mandatory Attribution
//  
//  Copyright(c) 2025 Sergio Paludo
//
//  github.com/sergiocupa
//  
//  Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files, 
//  to use, copy, modify, merge, publish, distribute, and sublicense the software, including for commercial purposes, provided that:
//  
//     01. The original author�s credit is retained in all copies of the source code;
//     02. The original author�s credit is included in any code generated, derived, or distributed from this software, including templates, libraries, or code - generating scripts.
//  
//  THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED.


#ifndef APPSERVER_H
#define APPSERVER_H

#ifdef __cplusplus
extern "C" {
#endif

    #include "appserver_types.h"



    /* Configuracao padrao: porta 8080, prefixo "api", sem pasta web, health desligado,
     * 512 conexoes, 75 s de ociosidade, cabecalho ate 64 KB, corpo ate 1 GB (em disco acima
     * de 8 MB), fila de saida de 8 MB por conexao, heartbeat SSE de 15 s, pool global.
     *
     * Variaveis de ambiente lidas AQUI (e so aqui), sobrepondo o padrao:
     *   APPSERVER_MAX_BODY_MB=<n>          -> MaxBodyBytes
     *   APPSERVER_HEALTH_ALLOW_REMOTE=1    -> HealthAllowRemote
     *
     * EnableHealthMonitor: liga a rota embutida de saude, /<prefix>/health.
     *   true  -> amostra CPU, memoria do processo, contadores do pool do xplatbase e, no
     *            Windows, GPU via PDH. A rota expoe contadores internos do processo SEM
     *            passar por autenticacao; por isso so atende a propria maquina, salvo
     *            HealthAllowRemote -- ver a ressalva em health_controller.c.
     *   false -> o monitor nao inicializa, a consulta do PDH nao abre, nenhuma amostra e
     *            colhida e /<prefix>/health nao existe (cai na rota nao encontrada).
     *
     *  O que o campo NAO muda: pdh.dll continua mapeada no processo nos dois casos,
     *  porque o import e estatico (ver a nota em health_monitor.c). d3d11.dll e dxgi.dll
     *  tambem aparecem sempre, mas vem do encode por hardware em Core/codecs/media/hw_dec_mf.c,
     *  nada a ver com este monitor. Em nenhum dos casos roda codigo de PDH com false.
     */
    AppServerConfig appserver_config_default(void);

    // Sem XPLATBASE_API: com XPLATBASE_USE_SHARED ele vira __declspec(dllimport), ou seja,
    // declarava esta funcao como IMPORTADA da DLL do xplatbase -- e ela e definida aqui, numa
    // biblioteca estatica. O MSVC avisava (C4273, vinculo de dll inconsistente).
    // bind_list belongs to the caller: release it after destroy/shutdown; do not mutate it while serving.
    /* A part of the server outside this library adds its own block to GET /api/health: 'fn' writes one JSON
 * value into out and returns its length (0 = nothing to say). NULL removes it; when this returns, fn is not
 * running any more. One block. */
typedef int (*AppHealthPart)(void* user, char* out, size_t cap);
void appserver_health_part(const char* name, AppHealthPart fn, void* user);
/* 1 = this request may see what is inside the process (the rule of /api/health: this machine only, or
 * HealthAllowRemote); 0 = the answer is already the refusal. */
int  appserver_health_allowed(Message* message);

AppServerInfo* appserver_create(const AppServerConfig* config, FunctionBindList* bind_list);
    // Para todos os servidores criados e libera o que eles usam. Estava so no .c: quem chamava
    // caia na declaracao implicita (C4013), que no C assume retorno int.
    void appserver_shutdown(void);
    // Stop one instance, finish accepted jobs and release it. Jobs must cooperate with
    // application cancellation before this call. Do not call from its own handlers/jobs.
    void appserver_destroy(AppServerInfo* server);
    int appserver_port(const AppServerInfo* server);
    AppServerInfo* app_request_server(const Message* request);
    // Endereco de quem fez a requisicao (ex.: "127.0.0.1"); "" se desconhecido. Vale enquanto a
    // requisicao viver.
    const char* app_request_address(const Message* request);

    void app_add_receiver(FunctionBindList* list, const char* route, MessageMatchReceiverCalback function, bool with_callback);
    /* Rota LONGA: o handler pode demorar (processar video, esperar hardware, transmitir um
     * fluxo). Ele roda na pista longa (Config.LongWorkers threads fixas), fora dos workers que
     * atendem as rotas curtas, e a conexao dele espera: as requisicoes seguintes da mesma
     * conexao so sao atendidas depois, na ordem. As outras conexoes nao sentem nada.
     * Rota comum (app_add_receiver) deve ser curta: roda direto na tarefa que leu a
     * requisicao. */
    void app_add_receiver_long(FunctionBindList* list, const char* route, MessageMatchReceiverCalback function);

    /* Rota comum que, MEDIDA, demora (acima de Config.SlowRouteUs em 3 execucoes seguidas)
     * passa sozinha a rodar fora do reator (numa tarefa do pool), e volta quando fica rapida.
     * Diagnostico: 1 = aprendida como lenta, 0 = nao, -1 = rota nao existe. */
    int  app_route_is_slow(AppServerInfo* server, const char* route);

    /* Canal SSE: responde a requisicao com um fluxo text/event-stream. Os eventos saem pela
     * fila da conexao (cliente lento nao trava quem publica; cliente que nao le cai ao passar
     * de Config.MaxOutputQueueBytes). Quando o handler retorna, o canal e a conexao sao
     * fechados pelo servidor -- a rota tem de ser longa. */
    AppChannel* app_channel_sse(Message* request);
    bool      app_channel_event(AppChannel* channel, const char* name, const char* data);   // name pode ser 0
    void      app_channel_close(AppChannel* channel);
    bool      app_channel_active(AppChannel* channel);   // false = o cliente saiu (ou o envio falhou)

    /* ---- Perfil do pool de tarefas (energia x vazao) --------------------------------------
     *
     * Config.PoolProfile escolhe o perfil do pool de tarefas do xplatbase na criacao do
     * servidor (-1, o padrao, nao mexe). Com POOL_PERFIL_ECONOMIA, um trabalho que precisa
     * de vazao por um tempo pede performance; o ultimo a terminar devolve economia. Os jobs
     * (app_job_start) fazem isso sozinhos quando Config.JobsInPerformance (padrao).
     * Sem perfil economia configurado, as duas funcoes nao fazem nada.
     */
    void app_performance_profile_begin(AppServerInfo* server);
    void app_performance_profile_end(AppServerInfo* server);

    /* ---- Topicos: publica / assina, com estado retido --------------------------------------
     *
     * app_subscribe: responde a requisicao com um fluxo SSE que recebe primeiro o RETIDO do
     *   topico (ver app_publish) e depois tudo o que for publicado. O handler retorna NA HORA
     *   (a rota deve ser CURTA): a conexao fica aberta no reator sem ocupar thread nenhuma.
     *   O fluxo fecha quando o topico encerra.
     *
     * app_publish: slot = 0 -> ACUMULA (todo assinante novo recebe, em ordem: "start",
     *   "done", "error"...); slot != 0 -> SUBSTITUI o ultimo valor daquele slot (progresso:
     *   quem chega so precisa do mais recente, por pista).
     *
     * app_topic_close: fecha os fluxos dos assinantes. O retido fica 5 min para quem
     *   reconectar logo depois do fim.
     *
     * Entrega: quem publica manda aos assinantes ele mesmo ate Config.SseTurnUs; o que sobra
     *   vai em pistas (no maximo Config.SseMaxPerLane assinantes cada) para o pool, e quem
     *   publica tambem pega pistas. app_publish so retorna com o evento entregue a todos:
     *   a ordem dos eventos se mantem e nao se acumula fila. Poucos assinantes: nenhuma
     *   tarefa (nao acorda thread). app_topic_lanes: pistas mandadas ao pool (diagnostico).
     */
    bool app_subscribe(Message* request, const char* topic);
    void app_publish(AppServerInfo* server, const char* topic, const char* slot, const char* data);
    void app_topic_close(AppServerInfo* server, const char* topic);
    int  app_topic_subscribers(AppServerInfo* server, const char* topic);
    int  app_topic_lanes(AppServerInfo* server);

    /* ---- Jobs: trabalho longo, UM por chave ---------------------------------------------------
     *
     * Roda na pista longa e publica no topico de mesmo nome da chave (app_job_publish). Ao
     * terminar, o topico encerra. Se ja ha um job com a chave, nao inicia outro (devolve false
     * e libera 'arg'): quem pediu de novo so precisa assinar o topico.
     */
    typedef struct AppJob AppJob;
    typedef void (*AppJobFn)(AppJob* job, void* arg);
    bool        app_job_start(AppServerInfo* server, const char* key, AppJobFn fn, void* arg, void (*release_arg)(void*));
    void        app_job_publish(AppJob* job, const char* slot, const char* data);
    const char* app_job_key(AppJob* job);
    bool        app_job_running(AppServerInfo* server, const char* key);

    void app_add_receiver_extension(FunctionBindList* list, const char* extension, MessageMatchReceiverCalback function, bool with_callback);
    void app_add_web_resource(FunctionBindList* list, const char* route, MessageMatchReceiverCalback function);
    MessageEmitterCalback app_add_emitter(FunctionBindList* list, const char* route);

    /* Corpo da requisicao. Ate Config.BodyToDiskBytes (8 MB por padrao) ele fica em memoria,
     * em request->Content; acima disso vai direto para um arquivo temporario em
     * Config.TempDir, conforme chega, e request->Content fica vazio. request->ContentLength
     * vale nos dois casos.
     *
     *   app_body_file: caminho do temporario, ou 0 se o corpo esta em memoria. O arquivo
     *                      e apagado quando a requisicao termina.
     *   app_body_save : grava o corpo em 'destination' qualquer que seja o caso. Do temporario
     *                      ele MOVE (no mesmo volume, so renomeia; nada e copiado) e o arquivo
     *                      passa a ser do chamador. Devolve false se nao conseguiu.
     */
    const char* app_body_file(Message* request);
    bool        app_body_save(Message* request, const char* destination);

    /* Espaco do volume onde fica 'path' (pasta ou arquivo existente): livre para este usuario e
     * total, em bytes. false (e -1 nos dois) se o caminho nao existe. Um corpo que vai para
     * arquivo e recusado com 507 quando nao sobrariam 256 MB livres no TempDir depois dele. */
    bool        app_disk_space(const char* path, int64* free_bytes, int64* total_bytes);

    void appserver_http_response_send(AppServerInfo* server, Message* request, HttpStatusCode http_status, ResourceBuffer* object, HeaderAppender header_appender, void* appender_args);


#ifdef __cplusplus
}
#endif

#endif /* APPSERVER */