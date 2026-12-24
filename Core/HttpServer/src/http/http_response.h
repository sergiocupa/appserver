//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  CAMADA 2 (HTTP): o UNICO lugar que escreve uma resposta HTTP.
//
//  Antes havia quatro: o message_assembler (respostas normais), a recusa do parser escrita a
//  mao no appclient, o 503 do limite de conexoes (outra string a mao) e o cabecalho de SSE
//  dentro do controller de video. Cada um com sua ideia de quais cabecalhos mandar. Agora
//  todos montam a partir de um HttpResponseHeader, e so aqui.
//
//  So FORMATA em buffer: nao sabe de socket nem de conexao. Nao imprime nada (o log de
//  requisicao e da camada de aplicacao).

#ifndef APPSERVER_HTTP_RESPONSE_H
#define APPSERVER_HTTP_RESPONSE_H

#include "../../include/appserver_types.h"

#ifdef __cplusplus
extern "C" {
#endif

    const char* http_status_text(HttpStatusCode st);
    const char* http_content_type_text(ContentTypeOption t);

    typedef struct
    {
        HttpStatusCode    Status;
        const char*       ServerName;    // "Server:"; 0 = nao manda
        ContentTypeOption Type;        // CONTENT_TYPE_NONE = sem Content-Type
        int64             Length;     // Content-Length; < 0 = sem (fluxo aberto, ex.: SSE)
        bool              CloseConnection;      // "Connection: close": a conexao acaba depois desta resposta
        HeaderAppender    Extra;       // cabecalhos a mais (CORS do preflight, upgrade de WebSocket)
        void*             ExtraArgs;
        bool              AcceptRanges; // "Accept-Ranges: bytes" (arquivo estatico: o cliente pode pedir faixas)
        int64             RangeStart, RangeEnd, RangeTotal;   // Content-Range: do 206 (ini-fim/total) e do 416 (*/total)
        const char*       TypeText;   // Content-Type literal, no lugar de Tipo (multipart/byteranges; boundary=...): sem Content-Range no topo
        const char*       ETag;        // "ETag:" do arquivo estatico (validador do cache e do If-Range); 0 = nao manda
        const char*       LastModified;   // "Last-Modified:" (data HTTP); 0 = nao manda
    }
    HttpResponseHeader;

    // Cabecalho com os padroes: sem tipo, Content-Length 0, conexao mantida.
    HttpResponseHeader http_response_header_init(HttpStatusCode st, const char* server_name);

    // Linha de status + cabecalhos + linha em branco.
    void http_response_header(ResourceBuffer* out, const HttpResponseHeader* c);

    // Resposta completa com corpo em memoria. c->Tamanho e ajustado para n.
    // with_body = false (HEAD): mesmos cabecalhos, inclusive o Content-Length, sem os bytes.
    void http_response_build(ResourceBuffer* out, HttpResponseHeader c, const byte* body, int64 n, bool with_body);

    // Recusa sem corpo que encerra a conexao (parser recusou, limite de conexoes). Escreve em
    // buffer fixo -- e usada quando nao ha memoria a desperdicar -- e devolve o tamanho.
    int  http_response_refusal(char* out, int cap, HttpStatusCode st);

    // Cabecalho de um fluxo SSE (text/event-stream, sem Content-Length, sem cache).
    void http_response_sse(ResourceBuffer* out, const char* server_name);

#ifdef __cplusplus
}
#endif

#endif  // APPSERVER_HTTP_RESPONSE_H
