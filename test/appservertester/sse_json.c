//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Texto JSON de cada evento do processamento (ver sse_json.h).
//
//  Todo campo de texto entra escapado (aspas, barra invertida e controles) e com tamanho
//  limitado, e a montagem usa snprintf: texto grande sai cortado, nunca derruba. Antes era
//  sprintf_s sem escape -- uma mensagem de erro com um caminho do Windows ou aspas virava JSON
//  invalido (a pagina perdia o evento), e uma maior que o buffer abortava o processo
//  (RELEASE.html, item 2.1.6).

#include "sse_json.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// Texto para dentro de uma string JSON, em 'out' (cap bytes). Corta no limite sem deixar escape
// nem caractere UTF-8 pela metade. Devolve 'out'.
static const char* esc(const char* in, char* out, size_t cap)
{
    const unsigned char* p = (const unsigned char*)(in ? in : "");
    size_t o = 0;
    if (cap == 0) return out;
    while (*p)
    {
        unsigned char c = *p;
        size_t precisa = 1, seq = 1;
        if (c == '"' || c == '\\') precisa = 2;
        else if (c < 0x20) precisa = 6;
        else if (c >= 0xC0) { seq = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2; precisa = seq; }
        if (o + precisa + 1 > cap) break;
        if (c == '"' || c == '\\') { out[o++] = '\\'; out[o++] = (char)c; p++; }
        else if (c < 0x20)        { o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c); p++; }
        else { size_t k; for (k = 0; k < seq && *p; k++) out[o++] = (char)*p++; }
    }
    out[o] = 0;
    return out;
}

// snprintf que, se o texto nao couber, deixa no lugar um evento minimo e valido do mesmo tipo.
static void monta(char* buf, size_t cap, const char* tipo, const char* fmt, ...)
{
    va_list ap; int n;
    va_start(ap, fmt); n = vsnprintf(buf, cap, fmt, ap); va_end(ap);
    if (n < 0 || (size_t)n >= cap) snprintf(buf, cap, "{\"type\":\"%s\"}", tipo);
}

int sse_json_evento(const FragRun* run, const GwEvent* ev, SseTracks* a,
                    char* buf, size_t cap, char* slot, size_t slot_cap)
{
    int  segmentado = (run->Output == FRAG_OUT_HLS || run->Output == FRAG_OUT_DASH);
    const char* proto = (run->Output == FRAG_OUT_DASH) ? "dash" : "hls";
    char folder[160], nome[160], msg[1024];
    esc(run->SessionId, folder, sizeof(folder));
    esc(ev->Name, nome, sizeof(nome));
    if (slot && slot_cap) slot[0] = 0;
    switch (ev->Kind)
    {
        case GW_EV_START:
        {
            char codec[64], ext[32];
            if (segmentado)
                monta(buf, cap, "start", "{\"type\":\"start\",\"protocol\":\"%s\",\"folder\":\"%s\",\"total\":%d,\"duration\":%.3f,\"segmentDuration\":%d}",
                      proto, folder, ev->Total, run->Duration, run->SegmentMs / 1000);
            else
                monta(buf, cap, "start", "{\"type\":\"start\",\"codec\":\"%s\",\"ext\":\"%s\"}", esc(run->Codec, codec, sizeof(codec)), esc(run->Ext, ext, sizeof(ext)));
            return 1;
        }

        case GW_EV_TRACK_START:
            if (!segmentado) return 0;
            monta(buf, cap, "track-start", "{\"type\":\"track-start\",\"index\":%d,\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d,\"encoder\":\"%s\"}",
                  ev->TrackIndex, nome, ev->Width, ev->Height, ev->Bandwidth, esc(ev->Message, msg, sizeof(msg)));
            return 1;

        case GW_EV_TRACK_DONE:
        {
            char item[320], prefixo[96]; int n;
            if (!segmentado) return 0;
            if (run->Output == FRAG_OUT_HLS)   // HLS tem playlist por rendition; DASH usa SegmentTemplate (sem playlist por rep)
                monta(buf, cap, "track-done", "{\"type\":\"track-done\",\"index\":%d,\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d,\"playlist\":\"%s/%s/%s.m3u8\"}",
                      ev->TrackIndex, nome, ev->Width, ev->Height, ev->Bandwidth, esc(frag_public_prefix(), prefixo, sizeof(prefixo)), folder, nome);
            else
                monta(buf, cap, "track-done", "{\"type\":\"track-done\",\"index\":%d,\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d}",
                      ev->TrackIndex, nome, ev->Width, ev->Height, ev->Bandwidth);
            // a pista entra inteira na lista do "done", ou nao entra (a lista nunca fica cortada)
            n = snprintf(item, sizeof(item), "%s{\"name\":\"%s\",\"width\":%d,\"height\":%d,\"bandwidth\":%d}",
                         a->n ? "," : "", nome, ev->Width, ev->Height, ev->Bandwidth);
            if (n > 0 && (size_t)n < sizeof(item) && a->n + n < (int)sizeof(a->json))
            { memcpy(a->json + a->n, item, (size_t)n + 1); a->n += n; }
            return 1;
        }

        case GW_EV_DONE:
        {
            // O resultado ja esta gravado na sessao (frag_process): aqui so se avisa a pagina.
            // run->Url = manifesto (ou arquivo); run->DashUrl = master.mpd sobre os mesmos
            // segmentos do HLS, com a ancora #t= quando a copia de arquivo cortado manda comecar
            // depois do trecho escondido.
            char url[600], dash[600], codec[64];
            esc(run->Url, url, sizeof(url));
            if (segmentado)
                monta(buf, cap, "done", "{\"type\":\"done\",\"protocol\":\"%s\",\"playlist\":\"%s\",\"dash\":\"%s\",\"folder\":\"%s\",\"duration\":%.3f,\"segmentDuration\":%d,\"elapsed\":%.1f,\"tracks\":[%s]}",
                      proto, url, esc(run->DashUrl, dash, sizeof(dash)), folder, run->Duration, run->SegmentMs / 1000, run->Elapsed, a->json);
            else
                monta(buf, cap, "done", "{\"type\":\"done\",\"codec\":\"%s\",\"file\":\"%s\",\"elapsed\":%.1f}",
                      esc(run->Codec, codec, sizeof(codec)), url, run->Elapsed);
            return 1;
        }

        case GW_EV_ERROR:
            monta(buf, cap, "error", "{\"type\":\"error\",\"message\":\"%s\"}", esc(ev->Message ? ev->Message : "erro", msg, sizeof(msg)));
            return 1;

        case GW_EV_WARNING:
            // O preparo segue e publica; a tela mostra o aviso (ex.: audio que nao e AAC, video mudo).
            monta(buf, cap, "warning", "{\"type\":\"warning\",\"message\":\"%s\"}", esc(ev->Message ? ev->Message : "aviso", msg, sizeof(msg)));
            return 1;

        case GW_EV_CANCELLED:
            // Nao e "done": a saida nao foi publicada. O front precisa distinguir para
            // nao tentar abrir um manifesto que nao existe.
            monta(buf, cap, "cancelled", "{\"type\":\"cancelled\",\"message\":\"%s\"}", esc(ev->Message ? ev->Message : "interrompida", msg, sizeof(msg)));
            return 1;

        case GW_EV_PROGRESS:
            // Progresso ao vivo. Dois modos:
            //  - POR PISTA (segment/faseado): ev->Name + ev->Progress (0..1) -> {name,percent}.
            //  - GLOBAL (per-frame): ev->Pts (us) / duracao -> {percent} (sem name).
            if (segmentado)
            {
                int pct;
                if (ev->Name && ev->Name[0])  pct = (int)(ev->Progress * 100.0 + 0.5);
                else if (run->Duration > 0.0) pct = (int)((double)ev->Pts / 1000000.0 / run->Duration * 100.0 + 0.5);
                else                          pct = -1;
                if (pct < 0) return 0;
                if (pct > 100) pct = 100;
                if (ev->Name && ev->Name[0])
                {
                    monta(buf, cap, "progress", "{\"type\":\"progress\",\"name\":\"%s\",\"percent\":%d}", nome, pct);
                    if (slot && slot_cap) snprintf(slot, slot_cap, "progress:%s", ev->Name);   // chave interna, nao vai para o JSON
                }
                else
                {
                    monta(buf, cap, "progress", "{\"type\":\"progress\",\"percent\":%d}", pct);
                    if (slot && slot_cap) snprintf(slot, slot_cap, "progress");
                }
                return 2;   // SUBSTITUI: so o ultimo de cada pista fica retido
            }
            return 0;

        case GW_EV_MEM: default: return 0;   // memoria: nao usado pelo front
    }
}
