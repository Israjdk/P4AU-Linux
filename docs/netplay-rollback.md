# Netcode rollback para P4AU — diseño y plan

> Estado: propuesta. Nada de esto está implementado todavía; `netplay.cpp` es lockstep con delay de input.
> Este documento describes *cómo* se armaría rollback sobre la arquitectura actual, qué hay ya, y qué falta.

## 1. Qué hay hoy (el punto de partida)

- **Lockstep con delay de input** (`runtime/src/netplay/netplay.cpp`): el host espera el input remoto de cada
  frame (timeout 30 ms) y manda `FrameAdvance`; el client espera esa confirmación. No hay predicción ni
  rollback: la latencia se paga entera (≈ RTT + delay).
- **Modo determinista** (`runtime/src/netplay/determinism.cpp`): reloj virtual del hilo principal = 1/60 s por
  frame presentado, carga de ficheros sincronizada (cada present espera a que los loaders estén idle), RNG
  (`GenerateRandomBytes`) y reloj de calendario fijos por sesión (semilla compartida). **Esto es la base de
  cualquier netcode determinista y ya está hecho y probado** (los dos peers convergen: `state_hash()` coincide).
- **Detección de desync** (`games/p4au/game.cpp: battle_state`): lee el reloj de ronda (`main+19d1ac0`), vida y
  posición de los dos personajes (heap vía `main+183ac40`) y los 4 Mersenne Twister (`main+68b358`);
  `state_hash()` los hashea (FNV-1a). Sirve para *detectar* desync, **no** para guardar/restaurar estado.

## 2. Qué es rollback y qué se gana

En vez de esperar el input del remoto (delay fijo), cada peer **predice** el input remoto (el último conocido, o
neutral) y **simula ya**. Cuando llega el input real y difiere del predicho, se **rebobina** al último snapshot
correcto y se **re-simula** hacia adelante con el input correcto.

- **Gano:** la latencia percibida baja a ~1 frame de predicción en vez del RTT completo. En un juego de pelea es
  la diferencia entre jugarse a distancia y jugarse bien.
- **Coste:** necesitas guardar y restaurar el estado de simulación de forma **barata y determinista**, y poder
  re-simular N frames.

## 3. La pieza que falta: snapshot/restore del estado nativo

El juego corre **nativo** (NCE): el código ARM64 real se ejecuta en la CPU del host, y *"guest pointers are host
pointers"* (`runtime/src/platform.h`): la memoria del juego es memoria del host en direcciones fijas. Para
rebobinar necesitas, en una frontera de frame:

1. **Memoria huésped escribible**: la imagen de `main` (data+bss) y el heap (objetos de personaje, los 4 MT, …).
   `NX_DET_SNAP` (determinism.cpp) ya vuelca la imagen de `main` a disco como ayuda de depuración — es el germen
   del snapshot.
2. **Estado de los subsistemas deterministas**: el reloj virtual (`g_virtual`), el estado de los streams RNG
   (splitmix64 de `GenerateRandomBytes`, y los MT del juego), y `g_frame`.
3. **Estado de CPU del hilo principal**: registros, pila y TLS.

## 4. Por qué el present es el punto de snapshot natural

- `nvnQueuePresentTexture` (`nvn_queue.cpp`) es **HLE**: el juego llamó al runtime. En ese punto el hilo principal
  huésped está ejecutando código del runtime, y el runtime **recibe sus registros** (`CPU& c`). Es un hook natural
  para capturar el estado del hilo principal sin mecanismo extra.
- `det::on_present()` ya espera a que **todos los loaders estén idle** (`wait_loaders`). O sea, en el present los
  hilos auxiliares (carga, save workers) están bloqueados. Snapshot = *hilo principal activo + memoria +
  contadores*. Esto hace el snapshot mucho más tractable que un checkpoint genérico del proceso.

## 5. Las partes difíciles (siendo honestos)

1. **Capturar/restaurar los registros del hilo principal.** En el present tienes `CPU& c`, pero para rebobinar
   desde un snapshot viejo hay que devolver el hilo a ese punto. Con un hilo nativo ya en marcha, restaurar solo
   la memoria no alcanza: el PC del hilo sigue en el frame presente. O hay que guardar/restaurar también el estado
   de CPU, o diseñar para que el runtime controle el loop de frames y re-simule sin depender del PC del hilo.
2. **Re-simulación.** Tras restaurar la memoria del frame F, el juego debe volver a correr F+1..F+N con los inputs
   corregidos. Si el hilo principal nativo ya avanzó, hay que rebobinar su *ejecución*, no solo su memoria. Este
   es el núcleo duro.
3. **Efectos secundarios de GPU/render.** Re-simular frames vuelve a emitir draws. Decide si se renderiza durante
   el rollback (coste) o se salta y se pinta solo el frame final corregido. El estado NVN (buffers, texturas,
   pipelines) tiene que ser re-derivable desde el estado del juego.
4. **Hilos auxiliares no deterministas.** Todo lo que el juego haga entre presents que no esté sincronizado romperá
   el rollback. El modo determinista ya ataca la carga y el reloj; hay que auditar el resto (audio, etc.).

## 6. Plan por fases (de menor a mayor riesgo)

| Fase | Qué | Riesgo | Se puede validar con |
|---|---|---|---|
| **0** | Ajustar el delay de input al mínimo jugable y medir. El lockstep ya es estable. | bajo | jugabilidad actual |
| **1** | **Framework de rollback sin estado real**: buffer de inputs con delay, predicción, detección de mismatch, loop de re-simulación e interfaz enchufable `save_state()/load_state()`. | bajo | un **simulador determinista de estado** en test (como `tests/netplay_test.cpp`), con latencia inyectada, para validar la lógica de rollback |
| **2** | **Snapshot real de memoria**: `save_state/load_state` sobre la imagen de `main` + heap + contadores deterministas, con hook en el present. | medio | prueba: *snapshot en F → restaurar → re-simular 1 frame* debe dar el mismo `state_hash` que *correr F→F+1 sin rollback* |
| **3** | **Estado de CPU + re-simulación multi-frame**: capturar/restaurar el hilo principal y hacer rollback real. | **alto** (investigación de sistemas) | desync tests + jugabilidad |
| **4** | Pulido: render durante rollback, predicción avanzada, límite de rollback, métricas (frames rebobinados/segundo). | medio | métricas + Sensitivity |

## 7. Recomendación

El modo determinista ya es la parte conceptualmente difícil y está hecho. **Empieza por la Fase 1** (framework de
rollback testeable, sin tocar el juego) **y la Fase 2** (snapshot de memoria, verificable con `state_hash`). La
Fase 3 es la investigación real: no intentes rollback completo de golpe.

La Fase 1 y el relay privado de pruebas encajan bien. **El relay ya existe** (`tools/netplay_relay`, modo relay en
`netplay.cpp` vía `NX_NET_RELAY`): empareja host y cliente por sala y les reenvía los paquetes con latencia/jitter
configurables, así la predicción y el rollback se exercitan en una sola máquina o a través de un servidor propio, sin
necesitar dos máquinas físicas ni dos dumps del juego configurados. Details: [netplay-relay.md](netplay-relay.md).