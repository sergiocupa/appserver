//  Rotas de video: upload da fonte e pedidos de preparo (HLS, DASH, arquivo unico).
//
//  Camada: servidor. Aqui ficam o HTTP (cabecalhos, rotas, corpo do upload), a orquestracao
//  da FONTE (onde o arquivo enviado entra, em que sessao) e a traducao dos eventos do
//  processamento para o protocolo SSE que a pagina consome. O que fazer com o video -- escada
//  de resolucoes, perfil de saida, arquivo cortado, chamada do gateway, registro do resultado
//  -- e do MediaGateway (fragmenter/frag_process.h): este arquivo nao monta perfil nem abre
//  fonte.

#include "video_controller.h"

#ifdef _WIN32
#include <winsock2.h>   // antes do windows.h: senao entra o winsock 1 e conflita
#include <direct.h>
#include <windows.h>
#endif
// SSE sai pelo servidor (app_assinar / topicos): este controller nao toca em socket.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#pragma comment(lib, "ws2_32.lib")

#include "frag_session.h" // sessao: estado em disco, pasta, biblioteca, cancelamento
#include "frag_process.h" // processamento: plano, escada, execucao e eventos
#include "sse_json.h"     // texto JSON dos eventos para a pagina

// Nome de pasta que cabe num id de sessao (frag_session recusa 64 ou mais).
#define FOLDER_MAX 64

// Por THREAD: cada requisicao roda na sua, e o texto e escrito e lido dentro da mesma
// requisicao. Global, dois uploads ao mesmo tempo misturavam as mensagens de erro.
#ifdef _MSC_VER
  static __declspec(thread) char g_last_error[512];
#else
  static _Thread_local char g_last_error[512];
#endif

static int write_input(Message* message, const char* path)
{
    // O arquivo anterior pode estar com lock transitorio (antivirus escaneando o
    // mp4 recem-criado, exclusao pendente apos rmdir, ou leitura em voo). Remove
    // atributos, apaga e tenta algumas vezes ate liberar.
    //
    // app_corpo_salvar: upload grande ja chegou em arquivo temporario e aqui so e MOVIDO
    // (sem copiar nada); upload pequeno, em memoria, e gravado. Antes o corpo inteiro ficava
    // em memoria (um video de 1 GB = 1 GB de RAM) e era regravado aqui.
#ifdef _WIN32
    SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);   // tira somente-leitura antes de apagar
#endif
    DeleteFileA(path);

    for (int attempt = 0; attempt < 15; attempt++)
    {
        if (app_corpo_salvar(message, path)) return 1;
        Sleep(200);
    }
    sprintf_s(g_last_error, sizeof(g_last_error), "nao gravou o corpo em '%s' (%lld bytes, apos retries)", path, (long long)message->ContentLength);
    printf("[hls] %s\n", g_last_error);
    return 0;
}

// Le um header HTTP pelo nome (case-insensitive) de message->Fields.
static int read_header(Message* message, const char* name, char* out, size_t out_size)
{
    size_t name_len = strlen(name);
    for (int i = 0; i < message->Fields.Count; i++)
    {
        MessageField* field = message->Fields.Items[i];
        if (!field || field->Name.Length != (int)name_len)
            continue;

        int equal = 1;
        for (int c = 0; c < field->Name.Length; c++)
        {
            if (tolower((unsigned char)field->Name.Content[c]) != tolower((unsigned char)name[c]))
            {
                equal = 0;
                break;
            }
        }
        if (!equal)
            continue;

        const char* value = field->Param.Value.Content;
        int value_len = (int)field->Param.Value.Length;
        int start = 0;
        while (start < value_len && (value[start] == ' ' || value[start] == '\t'))
            start++;
        int copied = 0;
        for (int v = start; v < value_len && copied < (int)out_size - 1; v++)
            out[copied++] = value[v];
        out[copied] = '\0';
        return copied;
    }
    if (out_size > 0)
        out[0] = '\0';
    return 0;
}

// Mantem apenas caracteres seguros para nome de subpasta em web\hls\<folder>.
static void sanitize_folder(const char* in, char* out, size_t out_size)
{
    size_t o = 0;
    for (size_t i = 0; in && in[i] && o < out_size - 1; i++)
    {
        char ch = in[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')
        {
            out[o++] = ch;
        }
    }
    out[o] = '\0';
    if (o == 0)
        strcpy_s(out, out_size, "current");
}

// Texto para dentro de uma string JSON: aspas, barra invertida e controles escapados.
static void json_esc(const char* in, char* out, size_t cap)
{
    size_t o = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p && o + 7 < cap; p++)
    {
        if (*p == '"' || *p == '\\') { out[o++] = '\\'; out[o++] = (char)*p; }
        else if (*p < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        else out[o++] = (char)*p;
    }
    out[o] = '\0';
}

// %XX -> byte (o nome do arquivo vem com encodeURIComponent: UTF-8 e espacos preservados).
static void url_decode(const char* in, char* out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; in && in[i] && o + 1 < cap; i++)
    {
        if (in[i] == '%' && isxdigit((unsigned char)in[i + 1]) && isxdigit((unsigned char)in[i + 2]))
        {
            char h[3] = { in[i + 1], in[i + 2], 0 };
            out[o++] = (char)strtol(h, 0, 16); i += 2;
        }
        else out[o++] = in[i];
    }
    out[o] = '\0';
}

// ---- Adaptador: eventos do processamento (FragRun + GwEvent) -> SSE do protocolo do front ----
// O texto de cada evento e montado em sse_json.c (testado sem servidor); aqui so se publica.
typedef struct
{
    AppJob*   job;                           // publica no topico do job (quem acompanha assina)
    SseTracks pistas;                        // acumulo p/ o "done" do hls/dash
}
SseAdapter;

static void sse_feedback(void* user, const FragRun* run, const GwEvent* ev)
{
    SseAdapter* a = (SseAdapter*)user; char buf[4096], slot[96];
    int como = sse_json_evento(run, ev, &a->pistas, buf, sizeof(buf), slot, sizeof(slot));
    if (como == 1) app_job_publicar(a->job, 0, buf);          // acumula: todo assinante novo recebe, em ordem
    else if (como == 2) app_job_publicar(a->job, slot, buf);  // substitui: so o ultimo de cada slot fica retido
}

// ---- Passo 1: upload + plano (POST /video/prepare) -------------------------

Element* hls_prepare_video(Message* message)
{
    if (!message || message->ContentLength <= 0)
    {
        message->Response = message_response_create_text(HTTP_STATUS_BAD_REQUEST, "Video body is empty.");
        return 0;
    }

    char folder_raw[128] = { 0 };
    char folder[FOLDER_MAX];
    read_header(message, "X-Hls-Folder", folder_raw, sizeof(folder_raw));
    sanitize_folder(folder_raw, folder, sizeof(folder));

    printf("[hls] prepare folder='%s' content_length=%llu\n", folder, (unsigned long long)message->ContentLength);

    // A sessao selecionada ja guarda um video (preparado ou nao): o upload vai para uma sessao
    // NOVA com a mesma configuracao. Antes ele sobrescrevia a fonte e apagava a saida do video
    // anterior -- escolher um segundo arquivo na mesma sessao destruia o primeiro.
    if (frag_session_exists(folder) && frag_session_has_media(folder))
    {
        char novo[80];
        if (frag_session_fork(folder, novo, sizeof(novo)))
        {
            printf("[hls] sessao '%s' ja tem um video: o upload vai para a sessao nova '%s'\n", folder, novo);
            strcpy_s(folder, sizeof(folder), novo);
        }
        else
        {
            message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Nao foi possivel criar a sessao para o novo video; o anterior foi preservado.");
            return 0;
        }
    }

    // Pasta pronta para a fonte nova: numa sessao o session.json fica e so sai o que foi
    // gerado; fora de uma sessao (uso legado com X-Hls-Folder) a pasta inteira e limpa.
    int pronta = frag_session_prepare_dir(folder);
    if (pronta == FRAG_DIR_SEM_RAIZ)
    {
        printf("[hls] falha ao criar a raiz das sessoes\n");
        message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Unable to create HLS base directory.");
        return 0;
    }
    if (pronta == FRAG_DIR_EM_USO)
    {
        printf("[hls] falha ao limpar a pasta '%s' (arquivo em uso?)\n", folder);
        message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR,
            "Unable to clear output folder (file in use).");
        return 0;
    }
    char source_path[900];
    if (pronta != FRAG_DIR_OK || !frag_session_source_path(folder, source_path, sizeof(source_path)))
    {
        printf("[hls] falha ao criar a pasta '%s'\n", folder);
        message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Unable to create output folder.");
        return 0;
    }
    if (!write_input(message, source_path))
    {
        char detail[640];
        sprintf_s(detail, sizeof(detail), "Unable to save uploaded video. %s", g_last_error);
        message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, detail);
        return 0;
    }

    // Plano: o que a fonte e (parse EMBUTIDO do MP4, sem ffprobe) e as pistas que serao geradas.
    FragPlan plan;
    if (!frag_plan(source_path, &plan))
    {
        message->Response = message_response_create_text(HTTP_STATUS_BAD_REQUEST,
            "Video invalido ou nao suportado (parse MP4 embutido).");
        return 0;
    }

    // Biblioteca: cada video na pasta do PROPRIO hash (metadados descritivos ou, sem eles, o
    // conteudo). A sessao criada pela tela ganha aqui o nome definitivo; se o mesmo video ja
    // foi preparado antes, ela se junta a pasta dele. Fora de sessao (pasta digitada, uso
    // legado), nada muda.
    Mp4Meta meta; memset(&meta, 0, sizeof(meta));
    int por_meta = 0;
    char arquivo[512] = { 0 };
    if (frag_session_exists(folder))
    {
        char vid[32];
        if (frag_video_id(source_path, vid, sizeof(vid), &por_meta, &meta))
        {
            int r = frag_session_adopt(folder, vid);
            if (r < 0)
            {
                message->Response = message_response_create_text(HTTP_STATUS_CONFLICT,
                    "Este video ja esta sendo preparado (outra sessao). Aguarde terminar ou cancele.");
                return 0;
            }
            if (r == 0)
            {
                message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Nao foi possivel registrar o video; a sessao anterior foi preservada.");
                return 0;
            }
            if (strcmp(folder, vid) != 0)
            {
                printf("[hls] sessao '%s' -> pasta do video '%s' (hash por %s)\n", folder, vid, por_meta ? "metadados" : "conteudo");
                strcpy_s(folder, sizeof(folder), vid);
            }
        }
        char nome_raw[512];
        read_header(message, "X-File-Name", nome_raw, sizeof(nome_raw));
        url_decode(nome_raw, arquivo, sizeof(arquivo));
        frag_session_set_media(folder, &meta, arquivo, por_meta, plan.Duration, plan.Width, plan.Height);
    }

    // Estatisticas do fluxo de origem para o painel (sem ffprobe).
    char v_fps[16]; sprintf_s(v_fps, sizeof(v_fps), "%.3f", plan.Fps);
    const char* v_pixfmt = "yuv420p";   // H.264/H.265 8-bit tipico (parse nao le pix_fmt)
    // Bitrate do video medido nas amostras (o teto da escada); sem ele, o total aproximado.
    int  v_bitrate = plan.VideoBitrate > 0 ? plan.VideoBitrate
                   : (plan.Duration > 0.0) ? (int)((double)message->ContentLength * 8.0 / plan.Duration) : 0;
    int  a_bitrate = plan.AudioBitrate;   // medido nas amostras de audio (decide a copia na escada de audio)

    // Retorna o plano de pistas (sem fragmentar ainda). A fragmentacao ocorre
    // no passo 2 via EventSource em /video/prepare-stream/<folder>.
    // "hidden": arquivo recortado sem recodificar -- a tela pergunta o que fazer com o trecho
    // escondido antes de fragmentar.
    char e_tit[800], e_aut[800], e_arq[1600];
    json_esc(meta.Titulo, e_tit, sizeof(e_tit)); json_esc(meta.Autor, e_aut, sizeof(e_aut)); json_esc(arquivo, e_arq, sizeof(e_arq));
    char json[6144];
    int offset = sprintf_s(json, sizeof(json),
        "{\"folder\":\"%s\",\"media\":{\"title\":\"%s\",\"author\":\"%s\",\"fileName\":\"%s\",\"hashFrom\":\"%s\"},"
        "\"duration\":%.3f,\"width\":%d,\"height\":%d,\"segmentDuration\":%d,"
        "\"hidden\":{\"seconds\":%.3f,\"frames\":%d,\"recorded\":%.3f},"
        "\"stream\":\"/api/video/prepare-stream/%s\",\"dashStream\":\"/api/video/prepare-dash/%s\","
        "\"source\":{\"vcodec\":\"%s\",\"pixfmt\":\"%s\",\"fps\":\"%s\",\"vbitrate\":%d,\"acodec\":\"%s\",\"achannels\":%d,\"asamplerate\":%d,\"abitrate\":%d},"
        "\"tracks\":[",
        folder, e_tit, e_aut, e_arq, por_meta ? "metadata" : "content",
        plan.Duration, plan.Width, plan.Height, plan.SegmentSeconds,
        plan.HiddenSeconds, plan.HiddenFrames, plan.Duration + plan.HiddenSeconds, folder, folder,
        plan.VideoCodec, v_pixfmt, v_fps, v_bitrate, plan.AudioCodec, plan.AudioChannels, plan.AudioSampleRate, a_bitrate);
    for (int i = 0; i < plan.TrackCount; i++)
    {
        offset += sprintf_s(json + offset, sizeof(json) - offset,
            "%s{\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d}",
            i ? "," : "", plan.Tracks[i].Name, plan.Tracks[i].Width, plan.Tracks[i].Height, plan.Tracks[i].Bandwidth);
    }
    sprintf_s(json + offset, sizeof(json) - offset, "]}");

    message->Response = message_response_create_content(
        HTTP_STATUS_OK, APPLICATION_JSON, json, (int)strlen(json));
    return 0;
}

// ---- Passo 2: processamento com progresso (job + assinatura) ---------------
//
// O trabalho roda num JOB (pista longa do servidor), um por tipo+pasta, que PUBLICA os
// eventos no topico de mesmo nome. A rota so inicia o job (se ainda nao roda) e ASSINA o
// topico: retorna na hora, e o fluxo SSE fica aberto no reator sem ocupar thread nenhuma.
// Recarregar a pagina no meio reassina: chega o estado atual (retido) e segue dali.
// Antes o job rodava DENTRO do handler, escrevendo no socket: a thread ficava presa os
// minutos da conversao, e quem se desconectava perdia o acompanhamento.
//
// O job so escolhe QUAL processamento pedir ao MediaGateway (frag_process) e adapta os eventos.

typedef struct
{
    char folder[FOLDER_MAX];
    char codec[32];      // convert
    int  is_av1;         // dash
}
VideoJob;

static VideoJob* video_job_novo(const char* folder)
{
    VideoJob* v = (VideoJob*)calloc(1, sizeof(VideoJob));
    if (!v) return 0;
    sprintf_s(v->folder, sizeof(v->folder), "%s", folder);
    return v;
}

// Um job por topico: se ja roda, app_job_iniciar libera 'v' e so a assinatura vale.
static void inicia_e_assina(Message* message, const char* topico, AppJobFn fn, VideoJob* v)
{
    if (!v) { message->Response = message_response_create_text(HTTP_STATUS_INTERNAL_ERROR, "Sem memoria."); return; }
    app_job_iniciar(app_request_server(message), topico, fn, v, free);
    app_assinar(message, topico);
}

// Le a pasta (penultimo segmento) e/ou o codec (ultimo segmento) da rota.
static void route_segment(Message* message, int from_end, char* out, size_t out_size)
{
    if (out_size > 0) out[0] = '\0';
    int idx = (int)message->Route.Count - 1 - from_end;
    if (idx < 0 || idx >= message->Route.Count) return;
    StringX* s = (StringX*)message->Route.Items[idx];
    int n = (int)(s->Length < (int)out_size - 1 ? s->Length : (int)out_size - 1);
    memcpy(out, s->Content, n);
    out[n] = '\0';
}

// ---- HLS (H.264 multi-resolucao) ------------------------------------------
// GET /api/video/prepare-stream/<folder>  (EventSource)

static void job_hls(AppJob* job, void* arg)
{
    VideoJob* v = (VideoJob*)arg;
    SseAdapter ad; memset(&ad, 0, sizeof(ad)); ad.job = job;
    frag_process_hls(v->folder, sse_feedback, &ad);
}

Element* hls_stream_video(Message* message)
{
    // A pasta chega como ultimo segmento da rota (query-string nao e suportada).
    char raw[128] = { 0 }, folder[FOLDER_MAX];
    route_segment(message, 0, raw, sizeof(raw));
    sanitize_folder(raw, folder, sizeof(folder));

    char topico[192];
    sprintf_s(topico, sizeof(topico), "hls/%s", folder);
    inicia_e_assina(message, topico, job_hls, video_job_novo(folder));
    return 0;
}

// ---- DASH + VP9/AV1 (streaming adaptativo, WebM) --------------------------
// GET /api/video/prepare-dash/<folder>[/<codec>]  (EventSource)
// Gera o manifesto + segmentos WebM ({VP9|AV1}). Reproduzido no front com dash.js.

static void job_dash(AppJob* job, void* arg)
{
    VideoJob* v = (VideoJob*)arg;
    SseAdapter ad; memset(&ad, 0, sizeof(ad)); ad.job = job;
    frag_process_dash(v->folder, v->is_av1, sse_feedback, &ad);
}

Element* dash_stream_video(Message* message)
{
    // rota: /api/video/prepare-dash/<folder>[/<codec>]  (codec = vp9 | av1; default vp9)
    char last[64] = { 0 }, prev[128] = { 0 };
    route_segment(message, 0, last, sizeof(last));
    route_segment(message, 1, prev, sizeof(prev));

    int  is_av1 = 0;
    char folder_raw[128] = { 0 };
    if (strcmp(last, "vp9") == 0 || strcmp(last, "av1") == 0)
    {
        is_av1 = (strcmp(last, "av1") == 0);
        sprintf_s(folder_raw, sizeof(folder_raw), "%s", prev);
    }
    else
    {
        sprintf_s(folder_raw, sizeof(folder_raw), "%s", last);
    }
    char folder[FOLDER_MAX];
    sanitize_folder(folder_raw, folder, sizeof(folder));

    VideoJob* v = video_job_novo(folder);
    if (v) v->is_av1 = is_av1;
    char topico[192];
    sprintf_s(topico, sizeof(topico), "dash/%s/%s", folder, is_av1 ? "av1" : "vp9");
    inicia_e_assina(message, topico, job_dash, v);
    return 0;
}

// ---- Conversao para ARQUIVO unico -----------------------------------------
// GET /api/video/convert/<folder>/<codec>   (EventSource)
// Transcodifica source.mp4 inteiro para um arquivo no codec escolhido.
// codec: h264/h265 -> output.mp4 ; vp9/av1 -> output-vp9.mp4 / output-av1.mp4 (o AAC original
// vai junto). Sem HLS/DASH (arquivo direto).

static void job_convert(AppJob* job, void* arg)
{
    VideoJob* v = (VideoJob*)arg;
    SseAdapter ad; memset(&ad, 0, sizeof(ad)); ad.job = job;
    frag_process_file(v->folder, v->codec, sse_feedback, &ad);
}

Element* convert_file(Message* message)
{
    char codec_raw[32] = { 0 };
    char folder_raw[128] = { 0 };
    char folder[FOLDER_MAX];
    route_segment(message, 0, codec_raw, sizeof(codec_raw));   // ultimo = codec
    route_segment(message, 1, folder_raw, sizeof(folder_raw)); // penultimo = folder
    sanitize_folder(folder_raw, folder, sizeof(folder));

    // Normaliza o codec (minusculas, apenas letras/numeros).
    char codec[32]; size_t ci = 0;
    for (size_t i = 0; codec_raw[i] && ci < sizeof(codec) - 1; i++)
    {
        char ch = codec_raw[i];
        if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) codec[ci++] = ch;
    }
    codec[ci] = '\0';

    VideoJob* v = video_job_novo(folder);
    if (v) sprintf_s(v->codec, sizeof(v->codec), "%s", codec);
    char topico[192];
    sprintf_s(topico, sizeof(topico), "convert/%s/%s", folder, codec);
    inicia_e_assina(message, topico, job_convert, v);
    return 0;
}
