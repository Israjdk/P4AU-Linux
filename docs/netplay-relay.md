# Relay privado de netplay (P4AU)

Un servidor UDP dedicationado y propio que empareja un **host** y un **cliente** para una *sala* y les reenvía sus
paquetes de netplay, con **latencia y jitter configurables**. Sirve para probar el "online" (y más tarde la
predicción del rollback, ver [netplay-rollback.md](netplay-rollback.md)) en una sola máquina, o a través de un
servidor al que tú controlas, sin abrir puertos entre las dos máquinas.

```
host ──┐                          ┌── client
       ├──►  netplay_relay  ──────┤
       │   (empareja + reenvía)   │
       │    + latencia/jitter     │
```

El juego no habla con el relay de otro modo que con el otro peer: una vez emparejados, los paquetes NXNP fluyen
peer → relay → peer, y el relay solo los reenvía (no los interpreta). La autenticación de `netplay.cpp` sigue
valiendo porque todo llega desde la dirección del relay.

## Compilar

El relay es un target de CMake propio (`netplay_relay`), sin dependencias del runtime. Se compila junto al juego:

```bash
bash games/p4au/tools/build_pc.sh          # -> private/p4au/build/netplay_relay
```

## Arrancar el relay

```bash
bash games/p4au/tools/run_relay.sh                 # puerto 27016, sin latencia
bash games/p4au/tools/run_relay.sh 27016           # otro puerto
bash games/p4au/tools/run_relay.sh 27016 40 15     # +40 ms de latencia, ±15 ms de jitter
```

O directamente:

```bash
private/p4au/build/netplay_relay --port 27016 --latency 40 --jitter 15
```

El relay queda escuchando y espera. Empareja la **primera** sala con un host y un cliente; varias salas pueden
conviver (cada una con su nombre). Un peer que se reinicia (puerto efímero nuevo) puede volver a entrar: el relay
trata como muertos a los peers que llevan >15 s sin packets y reutiliza su sitio.

## Conectar el juego

**Con el launcher** (lo más fácil), en dos terminales/máquinas:

```bash
bash games/p4au/tools/launcher.sh
#   modo 4) Online por salas  -> lanza el lobby DENTRO del juego (ver abajo)
```

Cada jugador usa **usuarios distintos** (evita conflictos de guardado) y elige la **misma sala** en el lobby.

**Con variables de entorno** (por tu cuenta, sin lobby):

| Variable | Quién | Qué es |
|---|---|---|
| `NX_NET_LOBBY=1` | ambos | abre el lobby de salas dentro del juego antes de arrancar |
| `NX_NET_RELAY=ip:puerto` | ambos | dirección del relay (activa el modo relay) |
| `NX_NET_ROOM=nombre` | ambos | sala (por defecto `default`); host y cliente deben coincidir |
| `NX_NET_HOST=1` | host | rol host |
| `NX_NET_JOIN=1` | cliente | rol cliente (la dirección viene de `NX_NET_RELAY`) |
| `NX_NET_PORT` | (P2P) | puerto del juego en modo LAN directo; en relay no se usa |
| `NX_NET_DELAY=n` | ambos | delay de input en frames (1..30) |

El modo relay es **opt-in**: sin `NX_NET_RELAY`, `netplay.cpp` funciona igual que antes (P2P directo en `NX_NET_PORT`).

## Lobby dentro del juego

Con `NX_NET_LOBBY=1` (modo 4 del launcher), antes de arrancar el guest se abre una ventana **P4AU - Salas de
netplay** (hilo principal, `runtime/src/netplay/lobby.cpp`):

- **Relay (ip:puerto)**: dirección del relay (por defecto la de `NX_NET_RELAY`, editable).
- **ACTUALIZAR**: pide la lista de salas al relay (consulta de solo lectura; no registra ni empareja).
- **Lista de salas**: las que hay ahora, con su estado (esperando / 2-2 / en partida). Al hacer clic, rellena el nombre.
- **Nombre de sala** + **CREAR SALA (HOST)** / **UNIRSE (CLIENT)**: eliges rol y sala; el lobby fija
  `NX_NET_RELAY`/`NX_NET_ROOM`/`NX_NET_HOST`/`NX_NET_JOIN` y deja arrancar. El emparejamiento real lo hace
  `netplay::start()` (desde su propio socket) al boot.
- **SALIR** (o Esc / cerrar la ventana): cancela y termina el proceso.

El lobby solo **explora y configura**; por eso no interfiere con el emparejamiento (que hace `netplay::start()`).
Como el netplay es lockstep determinista, la sala se elige **antes** de arrancar: no se puede entrar a una partida
ya en curso.

## Protocolo

- Control del relay: `runtime/src/netplay/relay_proto.h` (registro host/join, emparejamiento, rechazo).
- Tráfico de juego: el NXNP de `runtime/src/netplay/netplay_proto.h`, que el relay **nunca parsea**, solo reenvía.
- Los magics difieren (`RLY\x01` vs `NXNP`), así que un paquete de juego nunca se confunde con control.

## Tests

`tests/netplay_test.cpp` levanta host + cliente como procesos y los pasa **por el relay** (con latencia/jitter),
verificando handshake, intercambio de inputs y lockstep — sin necesidad del juego ni de dos máquinas.
`tests/relay_list_test.cpp` verifica el listado de salas (lo que usa el lobby):

```bash
ctest -R netplay        # P2P + relay + protocolo
ctest -R relay_list     # listado de salas del relay
./netplay_test relay ./netplay_relay 10 5   # solo el camino por relay
```

El lobby en sí necesita pantalla (ventana SDL), así que se prueba en un escritorio con `NX_NET_LOBBY=1`; su
consulta de salas usa el mismo protocolo que cubre `relay_list`.