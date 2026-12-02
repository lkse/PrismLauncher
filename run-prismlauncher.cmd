@echo off
setlocal
set QTBIN=C:\Qt\6.11.2\msvc2022_64\bin
set DEPS=%~dp0build\vcpkg_installed\x64-windows\bin
set PATH=%QTBIN%;%DEPS%;%PATH%
start "" "%~dp0build\Release\prismlauncher.exe" %*
endlocal
