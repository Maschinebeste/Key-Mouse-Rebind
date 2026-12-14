@echo off
rem Build KeyRemapper.exe on Windows. Needs MinGW-w64 (for example w64devkit or MSYS2) on PATH.
if not exist build mkdir build
cd src
windres app.rc -O coff -o ..\build\app.res.o || goto :fail
gcc -O2 -Wall -municode -mwindows -static -s main.c ..\build\app.res.o -o ..\build\KeyRemapper.exe -lcomctl32 -luxtheme -lshell32 -ladvapi32 -lgdi32 -luser32 || goto :fail
cd ..
echo Built build\KeyRemapper.exe
exit /b 0
:fail
cd ..
echo Build failed.
exit /b 1
