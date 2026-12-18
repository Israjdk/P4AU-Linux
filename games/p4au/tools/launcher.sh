#!/usr/bin/env bash
# P4AU PC Launcher: elige usuario, modo LAN y lanza el juego.
# Requiere: bash, el binario compilado (private/p4au/build/p4au).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
EXE="$ROOT/private/p4au/build/p4au"
RELAY="$ROOT/private/p4au/build/netplay_relay"
DATA_ROOT="$ROOT/private/p4au"
USERS_FILE="$DATA_ROOT/users.txt"
DEFAULT_IP="127.0.0.1"
DEFAULT_PORT="27015"
DEFAULT_RELAY="127.0.0.1:27016"

export NX_DATA_ROOT="$DATA_ROOT"
export NX_MEM_LIMIT_GB=10
export NX_GPU=discrete
export NX_FPS_CAP=60
export NX_SHOW_FPS="${NX_SHOW_FPS:-1}"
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
echo "  4) Online por salas (lobby dentro del juego)"
echo ""
read -p "Elige modo [1-4]: " MODE
MODE="${MODE:-1}"

# Empezar limpios: sin estas variables, netplay::start() va directo al modo offline (sin intentar conectarse a
# nadie). Cada modo exporta lo que necesita; el lobby (modo 4) fija host/client y sala en juego.
unset NX_NET_HOST NX_NET_JOIN NX_NET_PORT NX_NET_RELAY NX_NET_ROOM NX_NET_LOBBY

case "$MODE" in
    2)
        echo ""
        read -p "Puerto para hostear [$DEFAULT_PORT]: " HOST_PORT
        HOST_PORT="${HOST_PORT:-$DEFAULT_PORT}"
        echo ""
        echo "Hosteando LAN en puerto $HOST_PORT..."
        echo "  Tu usuario: $USER_NAME (NX_USER=$NX_USER)"
        echo "  (El cliente debe usar un usuario DIFERENTE para evitar conflictos de guardado)"
        echo "  Comparte tu IP pública con el cliente para que se una."
        echo "Esperando a que un cliente se una..."
        echo ""
        export NX_NET_HOST=1
        export NX_NET_PORT="$HOST_PORT"
        ;;
    3)
        echo ""
        read -p "IP o nombre del host [$DEFAULT_IP]: " HOST_IP
        HOST_IP="${HOST_IP:-$DEFAULT_IP}"
        read -p "Puerto [$DEFAULT_PORT]: " JOIN_PORT
        JOIN_PORT="${JOIN_PORT:-$DEFAULT_PORT}"
        echo ""
        echo "Uniéndose a $HOST_IP:$JOIN_PORT..."
        echo "  Tu usuario: $USER_NAME (NX_USER=$NX_USER)"
        echo "  (Debe ser DIFERENTE al usuario del host para evitar conflictos de guardado)"
        echo ""
        export NX_NET_JOIN="$HOST_IP"
        export NX_NET_PORT="$JOIN_PORT"
        ;;
    4)
        # El lobby (dentro del juego) hace todo el trabajo de salas: aquí solo se lanza ese modo y, opcionalmente,
        # el relay por defecto (editable dentro del lobby). El rol host/client y la sala se eligen IN GAME.
        echo ""
        read -p "Relay por defecto (ip:puerto) [$DEFAULT_RELAY]: " RELAY_ADDR
        RELAY_ADDR="${RELAY_ADDR:-$DEFAULT_RELAY}"
        if [ ! -x "$RELAY" ]; then
            echo "Aviso: no encontré el binario del relay en $RELAY."
            echo "  El lobby SE CONECTA a un relay (no lo arranca): levanta uno con"
            echo "    bash games/p4au/tools/run_relay.sh    (o en otra máquina: netplay_relay --port 27016)"
        fi
        export NX_NET_LOBBY=1
        export NX_NET_RELAY="$RELAY_ADDR"  # relay por defecto en el lobby (se puede cambiar dentro)
        echo ""
        echo "  Tu usuario: $USER_NAME (NX_USER=$NX_USER)"
        echo "  (Cada jugador debe usar un usuario DISTINTO)"
        echo "Al arrancar se abrirá el lobby dentro del juego: crea o entra en una sala allí."
        echo ""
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
case "$MODE" in
    1) MODE_DESC="offline" ;;
    2) MODE_DESC="host LAN" ;;
    3) MODE_DESC="cliente LAN" ;;
    4) MODE_DESC="online por salas (lobby dentro del juego, relay $NX_NET_RELAY)" ;;
    *) MODE_DESC="offline" ;;
esac
echo "  Modo:       $MODE_DESC"
echo ""

if [ ! -x "$EXE" ]; then
    echo "ERROR: No se encontró el ejecutable en $EXE"
    echo "Compila primero: bash games/p4au/tools/build_pc.sh"
    exit 1
fi

exec "$EXE"