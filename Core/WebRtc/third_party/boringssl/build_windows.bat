@echo off
rem  MIT License - Modified for Mandatory Attribution
rem  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
rem
rem  Refaz a BoringSSL embutida para Windows x64 em duas variantes, para casar com o runtime
rem  dos projetos do repositorio: Release (/MD) e Debug (/MDd; otimizada, sem simbolos).
rem  Usa CMake e Ninja do Visual Studio e o NASM de codecs\tools (assembly AES-NI etc.).
rem  Depois compila e roda a fumaca nas duas variantes.
rem
rem  uso: build_windows.bat

setlocal
set AQUI=%~dp0
set COMMIT=d3bf4795ad5b79d646cddf2fec687da5b9b502db
set SHA256=692c43fec31bb3a638859bf447a25bdd62ab240ff7b2fdb4210af10e32c6119f
set ARQ=%AQUI%_source\boringssl-d3bf4795ad5b.tar.gz
set B=%AQUI%_build
set NASM=%AQUI%..\..\..\codecs\tools\nasm.exe
if "%JOBS%"=="" set JOBS=4

for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set VS=%%i
rem O vcvars64.bat do VS 2026 chama o vswhere sem caminho e escreve "vswhere.exe nao e
rem reconhecido" no stderr, mesmo funcionando: a saida vai para nul e quem decide e o "where cl".
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
where cl >nul 2>nul
if errorlevel 1 (echo ambiente do Visual Studio nao carregou [%VS%] & exit /b 1)

echo == fonte
if not exist "%AQUI%_source" mkdir "%AQUI%_source"
if not exist "%ARQ%" curl -sSL -o "%ARQ%" https://codeload.github.com/google/boringssl/tar.gz/%COMMIT%
for /f "usebackq tokens=*" %%h in (`powershell -NoProfile -Command "(Get-FileHash -Algorithm SHA256 '%ARQ%').Hash.ToLower()"`) do set OBT=%%h
if not "%OBT%"=="%SHA256%" (echo SHA-256 nao confere: %OBT% & exit /b 1)
echo    %ARQ% (SHA-256 confere)
rem Fonte ja extraida deste commit fica: assim o ninja so recompila o que mudou.
if not exist "%B%\src\.commit-%COMMIT%" (
  if exist "%B%\src" rmdir /s /q "%B%\src"
  mkdir "%B%\src"
  tar -xzf "%ARQ%" -C "%B%\src" --strip-components=1
  if errorlevel 1 (echo tar falhou & exit /b 1)
  echo %COMMIT%> "%B%\src\.commit-%COMMIT%"
)

echo == win-x64 Release (/MD)
cmake -GNinja -S "%B%\src" -B "%B%\win-rel" -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL "-DCMAKE_ASM_NASM_COMPILER=%NASM%" > "%B%\win-rel.cmake.log" 2>&1
if errorlevel 1 (echo cmake Release falhou, ver %B%\win-rel.cmake.log & exit /b 1)
ninja -C "%B%\win-rel" -j%JOBS% crypto ssl > "%B%\win-rel.ninja.log" 2>&1
if errorlevel 1 (echo ninja Release falhou, ver %B%\win-rel.ninja.log & exit /b 1)

echo == win-x64 Debug (/MDd, otimizada)
cmake -GNinja -S "%B%\src" -B "%B%\win-dbg" -DCMAKE_BUILD_TYPE=Release -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDebugDLL "-DCMAKE_ASM_NASM_COMPILER=%NASM%" > "%B%\win-dbg.cmake.log" 2>&1
if errorlevel 1 (echo cmake Debug falhou, ver %B%\win-dbg.cmake.log & exit /b 1)
ninja -C "%B%\win-dbg" -j%JOBS% crypto ssl > "%B%\win-dbg.ninja.log" 2>&1
if errorlevel 1 (echo ninja Debug falhou, ver %B%\win-dbg.ninja.log & exit /b 1)

if not exist "%AQUI%lib\win-x64\Release" mkdir "%AQUI%lib\win-x64\Release"
if not exist "%AQUI%lib\win-x64\Debug" mkdir "%AQUI%lib\win-x64\Debug"
copy /y "%B%\win-rel\crypto.lib" "%AQUI%lib\win-x64\Release\" >nul
copy /y "%B%\win-rel\ssl.lib"    "%AQUI%lib\win-x64\Release\" >nul
copy /y "%B%\win-dbg\crypto.lib" "%AQUI%lib\win-x64\Debug\" >nul
copy /y "%B%\win-dbg\ssl.lib"    "%AQUI%lib\win-x64\Debug\" >nul
dir /-c "%AQUI%lib\win-x64\Release" "%AQUI%lib\win-x64\Debug" | findstr /i ".lib"

if not exist "%AQUI%include\openssl" (
  mkdir "%AQUI%include"
  xcopy /e /i /q "%B%\src\include\openssl" "%AQUI%include\openssl" >nul
)

echo == fumaca
set SYS=ws2_32.lib advapi32.lib bcrypt.lib
cl /nologo /O2 /MD  /W3 /I "%AQUI%include" "%AQUI%teste\fumaca.c" /Fe:"%B%\fumaca-rel.exe" /Fo:"%B%\fumaca-rel.obj" "%AQUI%lib\win-x64\Release\ssl.lib" "%AQUI%lib\win-x64\Release\crypto.lib" %SYS% >"%B%\fumaca-rel.log"
if errorlevel 1 (type "%B%\fumaca-rel.log" & exit /b 1)
cl /nologo /O2 /MDd /W3 /I "%AQUI%include" "%AQUI%teste\fumaca.c" /Fe:"%B%\fumaca-dbg.exe" /Fo:"%B%\fumaca-dbg.obj" "%AQUI%lib\win-x64\Debug\ssl.lib" "%AQUI%lib\win-x64\Debug\crypto.lib" %SYS% >"%B%\fumaca-dbg.log"
if errorlevel 1 (type "%B%\fumaca-dbg.log" & exit /b 1)
echo -- Release
"%B%\fumaca-rel.exe"
if errorlevel 1 exit /b 1
echo -- Debug
"%B%\fumaca-dbg.exe"
if errorlevel 1 exit /b 1
echo == fim
endlocal
