@echo off
set "ARG="
if /I "%~1"=="--autostart" set "ARG=-Autostart"
if /I "%~1"=="-a" set "ARG=-Autostart"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools_install_stagedeck.ps1" %ARG%
