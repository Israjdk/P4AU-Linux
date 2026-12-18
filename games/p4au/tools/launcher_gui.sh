#!/usr/bin/env bash
# P4AU graphical launcher: compila p4au_launcher si falta y lo arranca. Es la forma sencilla de no depender de la
# terminal: un solo comando (o, una vez compilado, private/p4au/build/p4au_launcher a doble clic / .desktop).
#
# El launcher es una ventana SDL3 donde eliges como jugar (sin red / host LAN / cliente LAN / online por relay),
# el usuario, reasignas el teclado (P1 y P2) y, si el juego no esta compilado, lo compilas con un boton (pestaña
# COMPILAR, que lanza build_pc.sh y muestra la salida).
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
build="$root/private/p4au/build"
exe="$build/p4au_launcher"

if [ ! -x "$exe" ]; then
    if [ -f "$build/build.ninja" ]; then
        echo "El launcher no esta compilado; lo compilo..."
        ninja -C "$build" p4au_launcher
    else
        echo "No hay un build configurado en private/p4au/build."
        echo "Compila primero (requiere clang, cmake, ninja, SDL3 y que el juego este preparado):"
        echo "  bash games/p4au/tools/build_pc.sh"
        exit 1
    fi
fi

exec "$exe"