@echo off
rem  MIT License - Modified for Mandatory Attribution
rem  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
rem
rem  Compila as ferramentas em C dos testes do WebRtc (Windows, Release): capture_rtp.exe (2.7),
rem  depacketize.exe (2.8), data_channel.exe (2.12) e signaling.exe (4.1). Precisa do WebRtc.lib Release (run_windows.bat ou o build da
rem  solution). Saida em x64\Release\tools\, com o Xplatbase.dll ao lado.

setlocal enabledelayedexpansion
pushd "%~dp0..\..\..\.."
set ROOT=%CD%
popd
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
where cl >nul 2>nul || (echo cl not found & exit /b 1)
set XP=%ROOT%\Libs\xplatbase\Xplatbase\Xplatbase
set OUTDIR=%ROOT%\x64\Release\tools
if not exist "%OUTDIR%" mkdir "%OUTDIR%"
rem a signaling (4.8 e 4.9) leva o proxy UDP e o servidor TURN dos testes
set EXTRA_signaling="%~dp0..\test_proxy_udp.c" "%~dp0..\test_proxy_sdp.c" "%~dp0..\radio_profiles.c" "%~dp0..\test_turn_server.c"
for %%f in (capture_rtp depacketize data_channel signaling) do (
  call set EXTRA=%%EXTRA_%%f%%
  cl /nologo /O2 /MD /W4 /wd4201 /wd4324 /DXPLATBASE_USE_SHARED /D_CRT_SECURE_NO_WARNINGS ^
     /I"%ROOT%\Core/WebRtc" /I"%~dp0.." /external:I"%XP%\include" /external:I"%XP%\src" /external:W0 ^
     "%~dp0%%f.c" !EXTRA! /Fo"%OUTDIR%\\" /Fe"%OUTDIR%\%%f.exe" ^
     /link "%ROOT%\Core\WebRtc\x64\Release\WebRtc.lib" "%XP%\x64\Release\dll\Xplatbase.lib" ws2_32.lib advapi32.lib bcrypt.lib psapi.lib
  if errorlevel 1 exit /b 1
  echo ok: %OUTDIR%\%%f.exe
)
copy /y "%XP%\x64\Release\dll\Xplatbase.dll" "%OUTDIR%\" >nul
call "%~dp0build_decoder.bat"
if errorlevel 1 exit /b 1
