#!/usr/bin/env bash
# Arranca el relay privado de netplay para P4AU (tools/netplay_relay).
#
# El relay empareja un host y un cliente para una sala y les reenvía sus paquetes, con latencia/jitter
# opcionales — así puedes probar el "online" (y más tarde la predicción del rollback) en una máquina o a
# través de un servidor propio, sin abrir puertos entre las dos máquinas.
#
# Uso:
#   bash games/p4au/tools/run_relay.sh                 # puerto 27016, sin latencia
#   bash games/p4au/tools/run_relay.sh 27016           # otro puerto
#   bash games/p4au/tools/run_relay.sh 27016 40 15     # +40 ms de latencia, ±15 ms de jitter
#
# Luego lanza el juego con games/p4au/tools/launcher.sh (modos 4 y 5), apuntando a este relay y a la misma sala.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
RELAY="$ROOT/private/p4au/build/netplay_relay"
PORT="${1:-27016}"
LATENCY="${2:-0}"
JITTER="${3:-0}"

if [ ! -x "$RELAY" ]; then
    echo "No encontré el relay en $RELAY." >&2
    echo "Compílalo primero:  bash games/p4au/tools/build_pc.sh" >&2
    exit 1
fi

echo "Relay de netplay en udp/$PORT (latencia ${LATENCY} ms, jitter ${JITTER} ms)."
echo "Empareja un host y un cliente por sala y les reenvía los paquetes."
echo "Lanza el juego con launcher.sh (modos 4/5) apuntando a $PORT y a la misma sala."
echo "(Ctrl-C para pararlo.)"
echo ""

exec "$RELAY" --port "$PORT" --latency "$LATENCY" --jitter "$JITTER"