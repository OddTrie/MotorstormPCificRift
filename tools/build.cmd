@echo off
rem Builds the port inside the VS x64 env. Limited jobs: lifted TUs are ~148k lines each.
rem Two ninja processes on one build tree corrupt build\.ninja_deps (duplicate path ids), after which
rem every build recompiles all ~425 steps. Refuse to start while another ninja is running.
tasklist /fi "imagename eq ninja.exe" 2>nul | "%SystemRoot%\System32\find.exe" /i "ninja.exe" >nul && (echo build.cmd: another ninja.exe is running; wait for it to finish& exit /b 1)
call "%~dp0vsenv.cmd" || exit /b 1
rem Cut off a corrupt .ninja_deps tail that ninja itself fails to recover from (see ninja_deps_check.py).
rem Not the Store's python.exe alias in WindowsApps: it only prints how to install Python.
set "PY="
for /f "delims=" %%p in ('where python 2^>nul ^| findstr /v /i /c:"WindowsApps"') do if not defined PY set "PY=%%p"
if not defined PY if exist "%~dp0python\python.exe" set "PY=%~dp0python\python.exe"
if defined PY "%PY%" -I "%~dp0ninja_deps_check.py" "%~dp0..\build"
rem The speed profile ships as text (installer\common\game.proftext); an indexed .profdata from a
rem newer LLVM cannot be read by an older clang. Write it with the llvm-profdata next to the
rem compiler this build folder was configured with (which may not be the newest VS), whenever it
rem is missing (Setup deletes it on every update).
set "PROFTXT=%~dp0..\installer\common\game.proftext"
set "PROFDAT=%~dp0..\installer\common\game.profdata"
set "CC="
if exist "%~dp0..\build\CMakeCache.txt" for /f "tokens=2 delims==" %%c in ('findstr /b /c:"CMAKE_C_COMPILER:" "%~dp0..\build\CMakeCache.txt"') do set "CC=%%c"
if exist "%PROFTXT%" if not exist "%PROFDAT%" if defined CC for %%c in ("%CC%") do (
  "%%~dpcllvm-profdata.exe" merge "%PROFTXT%" -o "%PROFDAT%" || echo build.cmd: could not convert the speed profile
)
rem Files dated in the future (a zip unpacked west of where it was made, or copied from a PC whose
rem clock is ahead) make ninja regenerate build.ninja forever: "still dirty after 100 tries".
powershell -NoProfile -ExecutionPolicy Bypass -Command "$n=Get-Date; Get-ChildItem -LiteralPath '%~dp0..' -Recurse -File -Force -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -gt $n } | ForEach-Object { try { $_.LastWriteTime = $n } catch {} }"
rem Optional 2nd arg: one target, e.g. "build.cmd 4 MotorStormPR" (the launcher uses this).
set "TGT="
if not "%~2"=="" set "TGT=--target %~2"
cmake --build "%~dp0..\build" -j %1 %TGT% -- -k 0
