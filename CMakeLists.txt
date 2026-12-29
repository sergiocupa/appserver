# ============================================================================
#  appserver -- build LINUX (x64 e ARM64). O build Windows continua no appserver.sln.
#
#  Uso (x64, Linux/WSL):
#     cmake -S . -B build/linux-x64 -G Ninja -DCMAKE_BUILD_TYPE=Release
#     cmake --build build/linux-x64
#     cd test/appservertester && ../../build/linux-x64/appservertester
#
#  Dependencias do sistema (Ubuntu 24.04):
#     apt install build-essential cmake ninja-build nasm pkg-config libopenh264-dev libde265-dev
#  Opus, SVT-AV1, x265 e libvpx sao compilados a partir de Core/codecs/ (Core/codecs/CMakeLists.txt).
#  openh264 e libde265 vem do sistema: no Windows eles entram como binarios prontos, sem fonte.
#
#  xplatbase e yason vem dos submodules. XPLATBASE_DIR / YASON_DIR apontam para outra copia
#  (ex.: a origem em desenvolvimento) sem mexer no submodule.
#
#  As listas de fontes espelham os .vcxproj, para os dois sistemas compilarem o mesmo codigo.
# ============================================================================
cmake_minimum_required(VERSION 3.20)
project(appserver C CXX)

# Verificacao (8.11): -DAPP_SANITIZAR=ON liga AddressSanitizer + UBSan em tudo (Linux). O pool do
# xplatbase continua servindo as alocacoes em blocos grandes, entao estouro dentro de um bloco do
# pool nao aparece; pilha, globais, liberacao fora do pool e comportamento indefinido aparecem.
option(APP_SANITIZE "AddressSanitizer + UBSan (for checking only)" OFF)
if(APP_SANITIZE)
  # ASan em tudo, so C e C++ (o nasm do assembly da svtav1 e do libvpx nao conhece as opcoes). O
  # UBSan vai so no codigo do projeto (no fim deste arquivo): o dos codecs de terceiros (fdk-aac,
  # svtav1, x265) tem deslocamentos de negativo e acessos desalinhados de proposito, que nao sao
  # deste projeto consertar
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=address>
                      $<$<COMPILE_LANGUAGE:C,CXX>:-fno-omit-frame-pointer>)
  add_link_options(-fsanitize=address,undefined)
endif()

if(WIN32)
  message(FATAL_ERROR "No Windows use o appserver.sln. Este CMake e o build Linux.")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)                 # gnu11: o codigo usa POSIX (strdup, fseeko, ...)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
set(XPLATBASE_DIR "${ROOT}/Libs/xplatbase/Xplatbase/Xplatbase" CACHE PATH "xplatbase (folder with src/ e include/)")
set(YASON_DIR     "${ROOT}/Libs/yason/yason"                    CACHE PATH "yason (folder with src/ e include/)")

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _arch)
if(_arch MATCHES "aarch64|arm64")
  set(APP_ARCH arm64)
elseif(_arch MATCHES "x86_64|amd64")
  set(APP_ARCH x64)
else()
  message(FATAL_ERROR "Unsupported architecture: ${CMAKE_SYSTEM_PROCESSOR}")
endif()
message(STATUS "appserver: Linux ${APP_ARCH}")
message(STATUS "  xplatbase: ${XPLATBASE_DIR}")
message(STATUS "  yason:     ${YASON_DIR}")

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(OPENH264 REQUIRED IMPORTED_TARGET openh264)
pkg_check_modules(DE265    REQUIRED IMPORTED_TARGET libde265)

# O codigo inclui "codec_api.h" e "de265.h" sem subpasta (no Windows os includes apontam direto
# para as pastas deles); aqui o equivalente e /usr/include/wels e /usr/include/libde265.
find_path(OPENH264_WELS_DIR codec_api.h HINTS ${OPENH264_INCLUDEDIR} /usr/include PATH_SUFFIXES wels REQUIRED)
find_path(DE265_HDR_DIR     de265.h     HINTS ${DE265_INCLUDEDIR}    /usr/include PATH_SUFFIXES libde265 REQUIRED)

# ---- compatibilidade com o MSVC, so nos alvos do proprio projeto ---------------------------
#  -include msvc_compat.h: sprintf_s/fopen_s/_stricmp & cia (ver o header).
#  -fcommon: o MSVC aceita a mesma variavel global definida em mais de um .c (via header); o
#            gcc >= 10 recusa com "multiple definition". Mantem o comportamento do Windows.
set(MSVC_COMPAT "${ROOT}/cmake/linux/msvc_compat.h")
function(app_compat tgt)
  target_compile_options(${tgt} PRIVATE
    "$<$<COMPILE_LANGUAGE:C>:SHELL:-include ${MSVC_COMPAT}>"
    "$<$<COMPILE_LANGUAGE:C>:-fcommon>")
endfunction()

# ============================================================================
#  Codecs de terceiros: Opus, SVT-AV1, x265, libvpx (alvo INTERFACE 'codecs')
# ============================================================================
set(CODECS_BUILD_SMOKE OFF CACHE BOOL "" FORCE)
add_subdirectory(Core/codecs)

# ============================================================================
#  xplatbase / yason
# ============================================================================
# Instancia unica: com XPLATBASE_SHARED=ON a lib vira COMPARTILHADA e todo modulo do processo
# (executavel e plugins) passa a usar o MESMO pool de memoria, registro de threads e pool de
# tarefas. Estatico continua sendo o padrao -- ver prep-xplatbase/PLANO.md.
option(XPLATBASE_SHARED "xplatbase as a shared library (single instance in the process)" OFF)
set(XPLATBASE_KIND STATIC)
if(XPLATBASE_SHARED)
  set(XPLATBASE_KIND SHARED)
endif()

# O detector de instancia duplicada e novo na origem; o submodule so o tera depois do push.
set(XPLATBASE_INSTANCE_SRC "")
if(EXISTS ${XPLATBASE_DIR}/src/xplat_instance.c)
  set(XPLATBASE_INSTANCE_SRC ${XPLATBASE_DIR}/src/xplat_instance.c)
endif()

set(XPLATBASE_SOURCES
  ${XPLATBASE_INSTANCE_SRC}
  ${XPLATBASE_DIR}/src/atomics.c
  ${XPLATBASE_DIR}/src/event_handler.c
  ${XPLATBASE_DIR}/src/list_hander.c
  ${XPLATBASE_DIR}/src/mem_leak_watch.c
  ${XPLATBASE_DIR}/src/memory_pool.c
  ${XPLATBASE_DIR}/src/numeric.c
  ${XPLATBASE_DIR}/src/ring_queue.c
  ${XPLATBASE_DIR}/src/string_handler.c
  ${XPLATBASE_DIR}/src/thread_activity_linux.c     # o _win.c e a metade Windows
  ${XPLATBASE_DIR}/src/thread_handler.c
  ${XPLATBASE_DIR}/src/thread_pool.c
  ${XPLATBASE_DIR}/src/thread_wait.c
  ${XPLATBASE_DIR}/src/xplatbase.c)

add_library(xplatbase ${XPLATBASE_KIND} ${XPLATBASE_SOURCES})
target_include_directories(xplatbase PUBLIC ${XPLATBASE_DIR}/src ${XPLATBASE_DIR}/include)
target_link_libraries(xplatbase PUBLIC Threads::Threads m ${CMAKE_DL_LIBS})
if(XPLATBASE_SHARED)
  # BUILD_SHARED liga a visibilidade default no macro; USE_SHARED vai para quem consome.
  target_compile_definitions(xplatbase PRIVATE XPLATBASE_BUILD_SHARED)
  target_compile_definitions(xplatbase PUBLIC  XPLATBASE_USE_SHARED)
  set_target_properties(xplatbase PROPERTIES C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
  # Executaveis acham a .so ao lado deles, sem depender de LD_LIBRARY_PATH.
  set(CMAKE_BUILD_RPATH "$ORIGIN")
  set(CMAKE_INSTALL_RPATH "$ORIGIN")
endif()

add_library(yason STATIC
  ${YASON_DIR}/src/yason.c
  ${YASON_DIR}/src/yason_compat.c)
target_include_directories(yason PUBLIC ${YASON_DIR}/src ${YASON_DIR}/include)
target_link_libraries(yason PUBLIC xplatbase)

# ============================================================================
#  Servidor HTTP (lib httpserver)
# ============================================================================
add_library(httpserver STATIC
  Core/HttpServer/src/appserver.c
  Core/HttpServer/src/event_server.c
  Core/HttpServer/src/health_controller.c
  Core/HttpServer/src/net/net_poll.c
  Core/HttpServer/src/http/http_parser.c
  Core/HttpServer/src/http/http_response.c
  Core/HttpServer/src/http/http_connection.c
  Core/HttpServer/src/http/http_channel.c
  Core/HttpServer/src/http/http_ws.c
  Core/HttpServer/src/app_topic.c
  Core/HttpServer/src/net/net_server.c
  Core/HttpServer/src/server_type.c
  Core/HttpServer/src/utils/activity_binder.c
  Core/HttpServer/src/utils/callback_binder.c
  Core/HttpServer/src/utils/health_monitor.c
  Core/HttpServer/src/utils/app_log.c
  Core/HttpServer/src/utils/app_memory.c
  Core/HttpServer/src/utils/app_disk.c
  Core/HttpServer/src/utils/mem_leak_verifier.c
  Core/HttpServer/src/utils/message_assembler.c
  Core/HttpServer/src/utils/websocket_util.c
  Core/HttpServer/src/utils/lane.c
  Core/HttpServer/src/utils/xpb_compat.c)
target_include_directories(httpserver PUBLIC ${ROOT}/Core/HttpServer/include ${ROOT}/Core/HttpServer/src ${ROOT}/Core/HttpServer/src/utils)
target_compile_definitions(httpserver PRIVATE XPLATBASE_NO_AUTO_INIT)
target_link_libraries(httpserver PUBLIC yason xplatbase)
app_compat(httpserver)

# ============================================================================
#  appserver: coordenacao de video sobre o servidor HTTP
# ============================================================================
add_library(appserver_lib STATIC
  # media coordination: video library, sessions, devices, live HLS (appserver_media.h)
  Core/appserver/src/media/appmedia.c
  Core/appserver/src/media/video_controller.c
  Core/appserver/src/media/sse_json.c
  Core/appserver/src/media/session_controller.c
  Core/appserver/src/media/device_controller.c
  Core/appserver/src/media/live_controller.c
  Core/appserver/src/media/disk_guard.c
  # the media process seen from the server: channel and supervisor (docs/plano-isolamento-midia.html)
  Core/appserver/src/ipc/ipc_channel.c
  Core/appserver/src/ipc/media_supervisor.c
  Core/appserver/src/ipc/media_dump.c
  Core/appserver/src/ipc/media_incident.c
  Core/appserver/src/ipc/media_jobs.c
  Core/appserver/src/ipc/media_job_source.c
  Core/appserver/src/ipc/media_job_sink.c
  Core/appserver/src/ipc/media_job_task.c
  Core/appserver/src/ipc/media_tasks.c
  Core/appserver/src/ipc/media_link.c
  # first use: one attach and the /api/start routes (appserver_start.h)
  Core/appserver/src/start/appstart.c
  Core/appserver/src/start/start_controller.c
  Core/appserver/src/ai/appserver_ai.c
  Core/appserver/src/stream/appstream.c
  # simple user control and login guard (appserver_users.h)
  Core/appserver/src/users/users.c
  # real-time video: core/ is logic only (rule M11), routes/ wires WebRtc and the MediaGateway
  # (appserver_realtime_video.h)
  Core/appserver/src/realtime_video/realtime_video.c
  Core/appserver/src/realtime_video/core/protocol_contracts.c
  Core/appserver/src/realtime_video/core/camera_capture.c
  Core/appserver/src/realtime_video/core/sfu_session_manager.c
  Core/appserver/src/realtime_video/core/quality_adaptation.c
  Core/appserver/src/realtime_video/routes/video_tuning.c
  Core/appserver/src/realtime_video/core/datachannel_sync.c
  Core/appserver/src/realtime_video/core/admission_moderation.c
  Core/appserver/src/realtime_video/core/sfu_router.c
  Core/appserver/src/realtime_video/core/file_metadata.c
  Core/appserver/src/realtime_video/routes/room_controller.c
  Core/appserver/src/realtime_video/routes/realtime_controller.c
  Core/appserver/src/realtime_video/routes/direct_controller.c)
target_include_directories(appserver_lib PUBLIC ${ROOT}/Core/appserver/include)
target_compile_definitions(appserver_lib PRIVATE XPLATBASE_NO_AUTO_INIT)
# the appserver coordinates; the MediaGateway and WebRtc are the tools it calls (targets defined below)
target_link_libraries(appserver_lib PUBLIC httpserver yason xplatbase mediagateway webrtc)
app_compat(appserver_lib)

# Otimizacao ISOLADA: so os alvos de codec, mesmo num build Debug. As deps de terceiros
# ganham isso no escopo de Core/codecs/CMakeLists.txt; estes alvos moram aqui, entao ganham um
# a um. As COMPILE_OPTIONS do alvo entram DEPOIS de CMAKE_C_FLAGS_<CONFIG> na linha de
# comando, entao o -O3 vence o -O0 que o gcc assume quando so ha -g; o -g continua.
#
# Motivo e preco estao escritos por extenso em Core/codecs/CMakeLists.txt.
function(codec_optimize target)
  if(NOT MSVC)
    target_compile_options(${target} PRIVATE -O3)
  endif()
endfunction()

# ============================================================================
#  libyuv (mesmos 22 fontes do libyuv.vcxproj; os _win/_neon se auto-excluem por #if)
# ============================================================================
set(YUV "${ROOT}/Core/codecs/vpx/third_party/libyuv")
add_library(yuv STATIC
  ${YUV}/source/scale.cc ${YUV}/source/scale_common.cc ${YUV}/source/scale_any.cc
  ${YUV}/source/scale_gcc.cc ${YUV}/source/scale_win.cc ${YUV}/source/scale_neon.cc
  ${YUV}/source/scale_neon64.cc ${YUV}/source/row_common.cc ${YUV}/source/row_any.cc
  ${YUV}/source/row_gcc.cc ${YUV}/source/row_win.cc ${YUV}/source/row_neon.cc
  ${YUV}/source/row_neon64.cc ${YUV}/source/cpu_id.cc ${YUV}/source/planar_functions.cc
  ${YUV}/source/convert.cc ${YUV}/source/rotate.cc ${YUV}/source/rotate_common.cc
  ${YUV}/source/rotate_any.cc ${YUV}/source/rotate_gcc.cc ${YUV}/source/rotate_win.cc
  ${YUV}/source/video_common.cc)
target_include_directories(yuv PUBLIC ${YUV}/include)
# MJPEG de camera no Linux: libyuv sobre a libjpeg-turbo do sistema (pacote libjpeg-turbo8-dev ou
# libjpeg-dev). Sem ela o build segue e o MJPEG fica como formato nao suportado.
find_package(JPEG QUIET)
if(JPEG_FOUND)
  target_sources(yuv PRIVATE ${YUV}/source/mjpeg_decoder.cc ${YUV}/source/mjpeg_validate.cc ${YUV}/source/convert_jpeg.cc
                                ${YUV}/source/convert_argb.cc)   # convert_jpeg.cc traz MJPGToARGB, que chama estas
  target_compile_definitions(yuv PUBLIC HAVE_JPEG)
  target_include_directories(yuv PRIVATE ${JPEG_INCLUDE_DIRS})
  target_link_libraries(yuv PUBLIC ${JPEG_LIBRARIES})
endif()
message(STATUS "MJPEG camera (libjpeg): ${JPEG_FOUND}")
codec_optimize(yuv)

# ============================================================================
#  dav1d (decoder AV1) -- C + assembly NASM em x86-64 (elf64); ARM64 em C puro
# ============================================================================
set(DAV1D "${ROOT}/Core/codecs/dav1d")
file(GLOB DAV1D_SRC ${DAV1D}/src/*.c)
list(FILTER DAV1D_SRC EXCLUDE REGEX "_tmpl\\.c$")          # entram pelos wrappers por bitdepth
file(GLOB DAV1D_BITDEPTH ${DAV1D}/build/bitdepth/*.c)
set(DAV1D_ASM_OBJS)
if(APP_ARCH STREQUAL "x64")
  find_program(NASM nasm REQUIRED)
  list(APPEND DAV1D_SRC ${DAV1D}/src/x86/cpu.c)
  # Mesma lista do meson.build (e do codecs.vcxproj): 9 comuns + 16 de 8 bits + 21 de 16 bits.
  set(DAV1D_ASM
    cpuid msac pal refmvs itx_avx512 cdef_avx2 itx_avx2 cdef_sse itx_sse
    cdef_avx512 filmgrain_avx512 ipred_avx512 loopfilter_avx512 looprestoration_avx512 mc_avx512
    filmgrain_avx2 ipred_avx2 loopfilter_avx2 looprestoration_avx2 mc_avx2
    filmgrain_sse ipred_sse loopfilter_sse looprestoration_sse mc_sse
    cdef16_avx512 filmgrain16_avx512 ipred16_avx512 itx16_avx512 loopfilter16_avx512
    looprestoration16_avx512 mc16_avx512 cdef16_avx2 filmgrain16_avx2 ipred16_avx2 itx16_avx2
    loopfilter16_avx2 looprestoration16_avx2 mc16_avx2 cdef16_sse filmgrain16_sse ipred16_sse
    itx16_sse loopfilter16_sse looprestoration16_sse mc16_sse)
  set(_asm_dir "${CMAKE_CURRENT_BINARY_DIR}/dav1d_asm")
  file(MAKE_DIRECTORY "${_asm_dir}")
  foreach(a ${DAV1D_ASM})
    set(obj "${_asm_dir}/${a}.o")
    add_custom_command(OUTPUT "${obj}"
      COMMAND ${NASM} -f elf64 -I ${DAV1D}/src/ -I ${DAV1D}/build/ -o "${obj}" ${DAV1D}/src/x86/${a}.asm
      DEPENDS ${DAV1D}/src/x86/${a}.asm ${DAV1D}/build/config.asm ${DAV1D}/src/ext/x86/x86inc.asm
      COMMENT "nasm dav1d ${a}.asm"
      VERBATIM)
    list(APPEND DAV1D_ASM_OBJS "${obj}")
  endforeach()
  set_source_files_properties(${DAV1D_ASM_OBJS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
endif()
add_library(dav1d STATIC ${DAV1D_SRC} ${DAV1D_BITDEPTH} ${DAV1D_ASM_OBJS})
target_include_directories(dav1d
  PUBLIC  ${DAV1D}/include
  PRIVATE ${DAV1D} ${DAV1D}/include/dav1d ${DAV1D}/src ${DAV1D}/build)
target_link_libraries(dav1d PUBLIC Threads::Threads m)
codec_optimize(dav1d)

# ============================================================================
#  fdk-aac 2.0.3 (Fraunhofer FDK AAC, Core/codecs/fdk-aac), sem alteracao: todos os lib*/src/*.cpp, as
#  mesmas opcoes do CMakeLists.txt dele. Licenca propria (Core/codecs/fdk-aac/NOTICE): so o plugin de
#  AAC linka, e a licenca vai junto do binario (THIRD-PARTY-NOTICES.md).
# ============================================================================
set(FDKAAC "${ROOT}/Core/codecs/fdk-aac")
file(GLOB FDKAAC_SRC ${FDKAAC}/lib*/src/*.cpp)
file(GLOB FDKAAC_INC LIST_DIRECTORIES true ${FDKAAC}/lib*/include)
add_library(fdkaac STATIC ${FDKAAC_SRC})
target_include_directories(fdkaac PUBLIC ${FDKAAC}/libAACdec/include ${FDKAAC}/libAACenc/include ${FDKAAC}/libSYS/include
                                  PRIVATE ${FDKAAC_INC})
target_compile_options(fdkaac PRIVATE -fno-exceptions -fno-rtti -w)
target_link_libraries(fdkaac PRIVATE m)
codec_optimize(fdkaac)

# ============================================================================
#  Camada de codecs (encode/decode, seletor de backend)
# ============================================================================
#  Um alvo por codec, como no Visual Studio. O nucleo (codec_core) nao conhece o nome de
#  nenhum deles: as tabelas do enc_select.c e do dec_select.c sao a unica ligacao, e e por
#  isso que cada um pode virar plugin depois.
#
#  codecs_media continua existindo como alvo INTERFACE: quem linkava ele nao muda de linha.

set(CODEC_DEFS HAVE_LIBVPX HAVE_SVTAV1 HAVE_OPENH264 HAVE_X265 HAVE_LIBOPUS HAVE_DAV1D)

function(codec_target name)
  add_library(${name} STATIC ${ARGN})
  target_include_directories(${name}
    PUBLIC  ${ROOT}/Core/codecs/media
    PRIVATE ${OPENH264_WELS_DIR} ${DE265_HDR_DIR})
  target_compile_definitions(${name} PRIVATE ${CODEC_DEFS})
  target_link_libraries(${name} PUBLIC codecs dav1d xplatbase PkgConfig::OPENH264 PkgConfig::DE265)
  codec_optimize(${name})
  app_compat(${name})
endfunction()

# Um codec como PLUGIN: biblioteca carregada em tempo de execucao. O nome do arquivo
# (libcodec_<x>.so) e o que o carregador procura -- ver codec_loader.c.
#   codec_plugin(<nome> <define> <fontes...>)
# Os backends de decode de H26x levam a PROPRIA copia do image_plane.c em vez de linkar o
# nucleo. So e seguro porque o xplatbase e unico no processo: o que um modulo aloca, o
# outro libera.
function(codec_plugin name define)
  add_library(${name} SHARED ${ARGN})
  target_include_directories(${name}
    PUBLIC  ${ROOT}/Core/codecs/media
    PRIVATE ${OPENH264_WELS_DIR} ${DE265_HDR_DIR})
  target_compile_definitions(${name} PRIVATE ${CODEC_DEFS} CODEC_PLUGIN_BUILD ${define})
  target_link_libraries(${name} PRIVATE codecs dav1d xplatbase PkgConfig::OPENH264 PkgConfig::DE265)
  set_target_properties(${name} PROPERTIES C_VISIBILITY_PRESET hidden)
  codec_optimize(${name})
  app_compat(${name})
endfunction()

codec_target(codec_core  Core/codecs/media/media_codec.c
                       Core/codecs/media/codec_registry.c
                       Core/codecs/media/codec_loader.c
                       Core/codecs/media/enc_select.c
                       Core/codecs/media/dec_select.c
                       Core/codecs/media/image_plane.c
                       Core/codecs/media/cpu_features.c)
# _GNU_SOURCE pela linha de comando, e nao no .c: o -include do msvc_compat.h (app_compat)
# entra ANTES do arquivo, entao um #define la dentro chega tarde e o dladdr/Dl_info some.
# Mesma armadilha que ja tinha aparecido no mod_duplicate.
target_compile_definitions(codec_core PRIVATE _GNU_SOURCE)
codec_plugin(codec_h264 CODEC_H264_PLUGIN
  Core/codecs/media/codec_h264.c Core/codecs/media/codec_h264_dec.c Core/codecs/media/image_plane.c)
codec_plugin(codec_h265 CODEC_H265_PLUGIN
  Core/codecs/media/codec_h265.c Core/codecs/media/codec_h265_dec.c Core/codecs/media/image_plane.c)
if(CODECS_X265_ASM)
  target_compile_definitions(codec_h265 PRIVATE X265_HAS_ASM=1)   # descritor: ISA real
endif()
codec_plugin(codec_vp9 CODEC_VP9_PLUGIN Core/codecs/media/codec_vp9.c)
codec_plugin(codec_av1 CODEC_AV1_PLUGIN Core/codecs/media/codec_av1.c)
codec_plugin(codec_opus CODEC_OPUS_PLUGIN Core/codecs/media/codec_opus.c)
# AAC (decoder e encoder) sobre o fdk-aac: a biblioteca entra NESTE alvo e so nele (regra M9).
codec_plugin(codec_aac  CODEC_AAC_PLUGIN  Core/codecs/media/codec_aac.c)
target_compile_definitions(codec_aac PRIVATE HAVE_FDK_AAC)
target_link_libraries(codec_aac PRIVATE fdkaac)
add_custom_command(TARGET codec_aac POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:codec_aac>/licenses
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FDKAAC}/NOTICE $<TARGET_FILE_DIR:codec_aac>/licenses/fdk-aac-NOTICE.txt)

codec_target(codec_hw    Core/codecs/media/hw_mf.c Core/codecs/media/hw_dec_mf.c)   # fora do Windows, so os stubs

add_library(codecs_media INTERFACE)
target_link_libraries(codecs_media INTERFACE
  codec_core codec_hw
  # o nucleo referencia os backends pelas tabelas, e os backends referenciam o nucleo:
  # repetido para o linkador estatico fechar o ciclo
  codec_core)

# ============================================================================
#  MediaGateway: UMA biblioteca para toda a midia (o MediaFragmenter virou a subpasta
#  fragmenter/). Quem nao precisa de servidor usa so ela.
#    fragmenter/      orquestracao da fragmentacao: sessoes, jobs, escada, perfil, execucao
#    media/process/  nucleo de sincronismo (gateway_run), decode unificado
#    media/input/   fontes (arquivo, camera), faixa AAC, tempos do MP4
#    media/output/     sinks (HLS, DASH, MP4, ao vivo), muxers, empacotamento
#    media/base/      alocacao, eventos, tipos, tempo, caminhos
#    mp4/             leitura e montagem de MP4
#  Dentro dela a dependencia tem mao unica (fragmenter -> processo -> entrada e saida ->
#  base, com mp4/ abaixo da entrada e tudo sobre os codecs), entrada e saida nao se
#  conhecem, e a biblioteca nao conhece o servidor; o teste Architecture.MediaLayers
#  confere nos fontes.
# ============================================================================
add_library(mediagateway STATIC
  Core/MediaGateway/media/process/sync_gateway.c
  Core/MediaGateway/media/process/gw_defaults.c
  Core/MediaGateway/media/output/media_sink.c
  Core/MediaGateway/media/output/sink_mp4.c
  Core/MediaGateway/media/output/sink_hls.c
  Core/MediaGateway/media/output/aud_fmp4.c
  Core/MediaGateway/media/output/sink_dash.c
  Core/MediaGateway/media/output/dash_manifest.c
  Core/MediaGateway/media/output/dash_output.c
  Core/MediaGateway/media/output/sink_live.c
  Core/MediaGateway/media/output/live_store.c
  Core/MediaGateway/media/output/mux_webm.c
  Core/MediaGateway/media/output/mux_mp4.c
  Core/MediaGateway/media/input/audio_aac.c
  Core/MediaGateway/media/input/mp4_timing.c
  Core/MediaGateway/media/output/h26x_util.c
  Core/MediaGateway/media/base/gw_path.c
  Core/MediaGateway/media/input/device_enum.c
  Core/MediaGateway/media/input/source_camera.c
  Core/MediaGateway/media/input/camera_select.c
  Core/MediaGateway/media/input/camera_share.c
  Core/MediaGateway/media/process/gw_decode.c
  Core/MediaGateway/media/process/gw_audio.c
  Core/MediaGateway/media/process/gw_opus.c
  Core/MediaGateway/media/process/gw_compositor.c
  Core/MediaGateway/media/input/demux_webm.c
  Core/MediaGateway/media/input/source_file.c
  Core/MediaGateway/media/input/source_mp4.c
  # leitura e montagem de MP4
  Core/MediaGateway/mp4/BufferUtil.c
  Core/MediaGateway/mp4/FileUtil.c
  Core/MediaGateway/mp4/H264Builder.c
  Core/MediaGateway/mp4/H265Builder.c
  Core/MediaGateway/mp4/H26xBuilder.c
  Core/MediaGateway/mp4/Mp4Builder.c
  Core/MediaGateway/mp4/Mp4Diag.c
  Core/MediaGateway/mp4/Mp4H265MetadataUtil.c
  Core/MediaGateway/mp4/Mp4MetadataUtil.c
  Core/MediaGateway/mp4/Mp4Types.c
  # orquestracao da fragmentacao (era a biblioteca mediafragmenter)
  Core/MediaGateway/fragmenter/frag_session.c
  Core/MediaGateway/fragmenter/frag_process.c
  Core/MediaGateway/fragmenter/frag_live.c
  Core/MediaGateway/fragmenter/frag_recording.c
  Core/MediaGateway/fragmenter/frag_continuous.c)

target_include_directories(mediagateway PUBLIC
  ${ROOT}/Core/MediaGateway/fragmenter
  ${ROOT}/Core/MediaGateway/media/base ${ROOT}/Core/MediaGateway/media/input
  ${ROOT}/Core/MediaGateway/media/process ${ROOT}/Core/MediaGateway/media/output
  ${ROOT}/Core/MediaGateway/mp4)
target_compile_definitions(mediagateway PRIVATE HAVE_LIBYUV)

target_link_libraries(mediagateway PUBLIC codecs_media yuv yason xplatbase)   # yason: so o fragmenter/ usa
app_compat(mediagateway)

# ============================================================================
#  Servidor de teste (UI do player + rotas)
# ============================================================================
add_executable(appservertester
  test/appservertester/appservertester.c
  test/simulated_camera/test_camera.c      # simulated camera (APPSERVERTESTER_CAMERA)
  test/unittests/synthetic_source.c)
# only prepares and calls: the routes and the coordination are the appserver's (appserver_lib)
target_link_libraries(appservertester PRIVATE appserver_lib)
set_target_properties(appservertester PROPERTIES LINKER_LANGUAGE CXX)   # x265/libyuv sao C++
app_compat(appservertester)
# appservertester.json ao lado do executavel: a pasta web e a do repositorio (o do Visual Studio
# usa caminho relativo a x64/Release, que nao vale para a pasta de build do CMake). Um arquivo
# ja existente (editado a mao) fica como esta.
if(NOT EXISTS ${CMAKE_BINARY_DIR}/appservertester.json)
  file(WRITE ${CMAKE_BINARY_DIR}/appservertester.json
       "{\"web\": \"${ROOT}/test/appservertester/web\", \"port\": 1234}")
endif()

# ============================================================================
#  Benchmark do servidor (test/httpbench): servidor minimo + cliente de carga.
#  O cliente sobe o servidor como processo filho e mede threads/CPU/memoria dele.
# ============================================================================
# Medicao do preparo de video, um caso por processo (test/prepbench; RELEASE.html, item 2.2.1)
# the smallest server, with every default (docs/appserver.html)
add_executable(minimal_server test/minimal_server/minimal_server.c)
target_link_libraries(minimal_server PRIVATE appserver_lib)
set_target_properties(minimal_server PROPERTIES LINKER_LANGUAGE CXX)
app_compat(minimal_server)

# the media process: goes next to every executable that is a server
add_executable(appserver-media Core/appserver/worker/media_main.c
  test/simulated_camera/test_camera.c      # only with --test-hooks
  test/unittests/synthetic_source.c)
target_link_libraries(appserver-media PRIVATE appserver_lib)
set_target_properties(appserver-media PROPERTIES LINKER_LANGUAGE CXX ENABLE_EXPORTS ON)   # names in the stack of a crash
app_compat(appserver-media)
add_dependencies(appservertester appserver-media)
add_dependencies(minimal_server appserver-media)

add_executable(prepbench test/prepbench/prepbench.c test/unittests/synthetic_source.c)   # --generate: fonte sintetica (item 2.4.3)
target_include_directories(prepbench PRIVATE test/unittests)
target_link_libraries(prepbench PRIVATE mediagateway xplatbase)
set_target_properties(prepbench PROPERTIES LINKER_LANGUAGE CXX)   # x265/libyuv sao C++
app_compat(prepbench)

add_executable(bench_server test/httpbench/bench_server.c)
target_link_libraries(bench_server PRIVATE httpserver)
app_compat(bench_server)

add_executable(httpbench
  test/httpbench/httpbench.c
  ${ROOT}/Libs/xplatbase/Tester/unittests/bench_estatistica.c)
target_include_directories(httpbench PRIVATE ${ROOT}/Libs/xplatbase/Tester/unittests)
target_link_libraries(httpbench PRIVATE Threads::Threads m)

# ============================================================================
#  Testes unitarios (os MESMOS arquivos .c que o Visual Studio roda no Windows)
#  Aqui quem chama e o runner_main.c; la, o registry.cpp entrega ao Gerenciador.
# ============================================================================
enable_testing()

add_executable(unittests
  test/unittests/ctest_core.c
  test/unittests/test_xplatbase.c
  test/unittests/test_pipeline.c
  test/unittests/test_video.c
  test/unittests/test_hardware.c
  test/unittests/test_codecs.c
  test/unittests/test_gateway_matrix.c
  test/unittests/test_plugins.c
  test/unittests/bench_h264.c
  test/unittests/test_module_instance.c
  test/unittests/test_server.c
  test/unittests/test_http_parser.c
  test/unittests/test_http_regressions.c
  test/unittests/test_lifecycle.c
  test/unittests/compile_public_api.c
  test/unittests/compile_net_api.c
  test/unittests/test_net_server.c
  test/unittests/test_ws_topics.c
  test/unittests/test_boundaries.c
  test/unittests/test_audio.c
  test/unittests/test_live.c
  test/unittests/test_camera_share.c
  test/unittests/test_aac.c
  test/unittests/test_ladder.c
  test/unittests/test_defaults.c
  test/unittests/test_disk.c
  test/unittests/test_ipc.c
  test/unittests/test_media_link.c
  test/simulated_camera/test_camera.c
  test/unittests/test_large.c
  test/unittests/test_session.c
  test/unittests/test_sse_json.c
  test/unittests/test_recording.c
  test/unittests/synthetic_source.c
  test/unittests/test_memory.c
  test/unittests/test_bad_mp4.c
  test/unittests/test_realtime_video.c
  test/unittests/test_realtime_rooms.c
  test/unittests/runner_main.c)
target_include_directories(unittests PRIVATE
  ${ROOT}/test/unittests ${ROOT}/Core/codecs/media ${ROOT}/Core/appserver/src)
target_link_libraries(unittests PRIVATE mediagateway appserver_lib xplatbase yuv)
set_target_properties(unittests PROPERTIES LINKER_LANGUAGE CXX)   # x265/libyuv sao C++
app_compat(unittests)

# Um teste do CTest por CASO: a lista sai do proprio executavel, entao nao ha uma segunda
# lista para manter em sincronia.
foreach(case_name
    "Session.StartRequiresPersistedState"
    "Session.AtomicEndAndNoPartialResultOnFailure"
    "Session.JournalRecoversWithoutFakingSuccess"
    "Session.FailedCloneDoesNotPublishIncompleteSession"
    "Session.FailedAdoptionKeepsBothVideos"
    "Session.FailedFinalSwapRecoversJournal"
    "Orchestration.FinalMetadataFailureSendsNoDone"
    "HttpParser.HeadersAreCaseInsensitive"
    "HttpParser.QueryWithSlash"
    "HttpParser.StrictContentLength"
    "HttpParser.DuplicateContentLength"
    "HttpParser.RefusesTransferEncoding"
    "HttpParser.InvalidStartLineAndHeaders"
    "HttpRegressions.LowercaseHeadersAndQuery"
    "HttpRegressions.RefusesFramingWithoutHandler"
    "HttpRegressions.ParserErrorRespectsPipeline"
    "HttpRegressions.HeadAndOptionsWithoutHandler"
    "HttpRegressions.MethodAndVersionRefused"
    "Lifecycle.DestroyAndRestart"
    "SingleInstance.ProcessHasASingleInstance"
    "SingleInstance.InstanceComesFromTheSharedLibrary"
    "MemoryPool.CountsAllocationAndFree"
    "MemoryPool.WritesAndReadsALargeBlock"
    "TaskPool.RunsAllTasks"
    "Architecture.BoundariesBetweenLayers"
    "Architecture.MediaLayers"
    "WebSocketAndTopics.SplitAndJoinedFrames"
    "WebSocketAndTopics.FragmentedPingAndClose"
    "WebSocketAndTopics.RetainedAndLiveTopic"
    "WebSocketAndTopics.TopicSubscribersWithoutThread"
    "WebSocketAndTopics.SlowRouteLearned"
    "WebSocketAndTopics.EconomyProfileAndJobs"
    "WebSocketAndTopics.SseLanesOrderAndAll"
    "WebSocketAndTopics.SseLanesSubscribersLeave"
    "WebSocketAndTopics.SseLanesTwoPublishers"
    "WebSocketAndTopics.SseFewSubscribersWithoutLane"
    "Reactor.EchoInOrder"
    "Reactor.ConnectionsWithoutThread"
    "Reactor.PauseAndResume"
    "Reactor.ClientThatDoesNotReadIsDropped"
    "Reactor.ClosesIdle"
    "Reactor.InlineWithOneClient"
    "Reactor.ParallelUnderContention"
    "Reactor.LightContentionStaysInReactor"
    "Reactor.ManyClientsUseThePool"
    "Reactor.LaneOnDemandAndReuse"
    "Reactor.IdleDoesNotWake"
    "Reactor.SendsFile"
    "Reactor.SendsFileToStalledClient"
    "Reactor.ConcurrentFiles"
    "HttpParser.OneByteChunks"
    "HttpParser.PipeliningInOrder"
    "HttpParser.LargeBodyGoesToDisk"
    "HttpParser.LargeBodyInMemory"
    "HttpParser.BodySaveMovesTheFile"
    "HttpParser.LimitsAndErrors"
    "HttpParser.DestroyMidwayDeletesTemporary"
    "NetworkServer.PollWake"
    "NetworkServer.PollReadAndDisarm"
    "NetworkServer.PollWriteAndMany"
    "StaticFiles.StaticFileRange"
    "StaticFiles.StaticFileConditional"
    "Pipeline.WebmRoundtripVp9"
    "Pipeline.WebmRoundtripAv1"
    "Pipeline.GatewayDashVp9"
    "Pipeline.GatewayHlsH264"
    "Pipeline.GatewayMemoryDoesNotGrow"
    "Video.TimesRegularFile"
    "Video.TimesCutFile"
    "Video.TimesLateAudio"
    "Video.Mp4CopyWithBFrames"
    "Video.HlsCopyStartsAtZero"
    "Video.HlsCutReencodes"
    "Video.HlsLateAudioGetsSilence"
    "Video.DashLateAudioAnd2997"
    "Video.Manifests2997"
    "Video.HlsH265InitAndCodec"
    "Video.H264CodecPerResolution"
    "Video.SessionKeepsFormats"
    "Video.HlsLastSegmentIsNotTiny"
    "Video.HlsCutCopyTellsToStartLater"
    "Video.HlsCutOnlyFirstGroup"
    "Video.HlsTargetCoversLongSegment"
    "Video.DashVp9LastSegmentIsNotTiny"
    "Video.HlsCutOnlyFirstGroupH265"
    "Video.DecodesH265WithBFrames"
    "Video.DecodesVp8"
    "Video.Vp8StartsAtKeyframe"
    "Video.DamagedVp8"
    "Video.WebmVp8"
    "Video.HlsTimescale90000"
    "Video.HlsSegmentOnTarget"
    "Video.CompositionOfTwoSources"
    "Video.DashAv1SegmentsFollowTheTarget"
    "Video.DefaultUsesAFormatEveryoneAccepts"
    "Video.CutFileWholeTimeline"
    "Video.HlsH265SegmentsFollowTheTarget"
    "Video.HlsCutH265BFramesCleanSplice"
    "Orchestration.LadderFitsTheSource"
    "Orchestration.SourcePlan"
    "Orchestration.HlsRecordsResultInSession"
    "Orchestration.CancelDoesNotPublish"
    "Orchestration.OnePerSessionAndMissingSource"
    "Orchestration.SingleFile"
    "Orchestration.FolderReadyForNewSource"
    "BadMp4.Truncated"
    "BadMp4.Corrupted"
    "BadMp4.FailedReadBecomesError"
    "Memory.DashVp9DoesNotKeepTheWholeSource"
    "Recording.FullDiskDoesNotPublish"
    "Recording.RealFileSizeLimit"
    "Recording.ReceivedFramesMp4"
    "Recording.ReceivedFramesHls"
    "Recording.ReceivedFramesCases"
    "Recording.ContinuousPartsWithoutGap"
    "Recording.ContinuousResolutionChange" "Recording.ResolutionChangesOneFile"
    "Output.TrackWithoutEncoderDoesNotPublish"
    "SseJson.TextWithQuotesAndControls"
    "SseJson.LongTextDoesNotCrash"
    "Orchestration.DeleteWaitsForTheJob"
    "Orchestration.TwoIndependentLibraries"
    "Session.ConcurrentEditsKeepEveryField"
    "Session.ReadDuringWriteSeesTheWholeFile"
    "Session.CrashedJobComesBackAsError"
    "Orchestration.ShutdownCancelsAndWaitsForJobs"
    "Output.BandwidthCoversThePeak"
    "Output.DashBandwidthCoversThePeak"
    "Large.Mp4Above4GB"
    "Ladder.FromTheSourceBitrate"
    "Ladder.DefaultResolutionsAndOriginal"
    "Ladder.Source4K"
    "Ladder.FactorPerCodec"
    "Ladder.PortraitVideo"
    "Memory.DashVp9Above1080pKeepsNoSegments"
    "Aac.RoundTripLc"
    "Aac.RoundTripHe"
    "Audio.TwoRenditionsInTheHlsLadder"
    "Audio.InSyncWithTheVideo"
    "Audio.CopiesWhenItFits"
    "Audio.TwoRenditionsInDash"
    "Audio.SourceWithOtherAudioWarns"
    "Audio.HlsCutDoesNotDependOnVideoLatency"
    "Audio.UploadWebmVp9OpusBecomesHls"
    "Audio.UploadWebmVp8WithoutAudio"
    "Audio.BadWebmUploadRefused"
    "Audio.OpusRoundTrip"
    "Audio.RecordingWithOpusBecomesAac"
    "Audio.FileOpusToWebRtc"
    "Bench.H264Threads"
    "Bench.AllCodecs"
    "Bench.Sweep"
    "Plugins.IsLoaded"
    "Plugins.UsesTheHostPool"
    "Plugins.NotUnloadedWhileInUse"
    "Plugins.UnloadAndReload"
    "Plugins.FirstUseTogether"
    "Plugins.CodecCopiedLater"
    "Plugins.BlockedCodec"
    "Plugins.ManyUsesAndOwners"
    "Plugins.UnloadBesideOpenings"
    "Plugins.EveryModuleUnloads"
    "Plugins.AacComesFromTheRegistry"
    "GatewayMatrix.AlternateCodec"
    "GatewayMatrix.AlternateResolutionAndFps"
    "GatewayMatrix.AlternateInput"
    "Codecs.RoundTripH264"
    "Codecs.RoundTripH265"
    "Codecs.RoundTripVp9"
    "Codecs.RoundTripAv1"
    "Codecs.RequestedKeyframeH264"
    "Codecs.RequestedKeyframeH265"
    "Codecs.RequestedKeyframeVp9"
    "Codecs.RequestedKeyframeAv1"
    "Codecs.RequestedKeyframeH264Hw"
    "Codecs.RateChangeH264"
    "Codecs.RateChangeH264Hw"
    "Codecs.LiveRateH264"
    "Codecs.OpenCloseHwInThreadsH264"
    "Codecs.RequestedKeyframeH265Hw"
    "RealtimeVideo.ContractsSessionAndDirections"
    "RealtimeVideo.ContractsZeroTranscode"
    "RealtimeVideo.ContractsDataChannelSync"
    "RealtimeVideo.CameraCaptureCycleAndDrop"
    "RealtimeVideo.SfuRoomsAndRoles"
    "RealtimeVideo.SfuAutomaticRecoveryBackoff"
    "RealtimeVideo.SfuFixedSlotsAndCallerConnection"
    "RealtimeVideo.SfuBackoffWithoutOverflowAndJitter"
    "RealtimeVideo.AdaptiveQualityHysteresis"
    "RealtimeVideo.SimulcastAndSvcLayerSelection"
    "RealtimeVideo.DataChannelTimelineSync"
    "RealtimeVideo.AutomaticAdmissionAndModeration"
    "RealtimeVideo.ContractsSessionTransitions"
    "RealtimeVideo.ContractsProfileAndLevel"
    "RealtimeVideo.ContractsRepackagingAndSps"
    "RealtimeVideo.CameraQueueAcrossThreads"
    "RealtimeVideo.QualityHighRttAndBranches"
    "RealtimeVideo.SimulcastAnnouncedLayersAndSwitch"
    "RealtimeVideo.DataChannelFullQueueAndSingleDelivery"
    "RealtimeVideo.AdmissionSlotsKickedAndDemoted"
    "RealtimeVideo.SfuRouterForwardsAndModerates"
    "RealtimeVideo.FileMetadataOnTimeline"
    "RealtimeVideo.RoomCoordinatorLifecycle"
    "RealtimeVideo.AttachAndDetach"
    "RealtimeVideo.ConfigFromCallerNotEnvironment"
    "Codecs.EncodesOpus"
    "Defaults.BitrateByCodecSizeAndRate"
    "Defaults.ProfileInheritsAndLimits"
    "Defaults.RawSourceBecomesMp4H264"
    "Defaults.FileIsCopiedOrReduced"
    "Defaults.CameraModeChoice"
    "Defaults.CameraModeRequested"
    "Defaults.EncoderOrder"
    "Defaults.LiveSettings"
    "Defaults.CameraJpeg"
    "Disk.SpaceOfAFolder"
    "Disk.OrphanTemporariesRemoved"
    "Disk.BodyRefusedWithoutSpace"
    "Disk.GuardMinimumFree"
    "Disk.LibraryLimit"
    "Ipc.FramingRoundTrip"
    "Ipc.PeerGone"
    "Ipc.StalledReaderDoesNotBlock"
    "Supervisor.StartsAndStops"
    "Supervisor.RestartOnCrash"
    "Supervisor.RestartOnHang"
    "Supervisor.DiesWithServer"
    "Supervisor.MissingExecutable"
    "Supervisor.IncidentFiles"
    "Supervisor.LeavesRecord"
    "MediaLink.SameOutputInBothModes"
    "MediaLink.Orders"
    "MediaLink.RecordsAndDecodes"
    "MediaLink.ReopensAfterFall"
    "MediaLink.Camera"
    "MediaLink.NothingLeft"
    "MediaLink.StuckSource"
    "MediaLink.RecordingContinues"
    "MediaLink.IncidentTellsSessions"
    "MediaLink.EncoderFails" "MediaLink.CloseWhileListing" "MediaLink.RemovesACodec" "MediaLink.DefaultCodecFromTheStart" "MediaLink.RemovesAStuckCodec"
    "Prepare.StartsOverAfterFall"
    "Prepare.CrashLimit"
    "Prepare.ReadsFilesAndDevices"
    "Prepare.LiveStartsOver" "Prepare.EndedByRemoval"
    "Camera.OneCaptureForAll"
    "Camera.LateReader"
    "Camera.StartsAtKeyFrame"
    "Camera.ReplacedWhenItStops"
    "Camera.OpenAndCloseInThreads"
    "Live.PlaylistAfterRestart"
    "Rtp.ContinuityAcrossRestart"
    "Hardware.HardwareEncoderH264"
    "Hardware.DecodesWhatTheEncoderProduced"
    "Hardware.LiveRealCamera"
    "Live.StreamWithTestSource"
    "Live.StopAndSwitchRepeatedly"
    "Live.RefusesWrongRequests")
  add_test(NAME ${case_name} COMMAND unittests ${case_name})
  set_tests_properties(${case_name} PROPERTIES SKIP_RETURN_CODE 77)   # pulado aparece como Skipped, nao Passed
endforeach()

# ---- modulos auxiliares dos testes de instancia unica ----------------------
#  compartilhado: consome a MESMA biblioteca do host (o caso correto)
#  duplicado    : compila o xplatbase DENTRO dele, de proposito, para provocar a segunda
#                 instancia -- e o unico jeito de provar que o detector acusa
add_library(mod_shared SHARED test/unittests/mod_shared.c)
target_link_libraries(mod_shared PRIVATE xplatbase)
set_target_properties(mod_shared PROPERTIES C_VISIBILITY_PRESET hidden)
app_compat(mod_shared)

add_library(mod_duplicate SHARED test/unittests/mod_duplicate.c ${XPLATBASE_SOURCES})
target_include_directories(mod_duplicate PRIVATE ${XPLATBASE_DIR}/src ${XPLATBASE_DIR}/include)
target_link_libraries(mod_duplicate PRIVATE Threads::Threads m ${CMAKE_DL_LIBS})
set_target_properties(mod_duplicate PROPERTIES C_VISIBILITY_PRESET hidden)
# Sem o app_compat aqui: o -include do msvc_compat.h entra ANTES do _GNU_SOURCE que o
# xplat_instance.c define, e ai o dladdr/Dl_info some. Estas fontes sao do xplatbase e nao
# precisam dos apelidos do MSVC.
target_compile_definitions(mod_duplicate PRIVATE _GNU_SOURCE)

add_dependencies(unittests mod_shared mod_duplicate appserver-media
                 codec_h264 codec_h265 codec_vp9 codec_av1 codec_opus codec_aac)

foreach(case_name
    "InstanceAcrossModules.SharedModuleUsesTheSamePool"
    "InstanceAcrossModules.SharedModuleSameThreads"
    "InstanceAcrossModules.ModuleUsesTheSameTaskPool"
    "InstanceAcrossModules.DuplicateIsReported"
    "InstanceAcrossModules.HostSeesTheSecondInstance"
    "MemoryLog.GrowthWarnsOnlyWhenTheFloorStaysUp"
    "MemoryLog.LinesOfASinkCarryTheMemory"
    "InstanceAcrossModules.LoadUnloadCycle")
  add_test(NAME ${case_name} COMMAND unittests ${case_name})
  set_tests_properties(${case_name} PROPERTIES SKIP_RETURN_CODE 77)   # pulado aparece como Skipped, nao Passed
endforeach()

# ---- servidor inteiro: rotas e tela (test/server; RELEASE.html, item 2.4.3) ---------------
#  Sobem uma copia do appservertester numa pasta de trabalho propria, com fontes geradas pelo
#  prepbench --generate. O de tela precisa de Edge ou Chrome; sem navegador ele sai com 77 (Skipped).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME Tools.WebSocketCdp COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_SOURCE_DIR}/test/server/test_ws_cdp.py)
  add_test(NAME Tools.CutSource COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_SOURCE_DIR}/test/server/test_cut_source.py)
  add_test(NAME Server.Routes COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/test/server/routes.py
           --bin ${CMAKE_BINARY_DIR} --workdir ${CMAKE_BINARY_DIR}/server_routes --port 1311)
  add_test(NAME Server.Screen COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/test/server/screen.py
           --bin ${CMAKE_BINARY_DIR} --workdir ${CMAKE_BINARY_DIR}/server_screen --port 1312)
  # sobem servidores: uma de cada vez, e sozinhas se o ctest rodar com -j
  set_tests_properties(Server.Routes Server.Screen PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900 RUN_SERIAL TRUE)
  add_dependencies(unittests appservertester prepbench)
endif()

# Encerramento global isolado: nao invalida fixtures da suite no mesmo processo.
add_executable(lifecycle_probe test/unittests/test_lifecycle.c test/unittests/ctest_core.c)
target_compile_definitions(lifecycle_probe PRIVATE APPSERVER_LIFECYCLE_PROBE)
target_link_libraries(lifecycle_probe PRIVATE httpserver)
app_compat(lifecycle_probe)
add_test(NAME Lifecycle.ShutdownGlobal COMMAND lifecycle_probe)

# ============================================================================
#  WebRtc: implementacao propria do WebRTC em C (docs/webrtc.html).
#  Usa o alvo xplatbase acima; os testes viram casos WebRtc.<Grupo>.<Nome> no CTest.
#  Tambem compila sozinho (inclusive ARM64): ver Core/WebRtc/CMakeLists.txt.
# ============================================================================
add_subdirectory(Core/WebRtc)

# 8.11: o UBSan so no codigo do projeto (ver APP_SANITIZAR no comeco)
if(APP_SANITIZE)
  foreach(tgt xplatbase yason httpserver appserver_lib mediagateway appservertester unittests)
    if(TARGET ${tgt})
      target_compile_options(${tgt} PRIVATE $<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=undefined> $<$<COMPILE_LANGUAGE:C,CXX>:-fno-sanitize-recover=undefined>)
    endif()
  endforeach()
endif()
