@echo off
rem  MIT License - Modified for Mandatory Attribution
rem  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
rem
rem  Compila a biblioteca do cliente (wrtc_client.lib, 6.7) e as ferramentas da sessao direta
rem  (direct_server.exe e direct_client.exe), Release, ligadas SO com a wrtc_client: se algo
rem  dela dependesse das camadas do WebRTC, o link falharia. Saida em x64\Release\tools\,
rem  com o Xplatbase.dll ao lado. Escreve o tamanho de cada binario.

setlocal enabledelayedexpansion
pushd "%~dp0..\..\..\.."
set ROOT=%CD%
popd
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set VS=%%i
set MSB=%VS%\MSBuild\Current\Bin\amd64\MSBuild.exe
"%MSB%" "%ROOT%\Core\WebRtc\wrtc_client.vcxproj" /m:4 /nologo /v:minimal /p:Configuration=Release /p:Platform=x64 > "%TEMP%\wrtc_client_build.log" 2>&1
if errorlevel 1 (findstr /i /c:"error" "%TEMP%\wrtc_client_build.log" & exit /b 1)
findstr /i /r /c:"warning C" "%TEMP%\wrtc_client_build.log" | findstr /v /i "xplatbase"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
where cl >nul 2>nul || (echo cl not found & exit /b 1)
set XP=%ROOT%\Libs\xplatbase\Xplatbase\Xplatbase
set OUTDIR=%ROOT%\x64\Release\tools
if not exist "%OUTDIR%" mkdir "%OUTDIR%"
set EXTRA_direct_client="%~dp0..\test_proxy_udp.c" "%~dp0..\radio_profiles.c"
for %%f in (direct_server direct_client stream_play) do (
  call set EXTRA=%%EXTRA_%%f%%
  cl /nologo /O2 /MD /W4 /wd4201 /wd4324 /DXPLATBASE_USE_SHARED /D_CRT_SECURE_NO_WARNINGS ^
     /I"%ROOT%\Core/WebRtc" /I"%~dp0.." /external:I"%XP%\include" /external:I"%XP%\src" /external:W0 ^
     "%~dp0%%f.c" "%~dp0..\direct_sample.c" !EXTRA! /Fo"%OUTDIR%\\" /Fe"%OUTDIR%\%%f.exe" ^
     /link "%ROOT%\Core\WebRtc\x64\Release\client\wrtc_client.lib" "%XP%\x64\Release\dll\Xplatbase.lib" ws2_32.lib advapi32.lib bcrypt.lib psapi.lib
  if errorlevel 1 exit /b 1
  for %%t in ("%OUTDIR%\%%f.exe") do echo ok: %%f.exe, %%~zt bytes
)
copy /y "%XP%\x64\Release\dll\Xplatbase.dll" "%OUTDIR%\" >nul
for %%t in ("%OUTDIR%\Xplatbase.dll") do echo Xplatbase.dll next to it: %%~zt bytes
for %%t in ("%ROOT%\Core\WebRtc\x64\Release\client\wrtc_client.lib") do echo wrtc_client.lib: %%~zt bytes
exit /b 0
