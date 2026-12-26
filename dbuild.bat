@echo off
rem One-command engine build in Docker (Windows). Forwards args to dbuild.ps1.
rem   dbuild.bat            build all engines
rem   dbuild.bat godot4     build only godot4
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0dbuild.ps1" %*
