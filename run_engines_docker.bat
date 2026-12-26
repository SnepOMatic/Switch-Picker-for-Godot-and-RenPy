@echo off
rem Thin wrapper so you can double-click / run from cmd. Forwards all args to the
rem PowerShell script. Examples:
rem   run_engines_docker.bat my-devkitpro:latest
rem   run_engines_docker.bat my-devkitpro:latest godot4
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_engines_docker.ps1" %*
