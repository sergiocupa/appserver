//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2025 Sergio Paludo - github.com/sergiocupa
//
//  Texto JSON de cada evento do processamento, no protocolo da pagina (SSE).
//
//  Separado do video_controller.c para poder ser testado sem subir o servidor
//  (test/unittests/test_sse_json.c; RELEASE.html, item 2.1.6).

#pragma once
#include <stddef.h>
#include "frag_process.h"   // FragRun, GwEvent

// Lista das pistas ja prontas, acumulada para o evento "done" do HLS e do DASH.
typedef struct { char json[2048]; int n; } SseTracks;

// Monta o JSON do evento em 'out'. 0 = nada a publicar; 1 = publicar acumulando no topico;
// 2 = publicar SUBSTITUINDO o ultimo do mesmo 'slot' (progresso: so o mais recente importa).
int sse_json_evento(const FragRun* run, const GwEvent* ev, SseTracks* pistas,
                    char* out, size_t cap, char* slot, size_t slot_cap);
