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


// fopen/snprintf padrao C: o SDL do MSVC os trata como erro (C4996); o codigo e portavel.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "http_parser.h"
#include "../utils/xpb_compat.h"
#include "../../include/appserver.h"   // app_body_* (API publica implementada aqui)
#include "../utils/net_compat.h"   // getpid/_getpid via process.h / unistd.h
#include "atomics.h"
#include "../utils/app_disk.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#ifdef _WIN32
  #include <windows.h>
  #define http_getpid() ((int)GetCurrentProcessId())
#else
  #define http_getpid() ((int)getpid())
#endif



const char* message_command_titule(MessageCommand cmd)
{
	switch (cmd)
	{
	case CMD_NONE:           return "<None>";
	case CMD_GET:            return "GET";
	case CMD_OPTIONS:        return "OPTIONS";
	case CMD_POST:           return "POST";
	case CMD_ACTION:         return "ACTION";
	case CMD_CALLBACK:       return "CALLBACK";
	case CMD_ACKNOWLEDGMENT: return "ACKNOWLEDGMENT";
	case CMD_HEAD:           return "HEAD";
	case CMD_PUT:            return "PUT";
	case CMD_DELETE:         return "DELETE";
	case CMD_PATCH:          return "PATCH";
	}
	// Sem isto o valor de retorno era lixo de registrador para qualquer cmd fora da lista --
	// a mesma classe de defeito do string_equals_c, que derrubou os arquivos estaticos.
	// Quem chama faz printf("%s") com o resultado: lixo aqui e ponteiro invalido la.
	return "<unknown>";
}
const MessageCommand message_command_enum(StringX* cmd)
{
	if (string_equals_c(cmd, "ACTION"))
	{
		return CMD_ACTION;
	}
	else if(string_equals_c(cmd, "CALLBACK"))
	{
		return CMD_CALLBACK;
	}
	else if (string_equals_c(cmd, "ACKNOWLEDGMENT"))
	{
		return CMD_ACKNOWLEDGMENT;
	}
	else if (string_equals_c(cmd, "GET"))
	{
		return CMD_GET;
	}
	else if (string_equals_c(cmd, "POST"))
	{
		return CMD_POST;
	}
	else if (string_equals_c(cmd, "OPTIONS"))
	{
		return CMD_OPTIONS;
	}
	else if (string_equals_c(cmd, "HEAD"))   return CMD_HEAD;
	else if (string_equals_c(cmd, "PUT"))    return CMD_PUT;
	else if (string_equals_c(cmd, "DELETE")) return CMD_DELETE;
	else if (string_equals_c(cmd, "PATCH"))  return CMD_PATCH;
	return CMD_NONE;
}




static int http_token_char(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || strchr("!#$%&'*+-.^_\x60|~", c) != 0;
}

static unsigned char ascii_lower(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static bool ascii_equal(const char* a, uint64 n, const char* b)
{
    if (!a || n != (uint64)strlen(b)) return false;
    for (uint64 i = 0; i < n; i++)
        if (ascii_lower((unsigned char)a[i]) != ascii_lower((unsigned char)b[i])) return false;
    return true;
}

static bool header_is(const MessageField* f, const char* name)
{
    return ascii_equal(f->Name.Content, f->Name.Length, name);
}

static bool header_has_token(const StringX* value, const char* token)
{
    if (!value->Content) return false;
    uint64 start = 0;
    for (uint64 i = 0; i <= value->Length; i++)
    {
        if (i != value->Length && value->Content[i] != ',') continue;
        uint64 a = start, b = i;
        while (a < b && (value->Content[a] == ' ' || value->Content[a] == '\t')) a++;
        while (b > a && (value->Content[b - 1] == ' ' || value->Content[b - 1] == '\t')) b--;
        if (ascii_equal(value->Content + a, b - a, token)) return true;
        start = i + 1;
    }
    return false;
}

int message_parser_field(byte* data, int length, MessageFieldList* fields, int* position)
{
    int p = *position;
    while (p < length)
    {
        int end = string_index_of(data, length, "\r\n", 2, p);
        if (end < p) return 0;
        if (end == p) { *position = end + 2; return 1; }
        int colon = p;
        while (colon < end && data[colon] != ':') colon++;
        if (colon == p || colon == end) return -1;
        for (int i = p; i < colon; i++) if (!data[i] || !http_token_char(data[i])) return -1;
        for (int i = colon + 1; i < end; i++)
            if ((data[i] < 0x20 && data[i] != '\t') || data[i] == 0x7f) return -1;

        MessageField* field = message_field_create(true);
        if (!field) return -2;
        string_sub(data, length, p, colon - p, false, &field->Name);
        int vb = colon + 1, ve = end;
        while (vb < ve && (data[vb] == ' ' || data[vb] == '\t')) vb++;
        while (ve > vb && (data[ve - 1] == ' ' || data[ve - 1] == '\t')) ve--;
        string_sub(data, length, vb, ve - vb, false, &field->Raw);
        message_field_param_add(data, colon + 1, end, true, false, &field->Param);
        message_field_list_add(fields, field);
        p = end + 2;
    }
    *position = p;
    return 0;
}


// Decodifica [ini, fim) de 'src' (percent-encoding e '+') para dentro de 'dst'.
static void query_decode_into(const char* src, int start_pos, int end_pos, StringX* dst)
{
	int n = 0;
	char* d = string_http_url_decode_s(src + start_pos, (size_t)(end_pos > start_pos ? end_pos - start_pos : 0), &n);
	dst->Content = d;
	dst->Length  = (uint64)(n > 0 ? n : 0);
	dst->Max     = dst->Length + 1;   // + 1: vazio tambem tem buffer, e precisa ser liberado
	dst->Active  = true;
}

// A query e separada ANTES dos segmentos do caminho: '/' e '?' pertencem ao valor.
static void message_parser_query(const char* c, int total, Message* message)
{
    MessageFieldParam** tail = &message->Param;
    for (int i = 0; i < total; )
    {
        int end = i;
        while (end < total && c[end] != '&') end++;
        if (end > i)
        {
            int eq = i;
            while (eq < end && c[eq] != '=') eq++;
            MessageFieldParam* p = (MessageFieldParam*)memop_calloc_raw(1, sizeof(MessageFieldParam));
            if (!p) return;
            query_decode_into(c, i, eq, &p->Name);
            if (eq < end) query_decode_into(c, eq + 1, end, &p->Value);
            p->IsEndParam = end == total;
            *tail = p;
            tail = &p->Next;
        }
        i = end + 1;
    }
}

MessageProtocol message_parser_start_line(byte* data, int length, int* position, Message* message)
{
    int p = *position;
    int end = string_index_of(data, length, "\r\n", 2, p);
    if (end <= p) return PROTOCOL_NONE;
    int sign_length = (int)strlen(AOTP_HEADER_SIGN);
    if (end - p == sign_length && !memcmp(data + p, AOTP_HEADER_SIGN, (size_t)sign_length))
    {
        *position = end + 2;
        message->Protocol = AOTP;
        return AOTP;
    }

    int method_end = p;
    while (method_end < end && data[method_end] != ' ')
    {
        if (!data[method_end] || !http_token_char(data[method_end])) return PROTOCOL_NONE;
        method_end++;
    }
    if (method_end == p || method_end == end) return PROTOCOL_NONE;
    int target = method_end + 1, target_end = target;
    while (target_end < end && data[target_end] != ' ')
    {
        if (data[target_end] <= 0x20 || data[target_end] == 0x7f) return PROTOCOL_NONE;
        target_end++;
    }
    if (target_end == target || target_end == end) return PROTOCOL_NONE;
    int version = target_end + 1;
    if (end - version != 8 || memcmp(data + version, "HTTP/", 5) ||
        data[version + 5] < '0' || data[version + 5] > '9' || data[version + 6] != '.' ||
        data[version + 7] < '0' || data[version + 7] > '9') return PROTOCOL_NONE;
    if (data[target] != '/' && !(target_end - target == 1 && data[target] == '*')) return PROTOCOL_NONE;

    StringX method; memset(&method, 0, sizeof(method));
    method.Content = (char*)data + p; method.Length = (uint64)(method_end - p);
    message->Cmd = message_command_enum(&method);
    int query = target;
    while (query < target_end && data[query] != '?') query++;
    string_split_param((char*)data + target, query - target, "/", 1, true, &message->Route);
    if (query < target_end) message_parser_query((char*)data + query + 1, target_end - query - 1, message);
    string_append_sub(&message->Version, (char*)data + version, 8, 0, 8);
    *position = end + 2;
    message->Protocol = HTTP;
    return HTTP;
}


// Os campos de WebSocket do Message sao PONTEIROS. O codigo antigo passava o endereco do
// ponteiro para string_init_copy, que escrevia uma StringX inteira (32 bytes) em cima dele e
// dos campos vizinhos. Aqui a string e alocada de verdade; message_release a libera.
static void message_set_string(StringX** field, char* data, int length)
{
    if (*field) { string_release_data(*field); memop_free_raw(*field); }
    *field = (StringX*)memop_calloc_raw(1, sizeof(StringX));
    if (*field) string_init_copy(*field, data, length);
}

static int64 parse_content_length(const StringX* value)
{
    // Raw ja removeu apenas OWS nas pontas. Nenhum outro caractere e permitido.
    if (!value || !value->Content || !value->Length) return -1;
    int64 n = 0;
    for (uint64 i = 0; i < value->Length; i++)
    {
        unsigned char ch = (unsigned char)value->Content[i];
        if (ch < '0' || ch > '9' || n > (INT64_MAX - (ch - '0')) / 10) return -1;
        n = n * 10 + (ch - '0');
    }
    return n;
}

static ContentTypeOption parse_content_type(const StringX* value)
{
    static const struct { const char* Name; ContentTypeOption Type; } types[] = {
        { "text/html", TEXT_HTML }, { "text/css", TEXT_CSS },
        { "text/javascript", TEXT_JAVASCRIPT }, { "text/plain", TEXT_PLAIN },
        { "application/javascript", APPLICATION_JAVASCRIPT }, { "application/json", APPLICATION_JSON },
        { "application/xml", APPLICATION_XML }, { "application/pdf", APPLICATION_PDF },
        { "application/gzip", APPLICATION_GZIP }, { "application/zip", APPLICATION_ZIP },
        { "application/octet-stream", APPLICATION_OCTET_STREAM }, { "image/jpeg", IMAGE_JPEG },
        { "image/png", IMAGE_PNG }, { "image/gif", IMAGE_GIF }, { "image/svg+xml", IMAGE_SVG },
        { "audio/mpeg", AUDIO_MPEG }, { "audio/ogg", AUDIO_OGG }, { "video/mp4", VIDEO_MP4 },
        { "video/webm", VIDEO_WEBM }, { "multipart/form-data", MULTIPART_FORMDATA }
    };
    uint64 n = 0;
    while (n < value->Length && value->Content[n] != ';') n++;
    while (n > 0 && (value->Content[n - 1] == ' ' || value->Content[n - 1] == '\t')) n--;
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
        if (ascii_equal(value->Content, n, types[i].Name)) return types[i].Type;
    return CONTENT_TYPE_NONE;
}

void message_get_standard_header(Message* message)
{
    bool has_length = false;
    for (int i = 0; i < message->Fields.Count; i++)
    {
        MessageField* f = message->Fields.Items[i];
        StringX* value = &f->Raw;
        if (header_is(f, "Content-Length"))
        {
            int64 n = parse_content_length(value);
            // Duplicatas so sao inequivocas quando todas tem o mesmo comprimento valido.
            if (n < 0 || (has_length && message->ContentLength != n)) message->ContentLength = -1;
            else if (!has_length) message->ContentLength = n;
            has_length = true;
        }
        else if (header_is(f, "Content-Type")) message->ContentType = parse_content_type(value);
        else if (header_is(f, "Host")) string_init_copy(&message->Host, value->Content, (int)value->Length);
        else if (header_is(f, "User-Agent")) string_init_copy(&message->UserAgent, value->Content, (int)value->Length);
        else if (header_is(f, "Connection"))
        {
            if (header_has_token(value, "close")) message->ConnectionOption = CONNECTION_CLOSE;
            else if (header_has_token(value, "keep-alive") && message->ConnectionOption != CONNECTION_CLOSE)
                message->ConnectionOption = CONNECTION_KEEP_ALIVE;
        }
        else if (header_is(f, "Sec-WebSocket-Key"))
            message_set_string(&message->SecWebsocketKey, value->Content, (int)value->Length);
        else if (header_is(f, "Sec-WebSocket-Accept"))
            message_set_string(&message->SecWebsocketAccept, value->Content, (int)value->Length);
        else if (header_is(f, "Upgrade")) message_set_string(&message->Upgrade, value->Content, (int)value->Length);
        else if (message->Protocol == AOTP && header_is(f, "Cmd")) message->Cmd = message_command_enum(value);
    }
}

static HttpStatusCode validate_request_headers(const Message* message)
{
    bool transfer_encoding = false, content_length = false;
    for (int i = 0; i < message->Fields.Count; i++)
    {
        MessageField* f = message->Fields.Items[i];
        if (header_is(f, "Transfer-Encoding")) transfer_encoding = true;
        if (header_is(f, "Content-Length")) content_length = true;
    }
    // Nunca executar o handler com um corpo cuja delimitacao nao foi interpretada.
    if (transfer_encoding && content_length) return HTTP_STATUS_BAD_REQUEST;
    if (transfer_encoding) return HTTP_STATUS_NOT_IMPLEMENTED;
    if (message->ContentLength < 0) return HTTP_STATUS_BAD_REQUEST;
    if (message->Protocol == HTTP)
    {
        if (message->Version.Length != 8 ||
            (memcmp(message->Version.Content, "HTTP/1.0", 8) && memcmp(message->Version.Content, "HTTP/1.1", 8)))
            return HTTP_STATUS_VERSION_NOT_SUPPORTED;
        switch (message->Cmd)
        {
        case CMD_GET: case CMD_POST: case CMD_OPTIONS: case CMD_HEAD:
        case CMD_PUT: case CMD_DELETE: case CMD_PATCH: break;
        default: return HTTP_STATUS_NOT_IMPLEMENTED;
        }
    }
    return HTTP_STATUS_NONE;
}


// =========================================================================================
//  Parser incremental
// =========================================================================================

struct HttpParser
{
	HttpParserLimits Limits;
	char              TempDir[1024];
	HttpOnMessage    OnMessage;
	HttpOnError        OnError;
	void*             Ctx;
	StringX*          Buffer;      // cabecalhos (e o que vier atras deles) ainda nao consumidos
	Message*          Partial;     // requisicao com o corpo chegando
	FILE*             BodyFile;     // corpo de Partial indo para disco (acima de BodyToDiskBytes)
	int64             Received;    // bytes do corpo de Partial ja recebidos
	bool              Error;
};

HttpParserLimits http_parser_limits(const AppServerConfig* cfg)
{
	HttpParserLimits l;
	l.MaxHeaderBytes  = cfg ? cfg->MaxHeaderBytes  : 64 * 1024;
	l.MaxBodyBytes    = cfg ? cfg->MaxBodyBytes    : (int64)1024 * 1024 * 1024;
	l.BodyToDiskBytes = cfg ? cfg->BodyToDiskBytes : (int64)8 * 1024 * 1024;
	l.TempDir         = cfg ? cfg->TempDir : 0;
	return l;
}

HttpParser* http_parser_create(const HttpParserLimits* limits, HttpOnMessage on_message, HttpOnError on_error, void* ctx)
{
	HttpParser* p = (HttpParser*)memop_calloc_raw(1, sizeof(HttpParser));
	if (!p) return 0;
	p->Limits = *limits;
	snprintf(p->TempDir, sizeof(p->TempDir), "%s", (limits->TempDir && limits->TempDir[0]) ? limits->TempDir : ".");
	p->Limits.TempDir = p->TempDir;
	p->OnMessage  = on_message;
	p->OnError      = on_error;
	p->Ctx         = ctx;
	p->Buffer      = string_new();
	return p;
}

// Solta a requisicao pela metade; o temporario dela (se houver) e apagado por message_release.
static void discard_partial(HttpParser* p)
{
	if (p->BodyFile) { fclose(p->BodyFile); p->BodyFile = 0; }
	if (p->Partial) { message_release(p->Partial); p->Partial = 0; }
	p->Received = 0;
}

void http_parser_destroy(HttpParser* p)
{
	if (!p) return;
	discard_partial(p);
	// A StringX do buffer veio de string_new (struct no pool): liberar o conteudo E a struct.
	if (p->Buffer) { string_release(p->Buffer); memop_free_raw(p->Buffer); }
	memop_free_raw(p);
}

bool http_parser_busy(const HttpParser* p)
{
	return p && (p->Partial != 0 || (p->Buffer && p->Buffer->Length > 0));
}

const char* http_parser_partial_file(const HttpParser* p)
{
	return (p && p->Partial && p->BodyFile) ? app_body_file(p->Partial) : 0;
}

static void fail(HttpParser* p, HttpStatusCode st)
{
	if (p->Error) return;
	p->Error = true;
	discard_partial(p);
	p->Buffer->Length = 0;
	if (p->Buffer->Content) p->Buffer->Content[0] = 0;
	if (p->OnError) p->OnError(p->Ctx, st);
}

// Nome unico do temporario: pid + sequencia do processo. Dois servidores no mesmo TempDir
// (ou duas execucoes seguidas) nao colidem.
static xatomic_int g_seq_temp;

static bool open_temporary(HttpParser* p, Message* msg)
{
	char cam[1200];
	int seq = atomic_add_inline(&g_seq_temp, 1) + 1;
	snprintf(cam, sizeof(cam), "%s/appsrv_%d_%d.body", p->TempDir, http_getpid(), seq);
	p->BodyFile = fopen(cam, "wb");
	if (!p->BodyFile) return false;
	// Buffer grande: recv entrega pedacos de poucos KB; gravar cada um direto no disco custa
	// uma chamada ao sistema por pedaco.
	setvbuf(p->BodyFile, 0, _IOFBF, 256 * 1024);
	string_init(&msg->ContentFile);
	string_appends(&msg->ContentFile, cam, (int)strlen(cam), 0, (int)strlen(cam));
	return true;
}

// Corpo em memoria: o tamanho e conhecido (Content-Length), entao o buffer nasce do tamanho
// final e os pedacos sao copiados direto. Crescer aos poucos (dobrando) realocava e recopiava o
// corpo a cada dobra, e cada realocacao grande ia ao sistema (VirtualAlloc/VirtualFree):
// medido, ~40% da CPU de um POST de 1 MB.
static bool body_reserve(StringX* s, int64 cl)
{
	if (s->Content && s->Max >= (uint64)cl) return true;
	char* c = (char*)memop_realloc_raw(s->Content, (size_t)cl + 1);
	if (!c) return false;
	if (!s->Content) { s->Length = 0; c[0] = 0; }
	s->Content = c;
	s->Max     = (uint64)cl;
	s->Active  = true;
	return true;
}

static bool body_append(HttpParser* p, const byte* d, int n)
{
	if (n <= 0) return true;
	if (p->BodyFile)
	{
		if (fwrite(d, 1, (size_t)n, p->BodyFile) != (size_t)n) return false;
	}
	else
	{
		StringX* s = &p->Partial->Content;
		if (s->Length + (uint64)n <= s->Max)
		{
			memcpy(s->Content + s->Length, d, (size_t)n);
			s->Length += (uint64)n;
			s->Content[s->Length] = 0;
		}
		else string_append_sub(s, (const char*)d, n, 0, n);   // nao acontece: o parser nao passa do Content-Length
	}
	p->Received += n;
	return true;
}

static bool body_complete(HttpParser* p)
{
	Message* msg = p->Partial;
	if (p->BodyFile)
	{
		// fclose descarrega o buffer: disco cheio aparece AQUI, nao no fwrite
		int ok = fclose(p->BodyFile) == 0;
		p->BodyFile = 0;
		if (!ok) return false;
	}
	p->Partial = 0;
	p->Received = 0;
	msg->IsMatch = true;
	p->OnMessage(p->Ctx, msg);
	return true;
}

// Consome do inicio de (d, n) o que falta do corpo em andamento. Devolve quantos usou, ou -1.
static int consume_body(HttpParser* p, const byte* d, int n)
{
	int64 remaining = p->Partial->ContentLength - p->Received;
	int use_len = (int64)n < remaining ? n : (int)remaining;
	if (!body_append(p, d, use_len)) { fail(p, HTTP_STATUS_INTERNAL_ERROR); return -1; }
	if (p->Received >= p->Partial->ContentLength && !body_complete(p)) { fail(p, HTTP_STATUS_INTERNAL_ERROR); return -1; }
	return use_len;
}

// Junta os bytes recebidos e entrega cada requisicao COMPLETA.
//
// Nada e analisado ate o "\r\n\r\n" estar no buffer, e tudo sai do buffer. O corpo em
// andamento NAO passa pelo buffer: vai direto do pedaco recebido para a mensagem (ou disco).
bool http_parser_feed(HttpParser* p, const byte* data, int n)
{
	if (p->Error) return false;

	/* 1) corpo em andamento: direto do pedaco recebido, sem copiar para o buffer */
	if (p->Partial && p->Buffer->Length == 0)
	{
		int use_len = consume_body(p, data, n);
		if (use_len < 0) return false;
		data += use_len; n -= use_len;
		if (n == 0) return true;
	}

	/* 2) acumula */
	if (n > 0) string_append_sub(p->Buffer, (const char*)data, n, 0, n);

	/* 3) entrega toda requisicao que ja esteja inteira no buffer */
	for (;;)
	{
		StringX* buf = p->Buffer;

		if (p->Partial)   /* corpo que comecou a chegar junto com os cabecalhos */
		{
			int use_len = consume_body(p, (const byte*)buf->Content, (int)buf->Length);
			if (use_len < 0) return false;
			string_resize_forward(buf, use_len);
			if (p->Partial) break;   /* corpo ainda incompleto: o resto vem no proximo recv */
			continue;
		}

		if (buf->Length == 0) break;

		int end_pos = string_index_of(buf->Content, (int)buf->Length, "\r\n\r\n", 4, 0);
		if (end_pos < 0)
		{
			if ((int64)buf->Length > p->Limits.MaxHeaderBytes) { fail(p, HTTP_STATUS_HEADERS_TOO_LARGE); return false; }
			break;   /* cabecalho ainda incompleto: espera o proximo recv */
		}
		int hlen = end_pos + 4;
		if ((int64)hlen > p->Limits.MaxHeaderBytes) { fail(p, HTTP_STATUS_HEADERS_TOO_LARGE); return false; }

		Message* msg = message_create();
		if (!msg) { fail(p, HTTP_STATUS_INTERNAL_ERROR); return false; }
		int pos = 0;
		MessageProtocol protocol = message_parser_start_line((byte*)buf->Content, hlen, &pos, msg);
		int fields = protocol != PROTOCOL_NONE
		           ? message_parser_field((byte*)buf->Content, hlen, &msg->Fields, &pos) : -1;
		if (protocol == PROTOCOL_NONE || fields <= 0)
		{
			message_release(msg);
			fail(p, fields == -2 ? HTTP_STATUS_INTERNAL_ERROR : HTTP_STATUS_BAD_REQUEST);
			return false;
		}
		message_get_standard_header(msg);
		HttpStatusCode invalid = validate_request_headers(msg);
		if (invalid != HTTP_STATUS_NONE)
		{
			message_release(msg);
			fail(p, invalid);
			return false;
		}
		string_resize_forward(buf, hlen);   /* consome o bloco de cabecalhos */

		int64 cl = msg->ContentLength;
		if (cl > p->Limits.MaxBodyBytes)
		{
			message_release(msg);
			fail(p, HTTP_STATUS_PAYLOAD_TOO_LARGE);
			return false;
		}

		if (cl > 0)
		{
			p->Partial  = msg;
			p->Received = 0;
			if (cl > p->Limits.BodyToDiskBytes)
			{
				// refused before a byte is written: a body that would fill the disk stops the
				// library, the recordings and the log together
				int64 free_bytes = -1;
				if (app_disk_space(p->TempDir, &free_bytes, 0) && free_bytes >= 0 && cl + APP_DISK_BODY_MARGIN > free_bytes)
				{ fail(p, HTTP_STATUS_INSUFFICIENT_STORAGE); return false; }
				if (!open_temporary(p, msg)) { fail(p, HTTP_STATUS_INTERNAL_ERROR); return false; }
			}
			else
			{
				if (!body_reserve(&msg->Content, cl)) { fail(p, HTTP_STATUS_INTERNAL_ERROR); return false; }
			}
			continue;   /* o laco consome do buffer o que ja chegou do corpo */
		}

		msg->IsMatch = true;
		p->OnMessage(p->Ctx, msg);
	}
	return !p->Error;
}


// =========================================================================================
//  Corpo da requisicao para a aplicacao (appserver.h)
// =========================================================================================

const char* app_body_file(Message* m)
{
	return (m && m->ContentFile.Content && m->ContentFile.Length > 0) ? m->ContentFile.Content : 0;
}

static bool copy_file(const char* from, const char* to)
{
	FILE* a = fopen(from, "rb");
	if (!a) return false;
	FILE* b = fopen(to, "wb");
	if (!b) { fclose(a); return false; }
	char* buf = (char*)malloc(256 * 1024);
	bool ok = buf != 0;
	size_t n;
	while (ok && (n = fread(buf, 1, 256 * 1024, a)) > 0) ok = fwrite(buf, 1, n, b) == n;
	free(buf);
	fclose(a);
	if (fclose(b) != 0) ok = false;
	if (!ok) remove(to);
	return ok;
}

bool app_body_save(Message* m, const char* destination)
{
	if (!m || !destination) return false;
	const char* tmp = app_body_file(m);
	if (tmp)
	{
		// Mover e barato (mesmo volume: so renomeia). Em outro volume o SO copia.
		bool ok;
#ifdef _WIN32
		ok = MoveFileExA(tmp, destination, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED) != 0;
#else
		remove(destination);
		ok = rename(tmp, destination) == 0;
		if (!ok && errno == EXDEV && copy_file(tmp, destination)) { remove(tmp); ok = true; }
#endif
		if (ok) { m->ContentFile.Length = 0; m->ContentFile.Content[0] = 0; }   // nao e mais nosso
		return ok;
	}
	FILE* f = fopen(destination, "wb");
	if (!f) return false;
	size_t n = (m->Content.Content && m->Content.Length > 0) ? (size_t)m->Content.Length : 0;
	bool ok = n == 0 || fwrite(m->Content.Content, 1, n, f) == n;
	if (fclose(f) != 0) ok = false;
	if (!ok) remove(destination);
	return ok;
}
