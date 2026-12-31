@echo off
setlocal
set "ROOT=%~dp0"
set "FEATHERPACK_BIN_DIR=%ROOT%build"
set "FEATHER_BUILD="
if exist "%FEATHERPACK_BIN_DIR%\feather-build-path.txt" set /p "FEATHER_BUILD=" < "%FEATHERPACK_BIN_DIR%\feather-build-path.txt"
if not defined FEATHER_BUILD (
    >&2 echo FeatherPack is not configured. Run build-self.ps1 first.
    exit /b 1
)
set "FEATHER_BUILD=%FEATHER_BUILD:/=\%"

rem The source compiler resolves bare imports from the executable's modules directory.
set "RUNNER=%FEATHERPACK_BIN_DIR%\runner"
set "FEATHER_EXE=%RUNNER%\feather.exe"
robocopy "%FEATHER_BUILD%" "%RUNNER%" feather.exe *.dll /R:0 /W:0 >nul
if errorlevel 8 exit /b 1
robocopy "%FEATHER_BUILD%\modules" "%RUNNER%\modules" /E /R:0 /W:0 >nul
if errorlevel 8 exit /b 1
"%FEATHER_EXE%" export-native packhost "%FEATHERPACK_BIN_DIR%\packhost.felib.dll" "%RUNNER%\modules\packhost.fdecl"
if errorlevel 1 exit /b %ERRORLEVEL%
"%FEATHER_EXE%" run "%ROOT%scripts\main.fe" -- %*
exit /b %ERRORLEVEL%
