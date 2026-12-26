@echo off
rem prebuild_shaders.bat - compile Godot 4 games' shaders for the Switch on this PC.
rem Drag one or more games (.pck, .apk, .zip, .exe) onto this file, or run:
rem   prebuild_shaders.bat [--play] [--no-game] [--out DIR] game.zip ...
rem Runs prebuild_shaders.sh in WSL; see that file for the options and what you need.
rem The zips land in prebuilt_shaders\ next to this file (unless --out is given).
setlocal
pushd "%~dp0"
if "%~1"=="" (
  wsl.exe -e bash ./prebuild_shaders.sh --help
  goto :done
)
wsl.exe -e bash ./prebuild_shaders.sh %*
:done
popd
echo.
pause
