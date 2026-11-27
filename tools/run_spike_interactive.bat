@echo off
chcp 65001 >nul
set EXE=%~dp0..\\build\spike\StageDeckSpike.exe
set OUTDIR=%~dp0..\\build\spike\spike_output
if not exist "%OUTDIR%" mkdir "%OUTDIR%"
del /q "%OUTDIR%\*.bmp" 2>nul
echo Running StageDeck Phase 0 Spike (Revision 3) on interactive Default desktop...
echo Extra args: %*
echo Please do NOT move the mouse for ~30 seconds while automated tests run.
echo.
"%EXE%" all %* > "%OUTDIR%\spike_interactive_log.txt" 2>&1
type "%OUTDIR%\spike_interactive_log.txt"
echo.
echo Log saved to: %OUTDIR%\spike_interactive_log.txt
if "%~1"=="" pause
