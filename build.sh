#!/bin/sh
# Build KeyRemapper.exe on Linux (cross-compile) or in MSYS2 / Git Bash on Windows.
# Needs MinGW-w64. On Ubuntu/Debian: sudo apt install mingw-w64
set -e
CC=${CC:-x86_64-w64-mingw32-gcc}
WINDRES=${WINDRES:-x86_64-w64-mingw32-windres}
command -v "$CC" >/dev/null 2>&1 || CC=gcc
command -v "$WINDRES" >/dev/null 2>&1 || WINDRES=windres
mkdir -p build
cd src
"$WINDRES" app.rc -O coff -o ../build/app.res.o
"$CC" -O2 -Wall -Wextra -municode -mwindows -static -s main.c ../build/app.res.o \
    -o ../build/KeyRemapper.exe -lcomctl32 -luxtheme -lshell32 -ladvapi32 -lgdi32 -luser32
echo "Built build/KeyRemapper.exe"
