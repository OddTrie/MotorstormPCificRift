@echo off
call "%~dp0vsenv.cmd" || exit /b 1
cmake -S "%~dp0.." -B "%~dp0..\build" -UPORT_SPU_HOT_O3
if errorlevel 1 exit /b 1
