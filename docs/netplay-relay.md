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
ctest -R netplay        # P2P + relay + protocolo + desync + soak
ctest -R relay_list     # listado de salas del relay
./netplay_test relay ./netplay_relay 10 5          # solo el camino por relay
./netplay_test desync                              # desync -> congelación -> abort
./netplay_test soak ./netplay_relay 30 10 600      # 600 frames, latencia 30/10 ms, delay 1
```

Modos de `netplay_test` (2026-12-18):

- **desync**: los hashes de estado de los dos peers divergen desde un frame (`NX_NETPLAY_TEST_DESYNC_AT`) y el
  gate de intercambio se baja con `NX_NET_HASH_GATE`; ambos peers deben congelarse y el abort cerrar la sesión.
- **soak**: 600 frames (configurable) de inputs pseudoaleatorios distintivos por peer con **delay de entrada
  1** y la latencia/jitter del relay — el lockstep espera de verdad cada frame — y cada input reciente del peer
  debe llegar **exacto** (un hueco que la predicción tapara falla el test).

El lobby en sí necesita pantalla (ventana SDL), así que se prueba en un escritorio con `NX_NET_LOBBY=1`; su
consulta de salas usa el mismo protocolo que cubre `relay_list`.

## Política de sesión (desync, desconexión, guardados) — 2026-12-18

- **Desync** (hash de estado distinto en un frame de combate): **ambos peers se congelan** en el sitio — la
  última imagen en pantalla queda marcada con un punto parpadeante arriba a la derecha, y el log registra los
  dos hashes. El botón **NETPLAY** del menú F1 (Linux) la aborta; si nadie aborta, la sesión se termina sola a
  los 30 s y el juego sigue solo (divergido). `NX_DET_HASH_WORDS=1` muestra qué palabra divergió. El gate de
  intercambio de hashes (6000 en el juego, solo combate) se baja con `NX_NET_HASH_GATE` (para tests).
- **Peer en silencio** (5 s sin paquetes): la sesión se **mantiene** (hold) hasta 30 s — los frames quedan
  alineados, así que un peer que sigue vivo (un parpadeo, una recarga) puede re-entrar (el cliente reenvía su
  join cada 5 s) y el juego se reanuda exactamente donde se paró. Si no vuelve: la sesión termina y el juego
  sigue solo. Un paquete `Disconnect` explícito termina la sesión en el acto.
- **Una sesión terminada no se reanuda**: un peer que reinicia arranca con otro número de frame, y dos
  simulaciones no pueden encontrarse de nuevo sin rollback (fase 3 de
  [netplay-rollback.md](netplay-rollback.md)) — para volver a jugar en red, reinicia los dos juegos.
- **Guardados**: establecida la sesión, los peers intercambian un hash FNV-1a de sus `bbsave.dat`
  (`kMsgSaveHash`); si difiere, hay un aviso llamativo en el log (categoría de menú, opciones y desbloqueos
  pueden no coincidir — el combate puede desincronizarse). En una sola máquina con dos procesos, usa
  **usuarios distintos** (`NX_USER`) para no pelearse por el guardado; el hash cubre los contenidos (no las
  rutas) de todos los `user/save*`.
- **Los menús los mueve el host**: pad 0 = input del host, pad 1 = input del cliente en ambos lados; los menús
  leen el pad 0, así que el cliente ve navegar al host y su propio input se usa para la selección de P2
  (personaje, escenario).
- **Alcance**: pensado para Versus (dos humanos). Historia/Arcade sin auditar (streaming, IA de la CPU); la
  detección de desync solo cubre el combate (frame ≥ gate).
- **Lobby**: el listado de salas marca las inactivas (ningún peer con paquetes en los últimos 3 s): "1/2 -
  esperando" frente a "1/2 - inactiva".
- **Online propio del juego** (menú RED): los servidores oficiales no existen; el runtime registra una vez, en
  el log, que el juego está intentando su online y que para jugar en red se use el lobby del launcher.
- **Semilla de sesión**: el host genera una por sesión y la lleva en el `Accept` — los dos peers hacen
  `det::start_session` con la misma semilla (el `NX_DET_SEED` manual es solo para pruebas fuera del netplay).
- **Frame skipping** ("Saltar cuadros si va lento" en Android): compatible — solo cambia lo que se dibuja,
  nunca la memoria del juego (`nvn_queue.cpp`), así que un peer que salta se mantiene al día con el que no.
- **Controles en el netplay**: el input de cada jugador es su slot "local" de hardware: 0 = teclado 1 + mando
  1 (por defecto); 1 = mando 2 + teclado P2 (`keymap2.txt`, pestaña "TECLADO P2" del menú F1) → ese cliente
  pone `NX_NET_LOCAL_PAD=1` en su proceso (p. ej. dos mandos en una sola máquina). Durante la sesión P2 está
  siempre "conectado": el juego ya no ve al jugador remoto desconectado cuando está quieto.
- **Espectadores**: no implementados — el protocolo es 1 a 1; haría falta que el relay difunda a un tercero y
  un modo "solo mirar" en el juego. Trabajo futuro.