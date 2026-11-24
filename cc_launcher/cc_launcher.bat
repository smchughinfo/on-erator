@echo off
rem Launch cc_launcher.sh inside WSL. Put a shortcut to this file in shell:startup so it runs at login.
for /f "delims=" %%i in ('wsl wslpath -a "%~dp0cc_launcher.sh"') do set "SH=%%i"
wsl -e bash "%SH%"
