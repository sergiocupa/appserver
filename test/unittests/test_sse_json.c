//  Texto dos eventos para a pagina (RELEASE.html, item 2.1.6).
//
//  O processamento avisa a pagina por eventos SSE em JSON, montados em
//  test/appservertester/sse_json.c. Mensagem de erro com aspas ou barra invertida (um caminho
//  do Windows, por exemplo) nao pode quebrar o JSON -- a pagina perde o evento e fica esperando
//  para sempre --, e texto maior que o buffer nao pode derrubar o processo: o sprintf_s nao
//  trunca, ele aborta.

#include "testes.h"
#include "sse_json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- validador minimo de JSON --------------------------------------------------------------

static const char* espaco(const char* p) { while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++; return p; }
static const char* valor(const char* p, int prof);

static const char* texto(const char* p)
{
    if (*p != '"') return 0;
    for (p++; *p; p++)
    {
        unsigned char c = (unsigned char)*p;
        if (c == '"') return p + 1;
        if (c < 0x20) return 0;                      // controle cru dentro da string: invalido
        if (c == '\\')
        {
            p++;
            if (*p == 'u') { int i; for (i = 1; i <= 4; i++) if (!strchr("0123456789abcdefABCDEF", p[i]) || !p[i]) return 0; p += 4; }
            else if (!*p || !strchr("\"\\/bfnrt", *p)) return 0;
        }
    }
    return 0;
}

static const char* numero(const char* p)
{
    const char* q = p;
    if (*q == '-') q++;
    if (*q < '0' || *q > '9') return 0;
    while ((*q >= '0' && *q <= '9') || *q == '.' || *q == 'e' || *q == 'E' || *q == '+' || *q == '-') q++;
    return q;
}

static const char* valor(const char* p, int prof)
{
    p = espaco(p);
    if (prof > 32) return 0;
    if (*p == '"') return texto(p);
    if (*p == '{' || *p == '[')
    {
        char fim = *p == '{' ? '}' : ']'; int obj = *p == '{';
        p = espaco(p + 1);
        if (*p == fim) return p + 1;
        for (;;)
        {
            if (obj) { p = texto(espaco(p)); if (!p) return 0; p = espaco(p); if (*p != ':') return 0; p++; }
            p = valor(p, prof + 1); if (!p) return 0;
            p = espaco(p);
            if (*p == ',') { p++; continue; }
            if (*p == fim) return p + 1;
            return 0;
        }
    }
    if (!strncmp(p, "true", 4)) return p + 4;
    if (!strncmp(p, "false", 5)) return p + 5;
    if (!strncmp(p, "null", 4)) return p + 4;
    return numero(p);
}

static int json_valido(const char* s) { const char* p = valor(s, 0); return p && *espaco(p) == 0; }

// Valor do campo "chave" (string), desfeito o escape, em out. 1 = achou.
static int campo(const char* json, const char* chave, char* out, size_t cap)
{
    char padrao[64]; const char* p; size_t o = 0;
    snprintf(padrao, sizeof(padrao), "\"%s\":\"", chave);
    p = strstr(json, padrao);
    if (!p) return 0;
    for (p += strlen(padrao); *p && *p != '"' && o + 1 < cap; p++)
    {
        if (*p != '\\') { out[o++] = *p; continue; }
        p++;
        switch (*p)
        {
            case 'n': out[o++] = '\n'; break;
            case 't': out[o++] = '\t'; break;
            case 'r': out[o++] = '\r'; break;
            case 'b': out[o++] = '\b'; break;
            case 'f': out[o++] = '\f'; break;
            case 'u': { char h[5] = { p[1], p[2], p[3], p[4], 0 }; out[o++] = (char)strtol(h, 0, 16); p += 4; } break;
            default:  out[o++] = *p; break;
        }
    }
    out[o] = 0;
    return 1;
}

// ---- eventos ---------------------------------------------------------------------------------

static void run_hls(FragRun* run)
{
    memset(run, 0, sizeof(*run));
    run->SessionId = "sessao1"; run->Output = FRAG_OUT_HLS; run->Codec = ""; run->Ext = "";
    run->Duration = 6.0; run->SegmentMs = 5000; run->Elapsed = 1.5;
    run->Url = "/hls/sessao1/master.m3u8"; run->DashUrl = "/hls/sessao1/master.mpd";
}

static int monta(const FragRun* run, int tipo, const char* nome, const char* msg, SseTracks* pistas, char* out, size_t cap)
{
    GwEvent e; char slot[96];
    memset(&e, 0, sizeof(e)); e.Kind = tipo; e.Name = nome; e.Message = msg; e.Width = 640; e.Height = 360; e.Bandwidth = 800000; e.Progress = 0.5;
    return sse_json_evento(run, &e, pistas, out, cap, slot, sizeof(slot));
}

// ---- SseJson.TextoComAspasEControles ---------------------------------------------------------
void teste_sse_json_texto_com_aspas_e_controles(TestResult* r)
{
    static const char* MSG = "nao gravou o corpo em 'E:\\uploads\\\"meu\" video.mp4'\n\tlinha 2\x01 fim";
    static const char* NOME = "pista \"A\"";
    FragRun run; SseTracks pistas; char out[4096], volta[512]; int tipos[3] = { GW_EV_ERROR, GW_EV_CANCELLED, GW_EV_TRACK_START }, i;
    const char* nomes[3] = { "erro", "cancelado", "inicio de pista" };

    t_start(r);
    run_hls(&run); memset(&pistas, 0, sizeof(pistas));
    for (i = 0; i < 3; i++)
    {
        int como = monta(&run, tipos[i], "180p", MSG, &pistas, out, sizeof(out));
        T_ASSERT(r, como == 1, "o evento de %s nao foi montado", nomes[i]);
        T_ASSERT(r, json_valido(out), "o evento de %s com aspas, barra invertida e controles virou JSON invalido: %s", nomes[i], out);
        T_ASSERT(r, campo(out, tipos[i] == GW_EV_TRACK_START ? "encoder" : "message", volta, sizeof(volta)) && strcmp(volta, MSG) == 0,
                 "o texto do evento de %s nao volta igual depois do escape: \"%s\"", nomes[i], volta);
    }
    // nome de pista com aspas: no fim da pista e na lista do "done"
    T_ASSERT(r, monta(&run, GW_EV_TRACK_DONE, NOME, 0, &pistas, out, sizeof(out)) == 1 && json_valido(out), "fim de pista com aspas no nome virou JSON invalido: %s", out);
    T_ASSERT(r, monta(&run, GW_EV_DONE, 0, 0, &pistas, out, sizeof(out)) == 1 && json_valido(out), "o evento de fim com a lista de pistas virou JSON invalido: %s", out);
    T_ASSERT(r, monta(&run, GW_EV_PROGRESS, NOME, 0, &pistas, out, sizeof(out)) == 2 && json_valido(out), "progresso com aspas no nome virou JSON invalido: %s", out);
}

// ---- SseJson.TextoLongoNaoDerruba -------------------------------------------------------------
// Mensagem maior que o buffer: sai cortada, mas JSON valido, e o processo segue.
void teste_sse_json_texto_longo_nao_derruba(TestResult* r)
{
    FragRun run; SseTracks pistas; char out[4096]; char* longa; int i, como;

    t_start(r);
    longa = (char*)malloc(20001);
    T_ASSERT(r, longa != 0, "sem memoria");
    for (i = 0; i < 20000; i++) longa[i] = (i % 97 == 0) ? '"' : (char)('a' + i % 26);
    longa[20000] = 0;
    run_hls(&run); memset(&pistas, 0, sizeof(pistas));
    como = monta(&run, GW_EV_ERROR, 0, longa, &pistas, out, sizeof(out));
    free(longa);
    T_ASSERT(r, como == 1, "o evento de erro nao foi montado");
    T_ASSERT(r, strlen(out) < sizeof(out), "o texto passou do buffer");
    T_ASSERT(r, json_valido(out), "a mensagem longa, cortada, virou JSON invalido (fim: ...%s)", out + (strlen(out) > 80 ? strlen(out) - 80 : 0));
    // e muitas pistas: a lista do "done" corta sem estourar
    for (i = 0; i < 64; i++) monta(&run, GW_EV_TRACK_DONE, "uma-pista-de-nome-comprido-para-encher-a-lista", 0, &pistas, out, sizeof(out));
    T_ASSERT(r, monta(&run, GW_EV_DONE, 0, 0, &pistas, out, sizeof(out)) == 1 && json_valido(out), "o fim com muitas pistas virou JSON invalido");
}
