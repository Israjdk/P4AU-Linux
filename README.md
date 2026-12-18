# Persona 4 Arena Ultimax — native port for Linux/PC

An unofficial fan port that runs **your own copy** of Persona 4 Arena Ultimax (Nintendo Switch) natively on
**Linux/PC**. This is a **Linux-only fork**. It is **not an emulator**: the game's AArch64 code is statically
recompiled from the Switch dump to C++ and runs on the host CPU, while the shared **SwitchGamesRecomp** runtime
reimplements the Switch services, audio, input and the NVN graphics API over **Vulkan**.

> [!IMPORTANT]
> **No game files are included.** This repository and its releases hold no game code, assets, shaders, keys or
> firmware. You need your own legally dumped copy of the game (v1.0.0, tested with the US release
> `010075A016A3A000`) and your own `prod.keys` (and `title.keys`). How to dump them from your console is not covered
> here. Please do not ask for game files or keys.

> [!NOTE]
> **Multiplayer / online:** includes local play, **LAN netplay** and an **experimental online mode through a private
> relay** with rooms and an in-game lobby. It is still in testing phase and does not use centralized matchmaking
> servers. See [Multiplayer: LAN and online with relay](#multiplayer-lan-and-online-with-relay).

Persona 4 Arena Ultimax is © ATLUS / © SEGA, developed by Arc System Works. This is an unofficial fan project, not
affiliated with or endorsed by ATLUS, SEGA, Arc System Works or Nintendo.

## Screenshots

| Launcher — JUGAR (offline) | Launcher — JUGAR (online relay) |
| --- | --- |
| ![Launcher JUGAR offline](docs/media/p4au/launcher_tab0.png) | ![Launcher JUGAR online relay](docs/media/p4au/launcher_tab0_relay.png) |

| Launcher — TECLADO | Launcher — COMPILAR |
| --- | --- |
| ![Launcher TECLADO](docs/media/p4au/launcher_tab1.png) | ![Launcher COMPILAR](docs/media/p4au/launcher_tab2.png) |

| Launcher — INSTALAR | Selector de archivos |
| --- | --- |
| ![Launcher INSTALAR](docs/media/p4au/launcher_tab3.png) | ![Selector de archivos](docs/media/p4au/launcher_filebrowser.png) |

| P4AU — pantalla de título | P4AU — menú principal 3D |
| --- | --- |
| ![Pantalla de título](docs/media/p4au/p4au_title.png) | ![Menú principal](docs/media/p4au/p4au_main_menu.png) |

| P4AU — Modo Historia | P4AU — película de apertura |
| --- | --- |
| ![Selección de capítulo](docs/media/p4au/p4au_story_select.png) | ![Apertura](docs/media/p4au/p4au_opening_aigis.png) |

Launcher captures are rendered with `NX_LAUNCHER_DUMP`; game captures are real frames dumped by the Linux build
(`NX_HEADLESS=1`, `NX_DUMP_FRAMES`). There is also an HTML gallery in
[`docs/media/p4au/index.html`](docs/media/p4au/index.html).

## Status

- **Linux/PC:** runs at 60 fps and includes a graphical SDL3 launcher, installation/building from the GUI, keyboard
  remapping for two players, LAN netplay and the relay/lobby online mode.
- **Netplay / online relay / rollback:** experimental and still in testing phase. Reports are welcome in
  [Issues](../../issues); include your Linux distribution/GPU, what happened, and the log `private/p4au/nx.log`.

## How it works

The Linux/PC build is a **static recompilation** of your own Switch dump:

1. `prepare_pc.sh` imports the `.nsp`/`.xci` with your keys into the gitignored `private/p4au/`, extracts the game's
   shaders, recompiles the `main` and `sdk` AArch64 modules to C++ (`recomp/`), and translates the Maxwell shaders
   to SPIR-V with [Ryujinx](https://github.com/Ryubing/Ryujinx)'s translator.
2. `build_pc.sh` compiles that generated C++ for the host CPU (x86-64 on Linux) together with the shared runtime and
   the P4AU-specific code in `games/p4au/`.
3. The runtime (from [Super Mario Bros. Wonder Recomp](https://github.com/BelmanteGu/SuperMarioWonderRecomp), MIT)
   reimplements Switch services, audio (including `hwopus` with libopus and the SDK 12 AudioRenderer), input, movies
   (software H.264/AAC decoding with **FFmpeg**) and NVN over **Vulkan**.
4. Everything derived from the game or your keys stays in `private/` (gitignored) and is never published.

### AI and testing phase

The P4AU-specific work — especially the **LAN/online netplay**, the **private relay**, the **in-game lobby**, the
**rollback framework/snapshot tooling** and the **Linux launcher** — was built starting from the local game using
**free AI models**, directed and tested by a human. The port and especially the netplay/online features are **still
in testing phase**; expect rough edges and bugs. The implementation is open source under MIT.

## The launcher (Linux/PC)

`p4au_launcher` is a small graphical front-end written with SDL3. It is a separate executable that draws its own UI
with the same 8×8 font style as the F1 debug menu and the in-game lobby, so players do not need the terminal.

Start it with:

```bash
bash games/p4au/tools/launcher_gui.sh
```

Tabs:

- **JUGAR:** choose **SIN RED** (offline) or **ONLINE (relay)**, pick a user from `users.txt` (each player in a
  network game must use a different user so save files do not conflict), and for online enter only the relay address
  (`ip:puerto`). The **room** and the **HOST/CLIENT role** are chosen later inside the game's lobby.
- **TECLADO:** rebind the keyboard for **Jugador 1** (`keymap.txt`) and **Jugador 2** (`keymap2.txt`), with capture,
  defaults and reload. Changes are saved immediately.
- **COMPILAR:** runs `build_pc.sh` in a background thread and streams the output.
- **INSTALAR:** choose your own **ROM** (`.nsp`/`.xci`), **prod.keys** and optional **title.keys** with a built-in
  SDL3 file browser, then **PREPARAR E INSTALAR** runs `prepare_pc.sh` (import + recompile + shaders) and
  `build_pc.sh`. An optional checkbox skips the ~15 GB re-import and only recompiles/translates/builds.

When you press JUGAR, the launcher sets the same environment variables as the terminal launcher (`NX_DATA_ROOT`,
`NX_USER`, `NX_MEM_LIMIT_GB=10`, `NX_GPU=discrete`, `NX_FPS_CAP=60`, `NX_SHOW_FPS=1`, `NX_HANDHELD=1`, `NX_LOG`), adds
`NX_NET_LOBBY=1` + `NX_NET_RELAY=<address>` in online mode, and replaces itself with the game process (`execv`).

The older terminal launcher (`games/p4au/tools/launcher.sh`) is also available and still supports the direct LAN
modes. The relay server is started separately with `games/p4au/tools/run_relay.sh`.

## Multiplayer: LAN and online with relay

The netplay is built from the local game and keeps both peers' simulations deterministic: each session shares a seed
from the host's `Accept`, a fixed virtual 1/60 s clock in `runtime/src/netplay/determinism.cpp`, synchronized RNG
(`GenerateRandomBytes` seeded per session), synchronized file-load gates, and frame-by-frame input exchange. State
hashes detect desync. It is designed mainly for **Versus (two human players, 1 vs 1)**; Story and Arcade modes have
not been audited for network play.

### Direct LAN (terminal launcher)

In `launcher.sh` modes 2 and 3, one player is host (`NX_NET_HOST=1`) and listens on UDP port 27015 (or a chosen
port); the other joins (`NX_NET_JOIN=<ip>`, `NX_NET_PORT=<port>`). The host sends inputs to the client and confirms
frame advances in lockstep. Use different users on the two sides. The graphical launcher focuses on the relay mode
because it does not require the two machines to reach each other directly.

### Online through the private relay

```
host ──┐                          ┌── client
       ├──►  netplay_relay  ──────┤
       │   pairs a room and      │
       │   forwards NXNP packets  │
       │   (+ latency / jitter)   │
```

`netplay_relay` (`tools/netplay_relay/relay.cpp`, target `netplay_relay`) is a small UDP server that pairs a
**host** and a **client** for a named **room** and forwards their game packets in both directions. It does **not**
interpret game traffic: the relay protocol uses magic `RLY\x01` for control (register host/join, room list, pairing,
refusal) and the game traffic keeps its own `NXNP` protocol. The relay can add configurable **latency** and **jitter**
for testing. Once paired, the game sees the relay's address as its peer and the existing peer authentication still
applies.

Start the relay (on one machine, a VPS, or separately from the launcher):

```bash
bash games/p4au/tools/run_relay.sh                 # UDP 27016, no artificial latency
bash games/p4au/tools/run_relay.sh 27016 40 15     # port 27016, +40 ms latency, ±15 ms jitter
# or directly:
private/p4au/build/netplay_relay --port 27016 --latency 40 --jitter 15
```

Then both players:

1. Start the same relay (`netplay_relay`, or `run_relay.sh`).
2. Open the graphical launcher, select **ONLINE (relay)**, enter **the same relay `ip:puerto`**, and press **JUGAR**.
3. Before the guest boots, the **in-game lobby** (`NX_NET_LOBBY=1`, `runtime/src/netplay/lobby.cpp`) opens. Enter the
   relay address (pre-filled from the launcher), press **ACTUALIZAR** to list active rooms, type a room name, and
   choose **CREAR SALA (HOST)** or **UNIRSE (CLIENT)**.
4. The lobby only lists rooms and sets the environment; `netplay::start()` performs the real pairing when the game
   boots. Both players must use **different users** (`NX_USER`). After pairing, host and client exchange inputs in
   lockstep.

Environment variables for manual/advanced use:

| Variable | Used by | Meaning |
| --- | --- | --- |
| `NX_NET_LOBBY=1` | both | Open the room lobby before booting the guest |
| `NX_NET_RELAY=ip:port` | both | Relay address (enables relay mode) |
| `NX_NET_ROOM=name` | both | Room name, if bypassing the lobby (default `default`) |
| `NX_NET_HOST=1` | host | Host role |
| `NX_NET_JOIN=1` | client | Client role (address comes from `NX_NET_RELAY`) |
| `NX_NET_PORT` | direct LAN | Direct P2P UDP port (not used in relay mode) |
| `NX_NET_DELAY=n` | both | Input delay in frames (1..30) |
| `NX_NET_LOCAL_PAD=0\|1` | both | Which local hardware slot this process sends: 0 = keyboard P1 + pad 1, 1 = pad 2 + keyboard P2 |

Session behavior and current limits:

- **Desync:** a differing state hash during a fight freezes both peers in place with a blinking dot at the top right;
  the log records both hashes. The **NETPLAY** button in the F1 debug menu aborts the session; otherwise it ends
  itself after 30 seconds and the game continues alone.
- **Silent peer:** after 5 s without packets the session holds for up to 30 s while frames stay aligned; the client
  retries joining every 5 s and can resume exactly where it stopped. An explicit disconnect ends the session.
- **No rejoin after a finished session:** restart both games to play online again.
- **Save hash:** peers exchange an FNV-1a hash of `bbsave.dat`; a mismatch shows a warning in the log because
  categories/options/unlocks may differ and the fight can desync.
- **Lobby:** active rooms show traffic in the last 3 s; inactive rooms are marked as inactive.
- **Official online menu:** the game's original internet servers do not exist; the runtime warns in the log once and
  points to the launcher's relay lobby.
- **Spectators:** not implemented; the protocol is 1-to-1.
- **Frame skipping** is compatible because it only changes what is drawn, never game memory.
- **Rollback netcode:** phase 1 (prediction/rollback framework, `runtime/src/netplay/rollback.h`) and phase 2
  (real guest-memory + deterministic-counter snapshots, `runtime/src/netplay/snapshot.{h,cpp}`, hooks
  `NX_SNAP_SAVE`/`NX_SNAP_LOAD`) are implemented and tested. The live rollback (phase 3, rewinding the main native
  thread) is designed but **not implemented**; current netplay is still lockstep with input delay.

More technical details: [docs/netplay-relay.md](docs/netplay-relay.md) and
[docs/netplay-rollback.md](docs/netplay-rollback.md). Tests: `ctest -R netplay`, `ctest -R relay_list`, plus
`netplay_test` modes `relay`, `desync` and `soak`.

## Linux dependencies

Tested on x86-64 Linux with Vulkan 1.3. Required system packages:

| Dependency | Purpose |
| --- | --- |
| `clang` / `clang++`, `cmake` (3.25+), `ninja`, `pkg-config`, `patch`, `git`, `curl`, `tar`, `xz` | Build toolchain and setup |
| `SDL3` development files | Window, input, audio and the graphical launcher |
| Vulkan loader + headers 1.4.357 (setup downloads the exact headers into `private/third_party/`) | NVN → Vulkan runtime |
| **FFmpeg development libraries** (`libavcodec`, `libavformat`, `libavutil`, `libswscale`, `libswresample`) | **Required video/movie dependency:** decodes P4AU's H.264/AAC MP4 opening movies on Linux (FFmpeg 6+ recommended) |
| Python 3 + `venv` (`capstone lz4 zstandard fonttools`) | Importer/recompiler and shader tools |
| `.NET SDK 10` + Ryubing/Ryujinx shader translator source | Maxwell → SPIR-V shader translation (downloaded by `setup_linux.sh`) |
| `libopus 1.5.2` | `hwopus` audio decoder (downloaded by `setup_linux.sh`) |

Install the system packages with your distribution's package manager:

```bash
# Debian / Ubuntu (if libsdl3-dev is unavailable in your release, build SDL3 from source, see docs/BUILD.md)
sudo apt install build-essential clang cmake ninja-build pkg-config patch git curl tar xz-utils \
    python3 python3-venv libsdl3-dev libvulkan1 libvulkan-dev \
    libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev spirv-tools

# Arch Linux / CachyOS / Manjaro
sudo pacman -S --needed base-devel clang cmake ninja pkgconf patch git curl tar xz \
    python sdl3 vulkan-icd-loader vulkan-headers ffmpeg spirv-tools

# Fedora (for full FFmpeg codecs you may need ffmpeg-devel from RPM Fusion instead of ffmpeg-free-devel)
sudo dnf install clang cmake ninja-build pkgconf-pkg-config patch git curl tar xz \
    python3 SDL3-devel vulkan-loader vulkan-devel ffmpeg-free-devel spirv-tools
```

Or let the setup script detect your package manager and install them:

```bash
bash tools/setup_linux.sh --system   # installs system packages (asks for sudo) + private tools
```

Without `--system` it only prepares the user-space tools under `private/` (Python venv, Vulkan-Headers 1.4.357,
libopus 1.5.2, .NET SDK 10.0.401 and the Ryubing checkout) and checks that FFmpeg/SDL3 are present:

```bash
bash tools/setup_linux.sh
```

**FFmpeg is mandatory for the Linux build.** CMake finds it with `pkg-config` and fails with a clear message if the
development libraries are missing; without them movies cannot be decoded. Verify with:

```bash
pkg-config --modversion libavcodec libavformat libavutil libswscale libswresample
```

## Linux build and run

```bash
# One-time: import your own dump, recompile main/sdk, translate shaders (~15.5 GB in private/p4au)
bash games/p4au/tools/prepare_pc.sh <prod.keys> <title.keys> <game.nsp>

# Build p4au, p4au_launcher and netplay_relay into private/p4au/build
bash games/p4au/tools/build_pc.sh

# Launch the graphical launcher
bash games/p4au/tools/launcher_gui.sh
```

If `private/p4au` is already prepared, only `build_pc.sh` is needed to rebuild. The generated executables are
`private/p4au/build/p4au`, `p4au_launcher` and `netplay_relay`; run data/logs live in `private/p4au/`. Build flags
`NX_OPT3=ON` and `NX_LTO=ON` are opt-in and do not change floating-point determinism
(`-ffp-contract=off` stays enabled).

## Credits and license

- Runtime: [SwitchGamesRecomp / Super Mario Bros. Wonder Recomp](https://github.com/BelmanteGu/SuperMarioWonderRecomp)
  by BelmanteGu (Projeto Belmante), MIT.
- Shader translation: Ryujinx's shader translator (Ryubing), MIT.
- Video decoding: [FFmpeg](https://ffmpeg.org/) (libavcodec, libavformat, libavutil, libswscale, libswresample).
- Opus decoding: [libopus](https://opus-codec.org/) (BSD-3-Clause).
- Like the upstream project, this port was written with a lot of AI assistance directed and tested by a human, and the
  LAN/online netplay, relay, lobby, rollback tooling and Linux launcher were built with free AI models and remain in
  testing phase.

MIT License, see [LICENSE](LICENSE). Third-party notices: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

---

## En español

Port no oficial que ejecuta **tu propia copia** de Persona 4 Arena Ultimax (Nintendo Switch) de forma nativa en
**Linux/PC**. Este fork es **solo para Linux**. **No es un emulador**: el código AArch64 del juego se recompila
estáticamente desde el dump de Switch a C++ para la CPU del host, y el runtime compartido **SwitchGamesRecomp**
reimplementa los servicios de Switch, audio, entrada y **NVN sobre Vulkan**.

> [!IMPORTANT]
> **No se incluyen archivos del juego.** Este repositorio no contiene código, recursos, shaders, claves ni firmware
> del juego. Necesitas tu propia copia volcada legalmente (versión 1.0.0, probada con la de EE. UU.
> `010075A016A3A000`) y tu `prod.keys` (y `title.keys`). No se explica aquí cómo volcarlos; no pidas juegos ni claves.

> [!NOTE]
> **Multijugador / online:** incluye juego local, **netplay LAN** y un **modo online experimental mediante un relay
> privado** con salas y lobby dentro del juego. Todo el netplay/online está **en fase de prueba** y no usa servidores
> centralizados de matchmaking. Ver [Multijugador: LAN y online con relay](#multijugador-lan-y-online-con-relay).

Persona 4 Arena Ultimax es © ATLUS / © SEGA, desarrollado por Arc System Works. Proyecto fan no oficial, sin
afiliación ni respaldo de ATLUS, SEGA, Arc System Works ni Nintendo.

### Capturas

Las capturas del launcher se generan con `NX_LAUNCHER_DUMP` y las del juego son frames reales volcados por el build
Linux (`NX_HEADLESS=1`, `NX_DUMP_FRAMES`); están en [`docs/media/p4au/`](docs/media/p4au/) y también en la
galería [`docs/media/p4au/index.html`](docs/media/p4au/index.html). Arriba se muestran el launcher (JUGAR offline,
JUGAR online por relay, TECLADO, COMPILAR, INSTALAR, selector de archivos) y P4AU en ejecución (título, menú
principal, selección de capítulo del Modo Historia y apertura).

### Estado

- **Linux/PC:** funciona a 60 fps, con launcher gráfico SDL3, instalación/compilación desde la interfaz, remapeo de
  teclado para dos jugadores, netplay LAN y el modo online con relay/lobby.
- **Netplay / online / rollback:** experimental y en **fase de prueba**. Para reportar fallos usa
  [Issues](../../issues) con tu distribución de Linux/GPU, lo que pasó y el log `private/p4au/nx.log`.

### Cómo funciona el port

Es una **recompilación estática** de tu dump:

1. `prepare_pc.sh` importa el `.nsp`/`.xci` con tus claves a `private/p4au/` (ignorado por git), extrae los shaders,
   recompila los módulos `main` y `sdk` de AArch64 a C++ (`recomp/`) y traduce los shaders Maxwell a SPIR-V con el
   traductor de [Ryujinx](https://github.com/Ryubing/Ryujinx).
2. `build_pc.sh` compila ese C++ generado para el host (x86-64 en Linux) junto con el runtime y el código propio de
   P4AU (`games/p4au/`).
3. El runtime reimplementa servicios de Switch, audio (incluido `hwopus` con libopus y el AudioRenderer del SDK 12),
   entrada, películas (decodificación software H.264/AAC con **FFmpeg**) y NVN sobre **Vulkan**.
4. Todo lo derivado del juego o de tus claves queda en `private/` (ignorado por git) y no se publica.

**IA y fase de prueba:** el trabajo de **LAN/online netplay**, **relay privado**, **lobby dentro del juego**,
**herramientas de rollback/snapshot** y el **launcher de Linux** se desarrolló a partir del juego local usando
**modelos de IA gratuitos**, dirigido y probado por una persona. El port y sobre todo el netplay/online **siguen en
fase de prueba**; puede haber errores. El código es abierto bajo licencia MIT.

### El launcher (Linux/PC)

`p4au_launcher` es una interfaz gráfica SDL3, ejecutable separado, dibujada con la misma fuente 8×8 que el menú F1 y
el lobby. Se arranca con:

```bash
bash games/p4au/tools/launcher_gui.sh
```

Pestañas:

- **JUGAR:** modo **SIN RED** u **ONLINE (relay)**, usuario de `users.txt` (cada jugador en red debe usar uno
  **distinto** para no compartir guardado) y, en online, solo la dirección del relay (`ip:puerto`). La **sala** y el
  rol **HOST/CLIENT** se eligen después en el lobby dentro del juego.
- **TECLADO:** reasigna teclas de **Jugador 1** (`keymap.txt`) y **Jugador 2** (`keymap2.txt`), con captura, valores
  por defecto y recarga; guarda al instante.
- **COMPILAR:** ejecuta `build_pc.sh` en segundo plano y muestra la salida en vivo.
- **INSTALAR:** elige tu **ROM** (`.nsp`/`.xci`), **prod.keys** y opcionalmente **title.keys** con su explorador de
  archivos propio; **PREPARAR E INSTALAR** ejecuta `prepare_pc.sh` (importar + recompilar + shaders) y
  `build_pc.sh`. La casilla opcional omite la reimportación de ~15 GB y solo recompila/traduce/compila.

Al pulsar JUGAR fija las mismas variables que el launcher de terminal (`NX_DATA_ROOT`, `NX_USER`, `NX_MEM_LIMIT_GB=10`,
`NX_GPU=discrete`, `NX_FPS_CAP=60`, `NX_SHOW_FPS=1`, `NX_HANDHELD=1`, `NX_LOG`), añade `NX_NET_LOBBY=1` y
`NX_NET_RELAY=<dirección>` en online, y sustituye su proceso por el del juego (`execv`). El launcher de terminal
(`games/p4au/tools/launcher.sh`) sigue disponible con los modos LAN directos. El relay se arranca aparte con
`games/p4au/tools/run_relay.sh`.

### Multijugador: LAN y online con relay

El netplay parte del juego local y mantiene la simulación determinista: semilla compartida por sesión (la genera el
host y viaja en el `Accept`), reloj virtual fijo de 1/60 s en `runtime/src/netplay/determinism.cpp`, RNG sincronizado
(`GenerateRandomBytes` con semilla de sesión), cargas de archivos sincronizadas e intercambio de inputs frame a frame.
Los hashes de estado detectan desync. Está pensado sobre todo para **Versus (dos humanos, 1 vs 1)**; Historia y Arcade
no están auditados para red.

**LAN directa (launcher de terminal):** en los modos 2 y 3 uno es host (`NX_NET_HOST=1`) y escucha en UDP 27015 (o el
puerto elegido); el otro se une (`NX_NET_JOIN=<ip>`, `NX_NET_PORT=<puerto>`). El host manda inputs y confirma el avance
de frames en lockstep. Usad usuarios distintos. El launcher gráfico se centra en el relay porque no exige que las dos
máquinas se alcancen directamente.

**Online con relay privado:**

```
host ──┐                          ┌── client
       ├──►  netplay_relay  ──────┤
       │  empareja una sala y    │
       │  reenvía paquetes NXNP   │
       │  (+ latencia / jitter)   │
```

`netplay_relay` (`tools/netplay_relay/relay.cpp`, target `netplay_relay`) es un servidor UDP que empareja un **host**
y un **cliente** para una **sala** con nombre y reenvía los paquetes del juego en ambos sentidos. **No interpreta** el
tráfico del juego: el control usa el magic `RLY\x01` (registro host/join, lista de salas, emparejamiento, rechazo) y
el tráfico de juego mantiene su protocolo `NXNP`. Puede añadir **latencia** y **jitter** configurables para probar. Una
vez emparejados, el juego ve al relay como su peer y la autenticación existente sigue valiendo.

Arrancar el relay (en una máquina, un VPS o aparte del launcher):

```bash
bash games/p4au/tools/run_relay.sh                 # UDP 27016, sin latencia artificial
bash games/p4au/tools/run_relay.sh 27016 40 15     # puerto 27016, +40 ms de latencia, ±15 ms de jitter
# o directamente:
private/p4au/build/netplay_relay --port 27016 --latency 40 --jitter 15
```

Después, los dos jugadores:

1. Arrancan el mismo relay (`netplay_relay` o `run_relay.sh`).
2. Abren el launcher gráfico, eligen **ONLINE (relay)**, escriben **el mismo relay `ip:puerto`** y pulsan **JUGAR**.
3. Antes de arrancar el juego se abre el **lobby** (`NX_NET_LOBBY=1`, `runtime/src/netplay/lobby.cpp`): se escribe la
   dirección del relay (ya rellena desde el launcher), se pulsa **ACTUALIZAR** para ver salas activas, se escribe el
   nombre de sala y se elige **CREAR SALA (HOST)** o **UNIRSE (CLIENT)**.
4. El lobby solo explora y configura el entorno; `netplay::start()` hace el emparejamiento real al arrancar el guest.
   Cada jugador debe usar un usuario **distinto** (`NX_USER`). Tras emparejarse, host y cliente intercambian inputs en
   lockstep.

Variables de entorno para uso manual/avanzado:

| Variable | Quién | Qué es |
| --- | --- | --- |
| `NX_NET_LOBBY=1` | ambos | Abre el lobby de salas antes de arrancar el guest |
| `NX_NET_RELAY=ip:puerto` | ambos | Dirección del relay (activa el modo relay) |
| `NX_NET_ROOM=nombre` | ambos | Nombre de sala si se salta el lobby (por defecto `default`) |
| `NX_NET_HOST=1` | host | Rol host |
| `NX_NET_JOIN=1` | cliente | Rol cliente (la dirección sale de `NX_NET_RELAY`) |
| `NX_NET_PORT` | LAN directa | Puerto UDP P2P directo (no se usa en relay) |
| `NX_NET_DELAY=n` | ambos | Delay de input en frames (1..30) |
| `NX_NET_LOCAL_PAD=0\|1` | ambos | Slot local que manda este proceso: 0 = teclado P1 + mando 1, 1 = mando 2 + teclado P2 |

Comportamiento y límites actuales:

- **Desync:** si un hash de estado difiere en combate, ambos peers se congelan en el sitio con un punto parpadeante
  arriba a la derecha y el log registra los dos hashes. El botón **NETPLAY** del menú F1 aborta; si nadie aborta, la
  sesión termina sola a los 30 s y el juego sigue solo.
- **Peer en silencio:** tras 5 s sin paquetes la sesión se mantiene hasta 30 s con los frames alineados; el cliente
  reintenta el join cada 5 s y puede reanudar donde se quedó. Un `Disconnect` explícito termina la sesión.
- **Una sesión terminada no se reanuda:** para volver a jugar en red hay que reiniciar los dos juegos.
- **Guardados:** los peers intercambian un hash FNV-1a de `bbsave.dat`; si difiere aparece un aviso en el log porque
  categorías, opciones y desbloqueos pueden no coincidir y el combate puede desincronizarse.
- **Lobby:** las salas activas muestran tráfico en los últimos 3 s; las inactivas se marcan como inactivas.
- **Online oficial del juego:** los servidores originales no existen; el runtime avisa una vez en el log y remite al
  lobby del relay del launcher.
- **Espectadores:** no implementados; el protocolo es 1 a 1.
- **Frame skipping:** compatible, porque solo cambia lo que se dibuja, nunca la memoria del juego.
- **Netcode rollback:** la fase 1 (framework de predicción/rebobinado, `runtime/src/netplay/rollback.h`) y la fase 2
  (snapshots reales de memoria del invitado + contadores deterministas, `runtime/src/netplay/snapshot.{h,cpp}`, hooks
  `NX_SNAP_SAVE`/`NX_SNAP_LOAD`) están implementadas y probadas. El rollback vivo (fase 3, rebobinar el hilo
  principal nativo) está diseñado pero **no implementado**; el netplay actual sigue siendo lockstep con delay de input.

Más detalles técnicos: [docs/netplay-relay.md](docs/netplay-relay.md) y
[docs/netplay-rollback.md](docs/netplay-rollback.md). Tests: `ctest -R netplay`, `ctest -R relay_list`, y modos
`relay`, `desync` y `soak` de `netplay_test`.

### Dependencias de Linux

Probado en Linux x86-64 con Vulkan 1.3. Paquetes del sistema necesarios:

| Dependencia | Para qué sirve |
| --- | --- |
| `clang` / `clang++`, `cmake` (3.25+), `ninja`, `pkg-config`, `patch`, `git`, `curl`, `tar`, `xz` | Herramientas de compilación y preparación |
| `SDL3` (desarrollo) | Ventana, entrada, audio y el launcher gráfico |
| Cargador Vulkan + cabeceras 1.4.357 (el script descarga las exactas en `private/third_party/`) | Runtime NVN → Vulkan |
| **FFmpeg (librerías de desarrollo)** (`libavcodec`, `libavformat`, `libavutil`, `libswscale`, `libswresample`) | **Dependencia de vídeo obligatoria:** decodifica las películas MP4 H.264/AAC de P4AU en Linux (se recomienda FFmpeg 6+) |
| Python 3 + `venv` (`capstone lz4 zstandard fonttools`) | Importador/recompilador y herramientas de shaders |
| `.NET SDK 10` + código del traductor de shaders Ryubing/Ryujinx | Traducción Maxwell → SPIR-V (lo descarga `setup_linux.sh`) |
| `libopus 1.5.2` | Decodificador de audio `hwopus` (lo descarga `setup_linux.sh`) |

Instala los paquetes del sistema con el gestor de tu distribución:

```bash
# Debian / Ubuntu (si tu versión no tiene libsdl3-dev, compila SDL3 desde fuentes, ver docs/BUILD.md)
sudo apt install build-essential clang cmake ninja-build pkg-config patch git curl tar xz-utils \
    python3 python3-venv libsdl3-dev libvulkan1 libvulkan-dev \
    libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev spirv-tools

# Arch Linux / CachyOS / Manjaro
sudo pacman -S --needed base-devel clang cmake ninja pkgconf patch git curl tar xz \
    python sdl3 vulkan-icd-loader vulkan-headers ffmpeg spirv-tools

# Fedora (para códecs completos de FFmpeg puede que necesites ffmpeg-devel de RPM Fusion en vez de ffmpeg-free-devel)
sudo dnf install clang cmake ninja-build pkgconf-pkg-config patch git curl tar xz \
    python3 SDL3-devel vulkan-loader vulkan-devel ffmpeg-free-devel spirv-tools
```

O deja que el script de preparación detecte tu gestor de paquetes e instale las dependencias:

```bash
bash tools/setup_linux.sh --system   # instala paquetes del sistema (pide sudo) + herramientas privadas
```

Sin `--system` solo prepara las herramientas de usuario en `private/` (venv de Python, Vulkan-Headers 1.4.357,
libopus 1.5.2, .NET SDK 10.0.401 y el checkout de Ryubing) y comprueba que FFmpeg/SDL3 estén presentes:

```bash
bash tools/setup_linux.sh
```

**FFmpeg es obligatorio para compilar en Linux.** CMake lo localiza con `pkg-config` y se detiene con un mensaje claro
si faltan las librerías de desarrollo; sin ellas no se pueden decodificar las películas. Comprueba con:

```bash
pkg-config --modversion libavcodec libavformat libavutil libswscale libswresample
```

### Compilar y ejecutar en Linux

```bash
# Una vez: importa tu dump, recompila main/sdk y traduce shaders (~15.5 GB en private/p4au)
bash games/p4au/tools/prepare_pc.sh <prod.keys> <title.keys> <game.nsp>

# Compila p4au, p4au_launcher y netplay_relay en private/p4au/build
bash games/p4au/tools/build_pc.sh

# Abre el launcher gráfico
bash games/p4au/tools/launcher_gui.sh
```

Si `private/p4au` ya está preparado, basta con `build_pc.sh` para recompilar. Los ejecutables quedan en
`private/p4au/build/`: `p4au`, `p4au_launcher` y `netplay_relay`; los datos/logs están en `private/p4au/`. Los flags
`NX_OPT3=ON` y `NX_LTO=ON` son opcionales y no tocan el determinismo de coma flotante (`-ffp-contract=off` sigue
activo).

### Créditos y licencia

- Runtime: [SwitchGamesRecomp / Super Mario Bros. Wonder Recomp](https://github.com/BelmanteGu/SuperMarioWonderRecomp)
  de BelmanteGu (Projeto Belmante), MIT.
- Traducción de shaders: traductor de shaders de Ryujinx (Ryubing), MIT.
- Decodificación de vídeo: [FFmpeg](https://ffmpeg.org/) (libavcodec, libavformat, libavutil, libswscale,
  libswresample).
- Decodificación Opus: [libopus](https://opus-codec.org/) (BSD-3-Clause).
- Como el proyecto original, este port se escribió con bastante asistencia de IA dirigida y probada por una persona; el
  netplay LAN/online, relay, lobby, herramientas de rollback y el launcher de Linux se hicieron con modelos de IA
  gratuitos y siguen en fase de prueba.

Licencia MIT, ver [LICENSE](LICENSE). Avisos de terceros: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
