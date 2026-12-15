#!/usr/bin/env bash
# P4AU PC Launcher: elige usuario, modo LAN y lanza el juego.
# Requiere: bash, el binario compilado (private/p4au/build/p4au).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
EXE="$ROOT/private/p4au/build/p4au"
DATA_ROOT="$ROOT/private/p4au"
USERS_FILE="$DATA_ROOT/users.txt"
DEFAULT_IP="127.0.0.1"
DEFAULT_PORT="27015"

export NX_DATA_ROOT="$DATA_ROOT"
export NX_MEM_LIMIT_GB=10
export NX_GPU=discrete
export NX_FPS_CAP=60
export NX_HANDHELD=1
export NX_LOG="$DATA_ROOT/nx.log"

echo "================================================="
echo "   P4AU PC Launcher - Modo de juego"
echo "================================================="
echo ""

# ---- Elegir usuario ----
echo "Usuarios disponibles en users.txt:"
mapfile -t USERS < <(awk '{print $2}' "$USERS_FILE" 2>/dev/null | grep -v '^$' || true)
if [ ${#USERS[@]} -eq 0 ]; then
    USERS=("Isradmc" "Player2" "Yu" "Yosuke" "Chie" "Yukiko" "Kanji" "Naoto" "Teddie" "Rise")
fi

for i in "${!USERS[@]}"; do
    echo "  $((i+1))) ${USERS[$i]}"
done
echo ""
read -p "Elige tu usuario [1-${#USERS[@]}]: " USER_CHOICE
USER_CHOICE="${USER_CHOICE:-1}"
if ! [[ "$USER_CHOICE" =~ ^[0-9]+$ ]] || [ "$USER_CHOICE" -lt 1 ] || [ "$USER_CHOICE" -gt "${#USERS[@]}" ]; then
    USER_CHOICE=1
fi
USER_NAME="${USERS[$((USER_CHOICE-1))]}"
export NX_USER="$USER_CHOICE"

echo ""
echo "Usuario: $USER_NAME (NX_USER=$NX_USER)"
echo ""

# ---- Elegir modo ----
echo "Modo de juego:"
echo "  1) Sin red (un jugador local)"
echo "  2) Hostear partida LAN (espera a un cliente)"
echo "  3) Unirse a partida LAN (necesita IP del host)"
echo ""
read -p "Elige modo [1-3]: " MODE
MODE="${MODE:-1}"

export NX_NET_HOST=""
export NX_NET_JOIN=""

case "$MODE" in
    2)
        echo ""
        echo "Hosteando LAN en puerto $DEFAULT_PORT..."
        echo "  Tu usuario: $USER_NAME (NX_USER=$NX_USER)"
        echo "  (El cliente debe usar un usuario DIFERENTE para evitar conflictos de guardado)"
        echo "Esperando a que un cliente se una..."
        echo ""
        export NX_NET_HOST=1
        ;;
    3)
        echo ""
        read -p "IP del host [$DEFAULT_IP]: " HOST_IP
        HOST_IP="${HOST_IP:-$DEFAULT_IP}"
        echo ""
        echo "Uniéndose a $HOST_IP:$DEFAULT_PORT..."
        echo "  Tu usuario: $USER_NAME (NX_USER=$NX_USER)"
        echo "  (Debe ser DIFERENTE al usuario del host para evitar conflictos de guardado)"
        echo ""
        export NX_NET_JOIN="$HOST_IP"
        ;;
    *)
        echo ""
        echo "Modo: sin red (offline)"
        ;;
esac

echo ""
echo "Lanzando P4AU..."
echo "  Ejecutable: $EXE"
echo "  Datos:      $DATA_ROOT"
echo "  Usuario:    $USER_NAME (NX_USER=$NX_USER)"
echo "  Modo:       $([ "$MODE" = "1" ] && echo "offline" || ([ "$MODE" = "2" ] && echo "host LAN" || echo "cliente LAN"))"
echo ""

if [ ! -x "$EXE" ]; then
    echo "ERROR: No se encontró el ejecutable en $EXE"
    echo "Compila primero: bash games/p4au/tools/build_pc.sh"
    exit 1
fi

exec "$EXE"