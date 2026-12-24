@echo off
rem  MIT License - Modified for Mandatory Attribution
rem  Copyright(c) 2026 Sergio Paludo - github.com/sergiocupa
rem
rem  Compila o WebRtc e os testes (Debug e Release) e roda todos pelo vstest, como o
rem  Gerenciador de Testes do Visual Studio faria. Saida 0 so se tudo passar.
rem
rem  uso: run_windows.bat [Debug|Release]   (padrao: as duas; filtro em WEBRTC_FILTER)

setlocal
rem Raiz do repositorio sem barra no fim; na linha de comando vai com "\\" (uma barra antes
rem de aspas escaparia a aspa).
pushd "%~dp0..\..\.."
set ROOT=%CD%
popd
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do set VS=%%i
set MSB=%VS%\MSBuild\Current\Bin\amd64\MSBuild.exe
set VST=%VS%\Common7\IDE\Extensions\TestPlatform\vstest.console.exe
set CFGS=%1
if "%CFGS%"=="" set CFGS=Debug Release
set RC=0
rem WEBRTC_FILTER: filtro do vstest (ex.: "FullyQualifiedName!~Interop" tira os casos com o Chrome)
rem Casos longos (4.13: a 4.10 de 60 min e a matriz de ~10 min) ficam de fora, a nao ser com
rem WEBRTC_LONG=1 -- e ai com a maquina livre (as medidas de tempo mudam com carga, A6).
set FILTER="/TestCaseFilter:TestCategory!=Long"
if "%WEBRTC_LONG%"=="1" set FILTER=
if defined WEBRTC_FILTER set FILTER="/TestCaseFilter:%WEBRTC_FILTER%"

rem Antes de qualquer coisa: verificacao do ambiente e dados gerados por demanda (etapa 7.2)
python "%~dp0tools\prepare_data.py"
if errorlevel 1 (echo == environment check failed: nothing runs & exit /b 1)

for %%c in (%CFGS%) do (
  echo == %%c
  "%MSB%" "%~dp0webrtc_test.vcxproj" /m:4 /nologo /v:minimal /p:Configuration=%%c /p:Platform=x64 "/p:SolutionDir=%ROOT%\\" > "%TEMP%\webrtc_build_%%c.log" 2>&1
  if errorlevel 1 (
    findstr /i /c:"error" "%TEMP%\webrtc_build_%%c.log"
    set RC=1
  ) else (
    findstr /i /r /c:"warning C" "%TEMP%\webrtc_build_%%c.log" | findstr /v /i "xplatbase"
    if exist "%TEMP%\webrtc_trx_%%c" rmdir /s /q "%TEMP%\webrtc_trx_%%c"
    "%VST%" "%ROOT%\x64\%%c\tests\webrtc_test.dll" /Platform:x64 %FILTER% "/logger:trx;LogFileName=webrtc_%%c.trx" "/ResultsDirectory:%TEMP%\webrtc_trx_%%c" >"%TEMP%\webrtc_test_%%c.log" 2>&1
    if errorlevel 1 set RC=1
    findstr /r /c:"Com falha" /c:"Mensagem" /c:"Total de testes" /c:"Aprovados:" /c:"Com falha:" /c:"Ignorado" "%TEMP%\webrtc_test_%%c.log"
    rem achado A2: o Visual Studio mostra pulado como Aprovado; o resumo separa os dois pelo .trx
    python "%~dp0tools\summary_vstest.py" "%TEMP%\webrtc_trx_%%c\webrtc_%%c.trx"
  )
)
echo == exit %RC%
exit /b %RC%
