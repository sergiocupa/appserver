@echo off
setlocal
set ROOT=E:\git\appserver
set VS=C:\Program Files\Microsoft Visual Studio\18\Community
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if not exist "%ROOT%\Core\MediaGateway\x64\Release\MediaGateway.lib" (
  "%VS%\MSBuild\Current\Bin\amd64\MSBuild.exe" "%ROOT%\Core\MediaGateway\MediaGateway.vcxproj" /m:4 /nologo /v:minimal /p:Configuration=Release /p:Platform=x64 /p:SolutionDir="%ROOT%\"
  if errorlevel 1 exit /b 1
)
if not exist "%ROOT%\x64\Release\codec_h264_plugin.dll" (
  "%VS%\MSBuild\Current\Bin\amd64\MSBuild.exe" "%ROOT%\Core\codecs\codec_h264_plugin.vcxproj" /m:4 /nologo /v:minimal /p:Configuration=Release /p:Platform=x64 /p:SolutionDir="%ROOT%\"
  if errorlevel 1 exit /b 1
)
set XP=%ROOT%\Libs\xplatbase\Xplatbase\Xplatbase
set OUTDIR=%ROOT%\x64\Release\tools
cl /nologo /O2 /MD /W4 /DXPLATBASE_USE_SHARED /D_CRT_SECURE_NO_WARNINGS ^
 /I"%ROOT%\Core/WebRtc" /I"%ROOT%\Core\MediaGateway\media\process" /I"%ROOT%\Core\MediaGateway\media\base" /I"%ROOT%\Core\codecs\media" ^
 /external:I"%XP%\include" /external:I"%XP%\src" /external:W0 ^
 "%ROOT%\Core\WebRtc\test\tools\decode_video.c" /Fo"%OUTDIR%\decode_video.obj" /Fe"%OUTDIR%\decode_video.exe" ^
 /link "%ROOT%\Core\MediaGateway\x64\Release\MediaGateway.lib" ^
 "%ROOT%\Core\codecs\x64\Release\codec_core.lib" "%ROOT%\Core\codecs\x64\Release\codec_hw.lib" ^
 "%ROOT%\Core\codecs\openh264\openh264.lib" "%ROOT%\Core\codecs\libde265\de265.lib" ^
 "%XP%\x64\Release\dll\Xplatbase.lib" ws2_32.lib advapi32.lib bcrypt.lib ^
 mfplat.lib mf.lib mfreadwrite.lib mfuuid.lib ole32.lib
if errorlevel 1 exit /b 1
rem os plugins de decode do MediaGateway (4.6: H.265, VP9 e AV1 alem do H.264)
for %%p in (codec_h264_plugin codec_h265_plugin codec_vp9_plugin codec_av1_plugin libde265) do (
  if exist "%ROOT%\x64\Release\%%p.dll" copy /y "%ROOT%\x64\Release\%%p.dll" "%OUTDIR%\" >nul
)
if not exist "%OUTDIR%\codec_h264_plugin.dll" exit /b 1
copy /y "%ROOT%\Core\codecs\openh264\openh264.dll" "%OUTDIR%\" >nul
if errorlevel 1 exit /b 1
cl /nologo /O2 /MD /W4 /DXPLATBASE_USE_SHARED /D_CRT_SECURE_NO_WARNINGS ^
 /I"%ROOT%\Core/WebRtc" /I"%ROOT%\Core\codecs\opus\include" ^
 /external:I"%XP%\include" /external:I"%XP%\src" /external:W0 ^
 "%ROOT%\Core\WebRtc\test\tools\decode_audio.c" /Fo"%OUTDIR%\decode_audio.obj" /Fe"%OUTDIR%\decode_audio.exe" ^
 /link "%ROOT%\Core\codecs\x64\Release\libopus.lib" "%XP%\x64\Release\dll\Xplatbase.lib"
if errorlevel 1 exit /b 1
exit /b 0
