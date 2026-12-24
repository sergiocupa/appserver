@echo off
REM ============================================================================
REM  Preparo MANUAL dos codecs (RELEASE.html, item 2.3.6).
REM  Terceiros versionados: so constroi uma biblioteca se a .lib NAO existir.
REM  Build/Rebuild da solution nunca chama os projetos de terceiros.
REM  Wrappers/plugins nossos ficam com o build incremental do Core/MediaGateway/solution.
REM
REM  Uso: build-codecs.bat [Debug^|Release]  (sem argumento: ambas)
REM  Para atualizar deliberadamente um terceiro, use Rebuild no projeto dele.
REM  Debug dos codecs e otimizado (/O2), mantendo o CRT de Debug. Ver BUILD.md.
REM ============================================================================
setlocal
for %%R in ("%~dp0..\..") do set "CODECS_ROOT=%%~fR"
set "CODECS_CFGS=Debug Release"
if not "%~2"=="" goto :uso
if /i "%~1"=="Debug" set "CODECS_CFGS=Debug"
if /i "%~1"=="Release" set "CODECS_CFGS=Release"
if not "%~1"=="" if /i not "%~1"=="Debug" if /i not "%~1"=="Release" goto :uso

REM  Developer Prompt ou Visual Studio instalado; nao depende do PATH do usuario.
if not defined CODECS_MSBUILD (
    where msbuild >nul 2>nul
    if not errorlevel 1 set "CODECS_MSBUILD=msbuild"
)
if not defined CODECS_MSBUILD (
    for /f "usebackq delims=" %%M in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.Component.MSBuild -find MSBuild\**\Bin\MSBuild.exe`) do set "CODECS_MSBUILD=%%M"
)
if not defined CODECS_MSBUILD (
    echo ERRO: MSBuild nao encontrado. Use o Developer Command Prompt do Visual Studio.
    exit /b 1
)

for %%C in (%CODECS_CFGS%) do (
    echo ==== Preparo manual: %%C x64 ====
    call :terceiro "%CODECS_ROOT%\Core\codecs\svtav1\_vsbuild\Source\Lib\SvtAv1Enc.vcxproj" "%CODECS_ROOT%\Core\codecs\svtav1\Bin\%%C\SvtAv1Enc.lib" %%C || goto :err
    call :terceiro "%CODECS_ROOT%\Core\codecs\x265\_vsbuild\x265-static.vcxproj" "%CODECS_ROOT%\Core\codecs\x265\_vsbuild\%%C\x265-static.lib" %%C || goto :err
    call :terceiro "%CODECS_ROOT%\Core\codecs\libyuv.vcxproj" "%CODECS_ROOT%\Core\codecs\x64\%%C\libyuv.lib" %%C || goto :err
    call :terceiro "%CODECS_ROOT%\Core\codecs\libopus.vcxproj" "%CODECS_ROOT%\Core\codecs\x64\%%C\libopus.lib" %%C || goto :err
    call :terceiro "%CODECS_ROOT%\Core\codecs\libvpx.vcxproj" "%CODECS_ROOT%\Core\codecs\x64\%%C\libvpx.lib" %%C || goto :err
    call :terceiro "%CODECS_ROOT%\Core\codecs\libdav1d.vcxproj" "%CODECS_ROOT%\Core\codecs\x64\%%C\libdav1d.lib" %%C || goto :err
    call :terceiro "%CODECS_ROOT%\Core\codecs\libfdkaac.vcxproj" "%CODECS_ROOT%\Core\codecs\x64\%%C\libfdkaac.lib" %%C || goto :err
)
echo ==== OK: terceiros disponiveis; compile agora o projeto ou a solution ====
exit /b 0

:terceiro
if exist "%~2" (
    echo Reutilizando %~nx2 ^(%~3^)
    exit /b 0
)
REM  Num clone limpo os projetos CMake precisam ser regenerados para esta maquina.
if /i "%~nx1"=="SvtAv1Enc.vcxproj" if not exist "%CODECS_ROOT%\Core\codecs\svtav1\_vsbuild\CMakeCache.txt" call "%~dp0regen-codecs-cmake.bat" || exit /b 1
if /i "%~nx1"=="x265-static.vcxproj" if not exist "%CODECS_ROOT%\Core\codecs\x265\_vsbuild\CMakeCache.txt" call "%~dp0regen-codecs-cmake.bat" || exit /b 1
if not exist "%~1" (
    echo ERRO: projeto ausente: %~1
    exit /b 1
)
echo Compilando terceiro ausente: %~nx2 ^(%~3^)
call :build "%~1" %~3 || exit /b 1
if not exist "%~2" (
    echo ERRO: o projeto nao gerou %~2
    exit /b 1
)
exit /b 0

:build
REM  A barra final normal evita o escape de aspas da barra invertida; aceita espacos.
"%CODECS_MSBUILD%" "%~1" /t:Build /p:Configuration=%~2 /p:Platform=x64 "/p:SolutionDir=%CODECS_ROOT%/" /m /v:minimal /nologo
exit /b %errorlevel%

:uso
echo Uso: build-codecs.bat [Debug^|Release]
exit /b 2

:err
echo ERRO: falhou o preparo manual dos codecs.
exit /b 1
