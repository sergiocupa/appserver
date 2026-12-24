# Cross-compile p/ Linux aarch64 (ARM64). Testavel via qemu-aarch64-static.
# Requer no host (WSL/Ubuntu):
#   sudo apt install gcc-aarch64-linux-gnu g++-aarch64-linux-gnu qemu-user-static
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER   aarch64-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)

# Bibliotecas de sistema do alvo (openh264, libde265, libjpeg): a pasta onde os pacotes arm64 foram
# extraidos (dpkg -x), com usr/lib/aarch64-linux-gnu dentro. Sem isto o pkg-config acharia as x64
# desta maquina, e o erro so apareceria na ligacao ("file in wrong format").
#     -DARM64_LIBS=/caminho/da/pasta
set(ARM64_LIBS "" CACHE PATH "Folder with the extracted arm64 packages")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ARM64_LIBS)
set(ENV{PKG_CONFIG_LIBDIR} "${ARM64_LIBS}/usr/lib/aarch64-linux-gnu/pkgconfig:${ARM64_LIBS}/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_SYSROOT_DIR} "${ARM64_LIBS}")
if(ARM64_LIBS)
  list(APPEND CMAKE_FIND_ROOT_PATH "${ARM64_LIBS}")
endif()

# So procura libs/headers no sysroot do alvo; programas (nasm etc.) no host.
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)

# Roda o binario aarch64 sob QEMU. O -L aponta o sysroot do cross (glibc +
# ld-linux-aarch64.so.1), senao o loader dinamico nao e encontrado.
set(CMAKE_CROSSCOMPILING_EMULATOR qemu-aarch64-static -L /usr/aarch64-linux-gnu)
