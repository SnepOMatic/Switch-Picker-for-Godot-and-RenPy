@echo off
setlocal
if "%DEVKITPRO%"=="" (
  echo DEVKITPRO is not set. Install devkitPro and set DEVKITPRO.
  exit /b 1
)
cd /d "%~dp0"
if exist splash.png (
  if not exist romfs\Contents mkdir romfs\Contents
  copy /Y splash.png romfs\Contents\ >nul
)
make -j8
if errorlevel 1 exit /b 1
echo.
echo Built: %CD%\game_picker.nro
echo Copy to sdmc:/switch/game_picker.nro
echo Also copy renpy_loader.nro, godot3_loader.nro and godot4_loader.nro to sdmc:/switch/
echo Place romfs assets in romfs\Contents\ (DejaVuSans.ttf, splash.png)
