@echo off
setlocal
set "ROOT=%~dp0"
set "FEATHER_EXE=..\..\ProjectFeather\dist\release\feather.exe"
set "FEATHERPACK_BIN_DIR=%ROOT%build"
"%FEATHER_EXE%" run "%ROOT%scripts\main.fe" -- %*
exit /b %ERRORLEVEL%
