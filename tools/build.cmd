@echo off
rem Builds the port inside the VS x64 env. Limited jobs: lifted TUs are ~148k lines each.
rem Two ninja processes on one build tree corrupt build\.ninja_deps (duplicate path ids), after which
rem every build recompiles all ~425 steps. Refuse to start while another ninja is running.
tasklist /fi "imagename eq ninja.exe" 2>nul | find /i "ninja.exe" >nul && (echo build.cmd: another ninja.exe is running; wait for it to finish& exit /b 1)
call "%~dp0vsenv.cmd" || exit /b 1
rem Cut off a corrupt .ninja_deps tail that ninja itself fails to recover from (see ninja_deps_check.py).
where python >nul 2>nul && python -I "%~dp0ninja_deps_check.py" "%~dp0..\build"
rem Optional 2nd arg: one target, e.g. "build.cmd 4 MotorStormPR" (the launcher uses this).
set "TGT="
if not "%~2"=="" set "TGT=--target %~2"
cmake --build "%~dp0..\build" -j %1 %TGT% -- -k 0
