#  MIT License - Modified for Mandatory Attribution
#  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
#
#  WebRtc: implementacao propria do WebRTC em C (criptografia pela BoringSSL embutida).
#
#  Dois jeitos de usar:
#    - dentro do build da raiz (add_subdirectory(WebRtc)): reaproveita o alvo xplatbase de la;
#    - sozinho, inclusive compilacao cruzada para ARM64:
#        cmake -S WebRtc -B build-arm64 -G Ninja -DCMAKE_TOOLCHAIN_FILE=Core/WebRtc/cmake/aarch64-linux-gnu.cmake
#        cmake --build build-arm64 && ctest --test-dir build-arm64      (o ctest roda pelo qemu)
#
#  Testes: um caso do CTest por linha CASO(...) de test/cases/*.inc (mesma lista do
#  Gerenciador de Testes do Visual Studio).

cmake_minimum_required(VERSION 3.22)
project(WebRtc C CXX)

set(WRTC_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# Verificacao com AddressSanitizer + UndefinedBehaviorSanitizer (Linux): -DWRTC_SANITIZE=ON.
# A alocacao passa a ser a do sistema (base/wrtc_base.h); a contagem de blocos dos testes fica em 0.
option(WRTC_SANITIZE "AddressSanitizer + UBSan, allocation through the system malloc (for checking only)" OFF)
if(WRTC_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
  add_link_options(-fsanitize=address,undefined)
  add_compile_definitions(WRTC_SANITIZE)
endif()
# Corridas de dados entre threads (motor, pool, conexoes): -DWRTC_TSAN=ON (ThreadSanitizer; nao junto com o de cima).
option(WRTC_TSAN "ThreadSanitizer, allocation through the system malloc (for checking only)" OFF)
if(WRTC_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
  add_link_options(-fsanitize=thread)
  add_compile_definitions(WRTC_SANITIZE)
endif()
set(WRTC_BSSL ${WRTC_ROOT}/third_party/boringssl)
find_package(Threads REQUIRED)

# ---- BoringSSL da plataforma (libs prontas em third_party/boringssl/lib) ---------------------
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(WRTC_PLATFORM linux-arm64)
else()
  set(WRTC_PLATFORM linux-x64)
endif()
add_library(wrtc_bssl_crypto STATIC IMPORTED)
set_target_properties(wrtc_bssl_crypto PROPERTIES IMPORTED_LOCATION ${WRTC_BSSL}/lib/${WRTC_PLATFORM}/libcrypto.a)
add_library(wrtc_bssl_ssl STATIC IMPORTED)
set_target_properties(wrtc_bssl_ssl PROPERTIES IMPORTED_LOCATION ${WRTC_BSSL}/lib/${WRTC_PLATFORM}/libssl.a
                                               INTERFACE_LINK_LIBRARIES wrtc_bssl_crypto)

# ---- xplatbase: o da raiz, ou compilado aqui quando o WebRtc e construido sozinho ----------
#      -DWRTC_XPLATBASE=<pasta Xplatbase/Xplatbase> compila outra copia (ex.: a origem do
#      xplatbase, para testar uma correcao antes de atualizar o submodulo); -UWRTC_XPLATBASE volta.
if(NOT TARGET xplatbase)
  if(NOT WRTC_XPLATBASE)
    set(WRTC_XPLATBASE ${WRTC_ROOT}/../../Libs/xplatbase/Xplatbase/Xplatbase)
  endif()
  set(WRTC_XPLATBASE_SOURCES
    ${WRTC_XPLATBASE}/src/atomics.c          ${WRTC_XPLATBASE}/src/event_handler.c
    ${WRTC_XPLATBASE}/src/list_hander.c      ${WRTC_XPLATBASE}/src/mem_leak_watch.c
    ${WRTC_XPLATBASE}/src/memory_pool.c      ${WRTC_XPLATBASE}/src/numeric.c
    ${WRTC_XPLATBASE}/src/ring_queue.c       ${WRTC_XPLATBASE}/src/string_handler.c
    ${WRTC_XPLATBASE}/src/thread_activity_linux.c
    ${WRTC_XPLATBASE}/src/thread_handler.c   ${WRTC_XPLATBASE}/src/thread_pool.c
    ${WRTC_XPLATBASE}/src/thread_wait.c      ${WRTC_XPLATBASE}/src/xplatbase.c)
  if(EXISTS ${WRTC_XPLATBASE}/src/xplat_instance.c)
    list(APPEND WRTC_XPLATBASE_SOURCES ${WRTC_XPLATBASE}/src/xplat_instance.c)
  endif()
  add_library(xplatbase STATIC ${WRTC_XPLATBASE_SOURCES})
  target_include_directories(xplatbase PUBLIC ${WRTC_XPLATBASE}/src ${WRTC_XPLATBASE}/include)
  target_link_libraries(xplatbase PUBLIC Threads::Threads m ${CMAKE_DL_LIBS})
  target_compile_definitions(xplatbase PRIVATE _GNU_SOURCE)
  enable_testing()
endif()

# ---- bibliotecas (pasta = camada; regra no teste Arquitetura) --------------------------------
#  wrtc_client (6.7): a sessao direta e o que ela usa, sem as camadas do WebRTC (nem o motor DTLS
#  da crypto/); e o que o app liga. webrtc: as camadas do WebRTC por cima dela.
set(WRTC_CLIENT_LAYERS base crypto rtp srtp media engine direct)
set(WRTC_WEBRTC_LAYERS stun sdp sctp turn dtls datachannel ice connection)
set(WRTC_CLIENT_SOURCES "")
foreach(layer ${WRTC_CLIENT_LAYERS})
  file(GLOB_RECURSE srcs CONFIGURE_DEPENDS ${WRTC_ROOT}/${layer}/*.c)
  list(APPEND WRTC_CLIENT_SOURCES ${srcs})
endforeach()
list(REMOVE_ITEM WRTC_CLIENT_SOURCES ${WRTC_ROOT}/crypto/wrtc_dtls_engine.c)
set(WRTC_SOURCES ${WRTC_ROOT}/crypto/wrtc_dtls_engine.c)
foreach(layer ${WRTC_WEBRTC_LAYERS})
  file(GLOB_RECURSE srcs CONFIGURE_DEPENDS ${WRTC_ROOT}/${layer}/*.c)
  list(APPEND WRTC_SOURCES ${srcs})
endforeach()

add_library(wrtc_client STATIC ${WRTC_CLIENT_SOURCES})
target_include_directories(wrtc_client PUBLIC ${WRTC_ROOT})
target_include_directories(wrtc_client SYSTEM PRIVATE ${WRTC_BSSL}/include)   # so crypto/ inclui (teste confere)
target_link_libraries(wrtc_client PUBLIC xplatbase wrtc_bssl_ssl Threads::Threads)
target_compile_features(wrtc_client PUBLIC c_std_11)
target_compile_options(wrtc_client PRIVATE -Wall -Wextra -Wno-unused-parameter)
set_target_properties(wrtc_client PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(webrtc STATIC ${WRTC_SOURCES})
target_include_directories(webrtc SYSTEM PRIVATE ${WRTC_BSSL}/include)
target_link_libraries(webrtc PUBLIC wrtc_client)
target_compile_options(webrtc PRIVATE -Wall -Wextra -Wno-unused-parameter)
set_target_properties(webrtc PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ---- ferramentas da sessao direta (6.7): so com a biblioteca do cliente ------------------------
#  Ligadas sem a webrtc: se algo da wrtc_client dependesse das camadas do WebRTC, o link falharia.
foreach(f direct_server direct_client stream_play)
  set(extra ${WRTC_ROOT}/test/direct_sample.c)
  if(f STREQUAL direct_client)
    list(APPEND extra ${WRTC_ROOT}/test/test_proxy_udp.c ${WRTC_ROOT}/test/radio_profiles.c)
  endif()
  add_executable(${f} ${WRTC_ROOT}/test/tools/${f}.c ${extra})
  target_include_directories(${f} PRIVATE ${WRTC_ROOT}/test)
  target_link_libraries(${f} PRIVATE wrtc_client)
  target_compile_options(${f} PRIVATE -Wall -Wextra -Wno-unused-parameter)
  set_target_properties(${f} PROPERTIES LINKER_LANGUAGE CXX)   # a BoringSSL tem partes em C++
endforeach()

# ---- testes --------------------------------------------------------------------------------
file(GLOB WRTC_TESTS CONFIGURE_DEPENDS ${WRTC_ROOT}/test/test_*.c ${WRTC_ROOT}/test/integration/test_*.c)
add_executable(webrtc_test
  ${WRTC_ROOT}/test/executor.c
  ${WRTC_ROOT}/test/run_case.c
  ${WRTC_ROOT}/../../test/unittests/ctest_core.c
  ${WRTC_TESTS})
target_include_directories(webrtc_test PRIVATE ${WRTC_ROOT}/test ${WRTC_ROOT}/../../test/unittests)
target_compile_definitions(webrtc_test PRIVATE WEBRTC_ROOT="${WRTC_ROOT}")
target_sources(webrtc_test PRIVATE ${WRTC_ROOT}/test/direct_sample.c ${WRTC_ROOT}/test/radio_profiles.c)
target_link_libraries(webrtc_test PRIVATE webrtc)
set_target_properties(webrtc_test PROPERTIES LINKER_LANGUAGE CXX)   # a BoringSSL tem partes em C++

# Dados dos testes gerados por demanda (etapa 7.2): o caso WebRtc.PrepareData roda antes de todos
# (verificacao do ambiente + geracao pelo FFmpeg). Sem Python aqui, o proprio executavel tenta no
# comeco (wrtc_test_init) e acusa em cada caso o que faltou.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME WebRtc.PrepareData COMMAND ${Python3_EXECUTABLE} ${WRTC_ROOT}/test/tools/prepare_data.py)
  set_tests_properties(WebRtc.PrepareData PROPERTIES FIXTURES_SETUP WrtcData)
endif()

# TSan: os kernels com ASLR de 32 bits (vm.mmap_rnd_bits = 32, o WSL 6.18 de 11/2026) deixam o
# mapa de memoria fora do que o ThreadSanitizer espera ("unexpected memory mapping", cada caso cai
# em 0,02 s). Os casos rodam sem o ASLR (setarch -R), o que nao muda nada do que se verifica.
set(WRTC_LAUNCHER "")
if(WRTC_TSAN)
  find_program(WRTC_SETARCH setarch)
  if(WRTC_SETARCH)
    set(WRTC_LAUNCHER ${WRTC_SETARCH} ${CMAKE_SYSTEM_PROCESSOR} -R)
  endif()
endif()

file(GLOB WRTC_LISTS CONFIGURE_DEPENDS ${WRTC_ROOT}/test/cases/*.inc)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${WRTC_LISTS})
foreach(lst ${WRTC_LISTS})
  file(STRINGS ${lst} lines REGEX "^CASE(_LONG)?\\(")
  foreach(line ${lines})
    string(REGEX REPLACE "^CASE(_LONG)?\\(([A-Za-z0-9_]+), *([A-Za-z0-9_]+),.*$" "\\2.\\3" case_name "${line}")
    if(WRTC_LAUNCHER)
      add_test(NAME WebRtc.${case_name} COMMAND ${WRTC_LAUNCHER} $<TARGET_FILE:webrtc_test> ${case_name})
    else()
      add_test(NAME WebRtc.${case_name} COMMAND webrtc_test ${case_name})   # o nome do alvo: o emulador do arm64 entra na frente
    endif()
    set_tests_properties(WebRtc.${case_name} PROPERTIES SKIP_RETURN_CODE 77 FIXTURES_REQUIRED WrtcData)
    # caso longo (4.13): rotulo 'longo'; 'ctest -LE longo' deixa de fora
    if(line MATCHES "^CASE_LONG")
      set_tests_properties(WebRtc.${case_name} PROPERTIES LABELS long)
    endif()
  endforeach()
endforeach()
