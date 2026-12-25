#!/bin/sh
# Compila los programas GPL de RYVO desde Linux o Windows con Zig.
# Uso, desde la carpeta del repositorio: ZIG=/ruta/a/zig sh native/build.sh
# El complemento de OBS se compila aparte: ver native/obs/build.sh.
set -e
FLAGS="-target x86_64-windows-gnu -std=c++20 -O2 -s -static"
mkdir -p vendor/ipad vendor/controlador
"$ZIG" c++ $FLAGS -municode -Wl,--subsystem,windows -I native/ipad/include native/ipad/main.cpp -ladvapi32 -lole32 -luser32 -luuid -lws2_32 -o vendor/ipad/RyvoIPad.exe
"$ZIG" c++ $FLAGS -municode native/controlador/main.cpp -lsetupapi -lshell32 -ladvapi32 -lws2_32 -o vendor/controlador/RyvoControlador.exe
