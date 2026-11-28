@echo off
rem Build with Visual Studio: run from a "x64 Native Tools Command Prompt for VS".
rc /nologo app.rc || exit /b 1
cl /nologo /O2 /W4 /DUNICODE /D_UNICODE oddl.c app.res /Fe:oddl.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:NO || exit /b 1
cl /nologo /O2 /W4 /DUNICODE /D_UNICODE /DODDL_CONSOLE oddl.c app.res /Fe:oddlc.exe /link /SUBSYSTEM:CONSOLE /ENTRY:WinMainCRTStartup /MANIFEST:NO || exit /b 1
echo Built oddl.exe and oddlc.exe
