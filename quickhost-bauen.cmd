@echo off
rem Baut Quick Host per Doppelklick. Das Fenster bleibt danach offen.
title Quick Host bauen
if exist "%~dp0quickhost-bauen.ps1" (
  powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0quickhost-bauen.ps1" -OhnePause
) else (
  echo FEHLER: quickhost-bauen.ps1 fehlt. Bitte die ZIP-Datei zuerst ganz entpacken und dann im entpackten Ordner starten.
)
echo.
pause
