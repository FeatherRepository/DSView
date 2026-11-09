@echo off
setlocal
set "DSVIEW_CLI_ROOT=%~dp0..\.."
set "DSVIEW_RESOURCE_DIR=%DSVIEW_CLI_ROOT%\DSView\res"
if exist "%DSVIEW_CLI_ROOT%\build.dir\dsview-cli.exe" (
    "%DSVIEW_CLI_ROOT%\build.dir\dsview-cli.exe" %*
) else (
    dsview-cli.exe %*
)
exit /b %ERRORLEVEL%
