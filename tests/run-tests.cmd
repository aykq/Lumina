@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 2
cd /d "%~dp0"
if exist build rmdir /s /q build
mkdir build
set "SRC=..\LuminaCpp\src"
set "FLAGS=/nologo /std:c++latest /utf-8 /EHsc /W0 /MD /DUNICODE /D_UNICODE /D_WINDOWS /I. /I%SRC% /Fo:build\\"
set "VCPKG=..\LuminaCpp\vcpkg_installed\x64-windows-static-md\x64-windows-static-md"
set "LIBS=user32.lib gdi32.lib ole32.lib oleaut32.lib advapi32.lib shell32.lib shlwapi.lib windowscodecs.lib"
set RC=0

cl %FLAGS% /Fe:build\navigator.exe navigator_test.cpp %SRC%\FolderNavigator.cpp /link %LIBS% || exit /b 2
cl %FLAGS% /Fe:build\app.exe app_test.cpp %SRC%\FolderNavigator.cpp /link %LIBS% || exit /b 2
pwsh -NoProfile -File extract_decoder.ps1 -Source "%~dp0%SRC%\ImageDecoder.cpp" -Out "%~dp0build\decoder_extract.inc" || exit /b 2
cl %FLAGS% /Ifakes /Ibuild /I%VCPKG%\include /Fe:build\codec.exe codec_test.cpp /link %LIBS% %VCPKG%\lib\jpeg.lib || exit /b 2

for %%t in (navigator app codec) do (
    echo ===== %%t
    build\%%t.exe || set RC=1
)
exit /b %RC%
