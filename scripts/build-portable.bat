@echo off
rem Builds only the portable x64 version, without 7-Zip or WiX.
rem Usage: scripts\build-portable.bat <Qt msvc2022_64 directory> <jom.exe> [clean]
setlocal
set QT=%~1
set JOM=%~2
set ROOT=%~dp0..
set BUILD=%ROOT%\build\portable-x64
set DEPLOY=%ROOT%\build\Moonlight-Dorian
set PATH=%QT%\bin;%PATH%

for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VS=%%i
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

if /i "%~3"=="clean" if exist "%BUILD%" rmdir /s /q "%BUILD%"
if not exist "%BUILD%" mkdir "%BUILD%"
lrelease -silent "%ROOT%\app\languages\qml_fr.ts" || exit /b 1
cd /d "%BUILD%" || exit /b 1
qmake "%ROOT%\moonlight-qt.pro" || exit /b 1
"%JOM%" -j 8 release || exit /b 1

if exist "%DEPLOY%" rmdir /s /q "%DEPLOY%"
mkdir "%DEPLOY%"
copy /y "%ROOT%\libs\windows\lib\x64\*.dll" "%DEPLOY%" >nul || exit /b 1
copy /y "%BUILD%\AntiHooking\release\AntiHooking.dll" "%DEPLOY%" >nul || exit /b 1
copy /y "%ROOT%\app\SDL_GameControllerDB\gamecontrollerdb.txt" "%DEPLOY%" >nul || exit /b 1
copy /y "%ROOT%\LICENSE" "%DEPLOY%" >nul || exit /b 1
copy /y "%BUILD%\app\release\Moonlight.exe" "%DEPLOY%" >nul || exit /b 1
windeployqt --dir "%DEPLOY%" --release --qmldir "%ROOT%\app\gui" --no-opengl-sw --no-compiler-runtime --no-sql --no-system-d3d-compiler --no-system-dxc-compiler --skip-plugin-types qmltooling,generic --no-ffmpeg "%DEPLOY%\Moonlight.exe" >nul || exit /b 1
if exist "%DEPLOY%\icuuc.dll" del "%DEPLOY%\icuuc.dll"
for /d %%i in ("%VS%\VC\Redist\MSVC\14*") do for /d %%j in ("%%i\x64\Microsoft.VC*.CRT") do copy /y "%%j\*.dll" "%DEPLOY%" >nul
if not exist "%DEPLOY%\vcruntime140.dll" echo Missing Visual C++ runtime && exit /b 1
rem Keeps settings next to the program, apart from an installed Moonlight
echo.> "%DEPLOY%\portable.dat"
echo Portable build ready: %DEPLOY%
