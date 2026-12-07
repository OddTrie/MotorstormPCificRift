@echo off
setlocal
rem Play MotorStorm Pacific Rift. Optional: play.bat 50  (volume percent, default 100)
set "VOL=%~1"
if "%VOL%"=="" set "VOL=100"
wscript.exe //B //NoLogo "%~dp0tools\play60-hidden.vbs" "%VOL%"
