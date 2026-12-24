//  Texto dos eventos para a pagina (RELEASE.html, item 2.1.6).
//
//  O processamento avisa a pagina por eventos SSE em JSON, montados em
//  Core/appserver/src/media/sse_json.c. Mensagem de erro com aspas ou barra invertida (um caminho
//  do Windows, por exemplo) nao pode quebrar o JSON -- a pagina perde o evento e fica esperando
//  para sempre --, e texto maior que o buffer nao pode derrubar o processo: o sprintf_s nao
//  trunca, ele aborta.

#include "tests.h"
#include "media/sse_json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- validador minimo de JSON --------------------------------------------------------------

static const char* space(const char* p) { while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++; return p; }
static const char* value(const char* p, int prof);

static const char* text(const char* p)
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

static const char* number(const char* p)
{
    const char* q = p;
    if (*q == '-') q++;
    if (*q < '0' || *q > '9') return 0;
    while ((*q >= '0' && *q <= '9') || *q == '.' || *q == 'e' || *q == 'E' || *q == '+' || *q == '-') q++;
    return q;
}

static const char* value(const char* p, int prof)
{
    p = space(p);
    if (prof > 32) return 0;
    if (*p == '"') return text(p);
    if (*p == '{' || *p == '[')
    {
        char end = *p == '{' ? '}' : ']'; int obj = *p == '{';
        p = space(p + 1);
        if (*p == end) return p + 1;
        for (;;)
        {
            if (obj) { p = text(space(p)); if (!p) return 0; p = space(p); if (*p != ':') return 0; p++; }
            p = value(p, prof + 1); if (!p) return 0;
            p = space(p);
            if (*p == ',') { p++; continue; }
            if (*p == end) return p + 1;
            return 0;
        }
    }
    if (!strncmp(p, "true", 4)) return p + 4;
    if (!strncmp(p, "false", 5)) return p + 5;
    if (!strncmp(p, "null", 4)) return p + 4;
    return number(p);
}

static int json_valid(const char* s) { const char* p = value(s, 0); return p && *space(p) == 0; }

// Valor do campo "chave" (string), desfeito o escape, em out. 1 = achou.
static int field(const char* json, const char* key, char* out, size_t cap)
{
    char default_value[64]; const char* p; size_t o = 0;
    snprintf(default_value, sizeof(default_value), "\"%s\":\"", key);
    p = strstr(json, default_value);
    if (!p) return 0;
    for (p += strlen(default_value); *p && *p != '"' && o + 1 < cap; p++)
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
    run->SessionId = "session1"; run->Output = FRAG_OUT_HLS; run->Codec = ""; run->Ext = "";
    run->Duration = 6.0; run->SegmentMs = 5000; run->Elapsed = 1.5;
    run->Url = "/hls/session1/master.m3u8"; run->DashUrl = "/hls/session1/master.mpd";
}

static int build(const FragRun* run, int type, const char* name, const char* msg, SseTracks* tracks, char* out, size_t cap)
{
    GwEvent e; char slot[96];
    memset(&e, 0, sizeof(e)); e.Kind = type; e.Name = name; e.Message = msg; e.Width = 640; e.Height = 360; e.Bandwidth = 800000; e.Progress = 0.5;
    return sse_json_event(run, &e, tracks, out, cap, slot, sizeof(slot));
}

// ---- SseJson.TextWithQuotesAndControls ---------------------------------------------------------
void test_text_with_quotes_and_controls(TestResult* r)
{
    static const char* MSG = "did not write the body to 'E:\\uploads\\\"my\" video.mp4'\n\tline 2\x01 end";
    static const char* NAME = "track \"A\"";
    FragRun run; SseTracks tracks; char out[4096], turn[512]; int types[3] = { GW_EV_ERROR, GW_EV_CANCELLED, GW_EV_TRACK_START }, i;
    const char* nomes[3] = { "error", "cancelled", "track start" };

    t_start(r);
    run_hls(&run); memset(&tracks, 0, sizeof(tracks));
    for (i = 0; i < 3; i++)
    {
        int como = build(&run, types[i], "180p", MSG, &tracks, out, sizeof(out));
        T_ASSERT(r, como == 1, "the %s event was not built", nomes[i]);
        T_ASSERT(r, json_valid(out), "the %s event with quotes, backslash and controls became invalid JSON: %s", nomes[i], out);
        T_ASSERT(r, field(out, types[i] == GW_EV_TRACK_START ? "encoder" : "message", turn, sizeof(turn)) && strcmp(turn, MSG) == 0,
                 "the text of the %s event does not come back the same after escaping: \"%s\"", nomes[i], turn);
    }
    // nome de pista com aspas: no fim da pista e na lista do "done"
    T_ASSERT(r, build(&run, GW_EV_TRACK_DONE, NAME, 0, &tracks, out, sizeof(out)) == 1 && json_valid(out), "a track end with quotes in the name became invalid JSON: %s", out);
    T_ASSERT(r, build(&run, GW_EV_DONE, 0, 0, &tracks, out, sizeof(out)) == 1 && json_valid(out), "the end event with the track list became invalid JSON: %s", out);
    T_ASSERT(r, build(&run, GW_EV_PROGRESS, NAME, 0, &tracks, out, sizeof(out)) == 2 && json_valid(out), "progress with quotes in the name became invalid JSON: %s", out);
}

// ---- SseJson.LongTextDoesNotCrash -------------------------------------------------------------
// Mensagem maior que o buffer: sai cortada, mas JSON valido, e o processo segue.
void test_long_text_does_not_crash(TestResult* r)
{
    FragRun run; SseTracks tracks; char out[4096]; char* long_buf; int i, como;

    t_start(r);
    long_buf = (char*)malloc(20001);
    T_ASSERT(r, long_buf != 0, "out of memory");
    for (i = 0; i < 20000; i++) long_buf[i] = (i % 97 == 0) ? '"' : (char)('a' + i % 26);
    long_buf[20000] = 0;
    run_hls(&run); memset(&tracks, 0, sizeof(tracks));
    como = build(&run, GW_EV_ERROR, 0, long_buf, &tracks, out, sizeof(out));
    free(long_buf);
    T_ASSERT(r, como == 1, "the error event was not built");
    T_ASSERT(r, strlen(out) < sizeof(out), "the text went past the buffer");
    T_ASSERT(r, json_valid(out), "the long message, truncated, became invalid JSON (end: ...%s)", out + (strlen(out) > 80 ? strlen(out) - 80 : 0));
    // e muitas pistas: a lista do "done" corta sem estourar
    for (i = 0; i < 64; i++) build(&run, GW_EV_TRACK_DONE, "a-track-with-a-long-name-to-fill-the-list", 0, &tracks, out, sizeof(out));
    T_ASSERT(r, build(&run, GW_EV_DONE, 0, 0, &tracks, out, sizeof(out)) == 1 && json_valid(out), "the end with many tracks became invalid JSON");
}
