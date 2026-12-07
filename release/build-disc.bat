@echo off
rem GE007 Dreamcast: builds the disc image from your own GoldenEye 007 (USA) ROM.
rem Drag the ROM onto this file. Needs Docker Desktop. The disc goes to a folder next to the ROM.
setlocal
set VERSION=0.1.0
if "%IMAGE%"=="" set IMAGE=ghcr.io/berius129/ge007-dreamcast-builder:%VERSION%

if "%~1"=="" (
  echo Drag your GoldenEye 007 ^(USA^) ROM onto build-disc.bat.
  pause & exit /b 1
)
where docker >nul 2>nul || (
  echo Docker isn't installed. Get Docker Desktop from https://www.docker.com/products/docker-desktop/ and try again.
  pause & exit /b 1
)
docker info >nul 2>nul || (
  echo Docker isn't running. Start Docker Desktop, wait until it says it's running, and try again.
  pause & exit /b 1
)
set "ROMDIR=%~dp1"
set "ROMDIR=%ROMDIR:~0,-1%"
set "OUT=%~dp1GE007-Dreamcast"
if not exist "%OUT%" mkdir "%OUT%"
echo Building GE007 Dreamcast %VERSION% from %~nx1
echo (the first time, Docker downloads the builder: about 1 GB)
docker image inspect %IMAGE% >nul 2>nul || docker pull %IMAGE% || (
  echo Couldn't download %IMAGE%. Check your connection.
  pause & exit /b 1
)
docker run --rm -v "%ROMDIR%:/in:ro" -v "%OUT%:/out" -e "ROM=%~nx1" %IMAGE% || (
  echo The build failed ^(see the messages above^).
  pause & exit /b 1
)
echo.
echo Disc image: %OUT%\disc.gdi ^(open it in Flycast^). It contains your ROM: don't share it.
explorer "%OUT%"
pause
