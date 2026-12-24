#pragma once

#include "appserver.h"

// Rotas de video. A raiz das sessoes, o prefixo publico e o modo de arquivo cortado padrao
// sao configurados no MediaGateway (frag_session_init, frag_set_public_prefix,
// frag_set_default_cut_mode), nao aqui: este controller so cuida de HTTP e da fonte enviada.
Element* hls_prepare_video(Message* message);
Element* hls_stream_video(Message* message);
Element* dash_stream_video(Message* message);
Element* convert_file(Message* message);
