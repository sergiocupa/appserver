//  MIT License - Modified for Mandatory Attribution
//  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
//
//  gw_compositor: composicao de varias fontes de video numa tela so (fase 8.9). A tela (I420) e uma
//  grade de colunas x linhas celulas; a fonte i vai para a celula i (da esquerda para a direita,
//  de cima para baixo), escalada para caber na celula com a proporcao dela (libyuv, bilinear) e
//  centrada, com faixas pretas no que sobra. Cada celula guarda o ultimo quadro posto nela: quem
//  compoe poe cada fonte no ritmo dela e tira a tela no ritmo da saida (uma fonte mais lenta
//  repete o quadro, uma mais rapida pula). Celula que nunca recebeu quadro fica preta.
//
//  Uso: Core/appserver/src/realtime_video/routes/realtime_controller (8.4 com "video2="): duas fontes lado a lado, codificadas e mandadas ao
//  navegador. Testes: Video.ComposicaoDeDuasFontes (unittests); com o Chrome,
//  Core/WebRtc/test/interop/realtime89.py.

#pragma once
#include "gw_decode.h"

typedef struct GwCompositor GwCompositor;

// largura e altura pares; 1 <= colunas*linhas <= 16. NULL se invalido ou sem memoria.
GwCompositor* gw_compositor_open(int width, int height, int columns, int rows);

// Poe um quadro na celula (copiado/escalado agora; 'img' pode deixar de valer depois). 0 = ok,
// -1 = celula ou imagem invalida.
int  gw_compositor_put(GwCompositor* c, int cell, const GwImage* img);

// A tela composta (vale ate a proxima chamada a gw_compositor_put ou gw_compositor_close).
void gw_compositor_canvas(GwCompositor* c, GwImage* out);

// A area da celula onde o ultimo quadro dela foi posto (x, y, largura, altura na tela).
int  gw_compositor_area(const GwCompositor* c, int cell, int* x, int* y, int* w, int* h);

void gw_compositor_close(GwCompositor* c);
