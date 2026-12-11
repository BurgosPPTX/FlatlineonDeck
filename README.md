# FlatlineonDeck

Plugin de [Decky Loader](https://decky.xyz) para Steam Deck que hace que cada frame se quede en pantalla **al menos** el tiempo de la meta y nunca menos. Con la pantalla a 90 Hz puedes elegir entre tres metas: **30, 45 o 90 FPS**. Cada frame dura como mínimo **33,33, 22,22 u 11,11 ms**, respectivamente, y nunca menos. También hay modos de pantalla a **80 Hz** (40 y 20 FPS) y a **60 Hz** (60 y 30 FPS).

> [!WARNING]
> **Proyecto vibecodeado.** Casi todo el código lo escribió una IA (Claude, de Anthropic) a partir de las pruebas y las indicaciones de su autor en una Steam Deck OLED. El código no ha pasado ninguna auditoría y solo se ha probado en una Deck OLED con SteamOS 3.9, sobre todo con Uncharted 4 (Uncharted: Colección Legado de los Ladrones, DirectX 12). Incluye una capa Vulkan que se carga dentro del proceso del juego. Los juegos con anticheat pueden no llevarse bien con ella, igual que con MangoHud. Úsalo bajo tu responsabilidad.

---

## Qué problema resuelve

En SteamOS, todos los limitadores habituales (el de Steam, MangoHud y `DXVK_FRAME_RATE`) siguen un **calendario**. Si un frame llega tarde, los siguientes se adelantan para recuperar el ritmo. En el overlay de Steam (nivel 4) se ve en la línea **App**: un frame de 44 o 66 ms seguido de otros de 11 o 22 ms. En pantalla, eso es un tirón.

FlatlineonDeck pide lo contrario. Si un frame llega tarde, se queda más tiempo en pantalla, pero **los siguientes no se adelantan**. El frametime puede subir por encima de la meta cuando el hardware no llega, pero nunca baja de ella.

| Pantalla | Meta | Refrescos por frame | Frametime mínimo |
|---|---|---|---|
| OLED 90 Hz | 90 FPS | 1 | 11,11 ms |
| OLED 90 Hz | 45 FPS | 2 | 22,22 ms |
| OLED 90 Hz | 30 FPS | 3 | 33,33 ms |
| OLED 80 Hz *(sin probar)* | 40 FPS | 2 | 25 ms |
| OLED 80 Hz *(sin probar)* | 20 FPS | 4 | 50 ms |
| OLED o LCD 60 Hz *(sin probar)* | 60 FPS | 1 | 16,67 ms |
| OLED o LCD 60 Hz *(sin probar)* | 30 FPS | 2 | 33,33 ms |

La frecuencia se elige en el plugin (*Ritmo → Frecuencia de pantalla*), y hay que poner la misma en Steam → Rendimiento. El plugin avisa si no coinciden. La LCD solo admite el modo de 60 Hz.

**La meta es siempre un divisor exacto de la frecuencia de la pantalla.** A 90 Hz, eso da 90, 45 y 30 FPS: cada frame ocupa 1, 2 o 3 refrescos enteros, y por eso puede durar exactamente lo mismo siempre. Una meta que no divide a los Hz (por ejemplo 40 FPS a 90 Hz, que serían 2,25 refrescos) obligaría a alternar frames de 2 y 3 refrescos, que es justo el tirón que se quiere evitar. Por eso el plugin solo ofrece divisores.

Probado con **30, 45 y 90 FPS a 90 Hz**. Con la **meta igual a los Hz** (90 FPS a 90 Hz, 60 a 60 Hz; 1 refresco por frame) la capa da a cada frame su propio refresco y frena al juego hasta poco antes de él, sin empujar al refresco siguiente los frames que llegan a tiempo (v1.5.1). Entre la v1.3.2 y la v1.5.0 la capa solo medía a esta meta y no limitaba: gamescope no frena al juego, así que la línea App bajaba de 11,11 ms y el compositor descartaba frames. Ten en cuenta que 90 FPS solo quedan planos si el juego aguanta 90 de verdad. Si no llega, los frames salen de 11, 22 o 33 ms según toque, y no hay limitador que lo arregle: para eso están 45 y 30. Pendiente probar los modos de 80 Hz (40 / 20 FPS) y de 60 Hz (60 / 30 FPS).

## Cómo funciona

FlatlineonDeck tiene dos partes:

1. **El plugin de Decky** (`main.py`, `src/`). Genera el **comando de lanzamiento** del juego con la meta y los DLLs de tus mods, instala la capa y, si quieres, configura la gráfica de rendimiento de Steam. **No toca nada al abrir ni al cerrar juegos.**
2. **Una capa Vulkan propia** (`layer/flatline_layer.cpp`). Es la que marca el ritmo. Solo se activa en los juegos que llevan `FLATLINE_LAYER=1` en el comando.

### La capa Vulkan

Sirve para todo lo que presenta con Vulkan: DirectX 9-12 en Proton (DXVK y VKD3D-Proton) y juegos Vulkan nativos.

1. **Se alinea con la pantalla.** La capa Vulkan de gamescope ofrece a los juegos la extensión `VK_GOOGLE_display_timing`. FlatlineonDeck la activa y lee a qué hora se mostró de verdad cada frame. Con eso conoce la rejilla de refrescos de la pantalla.
2. **Pone un mínimo, no un calendario.** A cada frame le pide al compositor que no lo muestre antes del refresco *último mostrado + N* (`desiredPresentTime`). Antes de soltarlo comprueba cuándo se mostró de verdad el anterior: si la GPU lo terminó tarde y salió un refresco después, este también se retrasa. Si el anterior aún no ha salido, espera al menos hasta *próximo refresco + N*.
3. **Frena al juego** en la CPU hasta poco antes de ese refresco, para que no fabrique frames de más.
4. **Mide la pantalla.** Con `FLATLINE_DEBUG=1` escribe cada ~5 s el intervalo real entre frames mostrados: mínimo, máximo, cuántos bajaron de la meta y cuántos llegaron tarde. Es una lectura tipo RivaTuner, pero medida en la pantalla.

Si `VK_GOOGLE_display_timing` no está disponible, la capa usa un temporizador. No se alinea con la pantalla, pero tampoco recupera el retraso.

**Hilo de presentación (v1.6, activado por defecto desde la v1.7).** Con `FLATLINE_THREAD=1`, el paso 3 cambia: la capa ya no frena al juego dentro de `vkQueuePresentKHR`. El juego entrega el frame y sigue con el siguiente, y un hilo de la capa lo suelta a gamescope siempre a la misma hora antes de su refresco. La CPU y la GPU del juego trabajan en paralelo, como en el modo cola, y además los frames le llegan a gamescope a ritmo fijo, así que la línea **App** queda plana. Como mucho hay un frame en espera: si el juego trae otro, espera a que salga el anterior. Como Vulkan no deja usar la misma cola ni la misma swapchain desde dos hilos a la vez, en este modo la capa también ordena `vkQueueSubmit`, `vkQueueWaitIdle`, `vkDeviceWaitIdle` y `vkAcquireNextImageKHR`. Gasta algo de CPU: el hilo espera en activo el último medio milisegundo antes de soltar cada frame.

**Línea App ≥ meta (v1.7, con el hilo).** Gamescope mide la línea **App** del overlay cuando cada frame queda *listo*, es decir, cuando termina su trabajo de GPU (`commit_t::Signal` → `mangoapp_nudge_app_frame`), no cuando la capa lo entrega ni cuando sale en pantalla. Si un frame se entrega a su hora pero la GPU lo termina 2 ms después, la línea App marca 35,3 ms y el siguiente 31,3 ms, aunque en pantalla los dos duren 33,33. Por eso, con el hilo, la capa pone justo detrás de cada frame un envío vacío a la GPU (un *puente* que espera a los semáforos del juego y señala un semáforo y una fence propios). El hilo espera a esa fence antes de entregar el frame, así que gamescope lo recibe terminado y la hora de la línea App es la de la entrega. Entre dos entregas pasa siempre al menos la meta: si un frame termina tarde, se entrega tarde y los siguientes no se adelantan. La línea App puede subir ese frame, pero no baja de la meta. Solo queda el ruido de microsegundos de la propia medida de gamescope (33,32-33,34 ms). La capa también mide el periodo real de la pantalla con los refrescos que informa gamescope: un periodo nominal un poco distinto del real haría que las entregas se fueran retrasando hasta perder un refresco. `FLATLINE_APP=0` desactiva esta regla.

---

## Cómo se llegó hasta aquí

Antes de la capa se probaron varias vías que no funcionaron. Quedan documentadas aquí porque explican por qué el diseño es así.

1. **Átomo X `GAMESCOPE_FPS_LIMIT` (v0.1-v0.5).** El plugin escribía el límite con `xprop`, como hacían algunos plugins antiguos. En SteamOS 3.9, gamescope recibe el valor pero no limita con él. Un diagnóstico propio lo confirmó: valor escrito y leído correctamente en el canal de Steam, y el juego sin limitar.
2. **El canal de Steam: `gamescope_control` (v0.6).** Leyendo el código de gamescope apareció el protocolo Wayland privado `gamescope_control` y su orden `set_app_target_refresh_cycle(fps, flags)`, que es lo que usa el limitador de Steam. Se implementó un cliente Wayland mínimo en Python puro, y funcionaba. Pero el ritmo era el del limitador de Steam, con el mismo problema de recuperar retrasos. Además coincidió con cuelgues de Steam al cerrar juegos, así que se retiró.
3. **Comandos de lanzamiento: MangoHud y `DXVK_FRAME_RATE` (v0.3-v0.5).** Sí limitan, pero por calendario. Con la CPU cargada, MangoHud llegaba a 31 FPS con la meta en 30.
4. **VSync de DXVK, `dxgi.syncInterval=3` (v1.0).** Funcionó en Resident Evil 2 y no en Uncharted 4. El código de DXVK lo explica: con un intervalo mayor que 1, DXVK no retiene frames por refrescos, sino que activa un limitador a Hz ÷ N, y **solo si el juego va en ventana o ventana sin bordes**. Se mantiene en el plugin como método alternativo.
5. **Capa v1: repetir cada imagen N veces en modo FIFO (v1.1).** La idea era que cada imagen ocupara un refresco. La capa cargó bien dentro de Proton, pero el juego iba a 100 FPS. El motivo está en el código de gamescope: su capa Vulkan **convierte toda swapchain a MAILBOX** y hace el FIFO dentro del compositor sin bloquear al juego, así que las copias no frenaban nada.
6. **Capa v2: `VK_GOOGLE_display_timing` (v1.2).** La misma capa de gamescope ofrece esta extensión para pedir *no muestres antes de* y para saber cuándo se mostró cada frame. Con eso funcionó en Uncharted 4.
7. **Corrección v1.3.** Aún aparecían a veces lecturas por debajo de la meta. El motivo: la capa contaba desde el refresco *pedido* y no desde el *real*. Cuando la GPU terminaba un frame tarde, el siguiente salía solo 2 refrescos después. Ahora cada frame cuenta desde cuándo se mostró de verdad el anterior.
8. **Modo cola (v1.5).** En Resident Evil 4 Remake (con REFramework) había tramos enteros con todos los frames tarde, aunque la GPU iba sobrada y con los gráficos al mínimo. La causa: en el modo normal la capa retiene cada frame hasta poco antes de su refresco, y ese frame cuenta como "en vuelo" hasta que sale. El juego no puede adelantar el siguiente, así que la CPU y la GPU trabajan **en serie** en vez de en paralelo. Con 20 ms de CPU y 25 ms de GPU (cada una cabe en 33 ms), en serie son 45 ms y siempre llega tarde. La simulación lo reproduce: 590 de 590 frames tarde, igual que el log del juego. En el **modo cola** la capa ya no retiene al juego. Este prepara frames por adelantado y la capa solo marca a cada uno a qué hora debe salir. En la simulación da 0 frames tarde, y con frames irregulares el 98 % salen exactos en la meta frente al 47 % del modo normal. A cambio, hay algo más de retraso en los controles y, muy de vez en cuando (2 de 600 en la simulación), un frame corto: cuando un frame sale tarde, el siguiente ya estaba en cola con su hora y no se puede corregir. Por eso es una opción, no el modo por defecto.
9. **Meta = Hz, de verdad (v1.5.1).** A 90 FPS a 90 Hz (o 60 a 60) el juego no quedaba limitado. La capa solo medía a esa meta porque las pruebas simulaban un compositor FIFO, que retiene al juego y nunca muestra dos frames en el mismo refresco. Gamescope hace MAILBOX: el juego no espera y, si llegan dos frames para un refresco, el nuevo sustituye al anterior. Con un compositor MAILBOX en la simulación, la v1.5.0 deja al juego a 250 FPS (App 4 ms) y 384 de 600 frames descartados. Ahora la capa asigna a cada frame el refresco siguiente al del anterior y lo suelta un margen antes, sin pedir hora al compositor. El margen empieza en medio refresco y crece si gamescope informa de un frame que salió tarde. En la simulación, a 90 y a 60 Hz: App exacto en 11,11 / 16,67 ms y 0 frames descartados.
10. **Hilo de presentación (v1.6, experimental).** El modo normal frena al juego dentro de `vkQueuePresentKHR`, así que la CPU y la GPU trabajan en serie. El modo cola lo evita, pero los frames le llegan a gamescope cuando el juego los termina, no a ritmo fijo, y a veces sale uno corto. Con un hilo propio que entrega cada frame a su hora se consiguen las dos cosas. Se probó con una simulación en tiempo real y con hilos de verdad: un compositor MAILBOX como gamescope que avisa si dos hilos tocan a la vez la cola o la swapchain, un hilo extra que hace `vkQueueSubmit` sin parar y `vkQueueWaitIdle` periódicos. Resultados: 30 FPS a 90 Hz y 40 a 80 Hz con el 100 % de los frames a ritmo fijo y exactos en pantalla, 90 a 90 Hz con el 99 %, y en el caso de RE4 (20 ms de CPU + 25 ms de GPU) 30 FPS con el 99 % exactos, frente a 24 FPS y el 38 % del modo normal. Ningún acceso simultáneo y ningún frame descartado. Durante las pruebas aparecieron dos fallos que ya están corregidos: entregar el frame en espera *ya* al vaciar por `WaitIdle` lo metía en el refresco del anterior (gamescope descartaba uno), y en Windows `sleep_for(30 µs)` dura 1-2 ms, lo que falseaba la simulación. Falta probarlo en la Deck.
11. **Línea App ≥ meta (v1.7).** El primer log de FPS en Móvil (Spider-Man Remastered, 30 FPS a 90 Hz) mostraba la línea App centrada en 33,33 ms pero con el 16 % de los frames por debajo de 33,0 y algunos de 27,6 ms, aunque la pantalla iba exacta. El código de gamescope explica por qué: la línea App es el intervalo entre los momentos en que cada frame queda listo en la GPU. La simulación lo reproduce: en modo normal, la App baja hasta 25-26 ms. Esperar a la GPU dentro del hilo del juego lo arreglaba, pero ponía su CPU y su GPU en serie y costaba muchos FPS (30 → 25, 90 → 72). Por eso la espera la hace el hilo de presentación: el juego sigue trabajando. En la simulación en tiempo real, con un juego que va justo de GPU, la línea App no baja de la meta (mínimo 33,32 / 25,00 / 16,65 / 11,10 ms, el error del reloj), el 0 % de los frames queda por debajo en más de 0,05 ms (antes, el 11-20 %), los FPS son los mismos que con el hilo sin la regla y ningún frame se descarta. Con esto, el hilo pasa a estar activado por defecto.

Cada paso se validó con pruebas simuladas en el PC y con pruebas en la Deck (overlay de Steam nivel 4, logs de Proton y vídeos).

---

## Instalación

1. Descarga el zip de la última versión en [`release/`](release/).
2. Pásalo a la Deck, por ejemplo a `~/Downloads`.
3. En modo juego, abre Decky → ⚙ → **Developer mode** activado → **Developer** → **Install Plugin from ZIP File**, y elige el zip.

## Uso

1. Menú de acceso rápido → **Rendimiento**: pantalla a **90 Hz** (60 en la LCD) y **límite de FPS de Steam desactivado**. El panel avisa si los Hz no son los correctos.
2. En FlatlineonDeck:
   - **Ritmo → Frecuencia de pantalla:** 90, 80 o 60 Hz. Pon la misma en Rendimiento.
   - **Ritmo → Meta:** por ejemplo, 30 FPS.
   - **Modo cola:** solo si con el modo normal el log dice que muchos frames *llegaron tarde* aunque la GPU va sobrada, como en RE4.
   - **Ritmo → Método:** *Capa FlatlineonDeck*. Pulsa **Instalar capa**; solo hace falta una vez.
   - **Mods:** marca los DLLs de tus mods (`dinput8`, `dxgi`, `d3dcompiler_47`…) o escríbelos en *Otros DLL*.
   - **Modo diagnóstico:** solo para comprobar que todo va bien; luego quítalo.
3. Pulsa **Copiar comando** y pégalo en Steam → juego → Propiedades → Opciones de lanzamiento, sustituyendo lo que haya. Si no puedes pegar en modo juego, el comando también queda en `~/Downloads/flatlineondeck-comando.txt`.

Ejemplo, para 30 FPS a 90 Hz con mods que usan `dinput8` y `dxgi`:

```
FLATLINE_LAYER=1 FLATLINE_INTERVAL=3 FLATLINE_HZ=90 DXVK_CONFIG="dxgi.syncInterval=1;dxgi.maxFrameLatency=1;d3d9.presentInterval=1;d3d9.maxFrameLatency=1" WINEDLLOVERRIDES="dinput8=n,b;dxgi=n,b" %command%
```

| Variable | Qué hace |
|---|---|
| `FLATLINE_LAYER=1` | Activa la capa en ese juego |
| `FLATLINE_INTERVAL=N` | Refrescos por frame (1-4) |
| `FLATLINE_HZ=90` | Frecuencia de la pantalla, por si gamescope tarda en informar del refresco |
| `DXVK_CONFIG=...syncInterval=1...` | DXVK presenta cada frame una vez, para que su limitador no se sume al de la capa |
| `maxFrameLatency=1` | Un solo frame en cola, para que no salgan en ráfaga |
| `WINEDLLOVERRIDES=...=n,b` | Carga los DLLs de tus mods: primero el del mod, luego el de Wine |
| `DXVK_HDR=0 PROTON_ENABLE_HDR=0` | Opción *Imagen → Desactivar HDR*: el juego no ve la pantalla como HDR y se queda en SDR. Solo en ese juego, y solo para DirectX en Proton |
| `FLATLINE_DEBUG=1`, `PROTON_LOG=1` | Modo diagnóstico: mensajes `[flatline]` en `~/steam-<appid>.log` |
| `FLATLINE_QUEUE=1` | Modo cola: el juego adelanta frames y la capa solo marca su hora. Con él, el comando no lleva `maxFrameLatency=1` |
| `FLATLINE_LIVE=1` | Lectura en vivo: cada medio segundo la capa deja sus medidas (ms con 5 decimales) en `~/.cache/flatlineondeck/` para el panel y la gráfica. El plugin lo pone por defecto |
| `MESA_LOADER_DRIVER_OVERRIDE=zink` | Solo en juegos nativos OpenGL: Mesa traduce el OpenGL del juego a Vulkan (Zink) para que la capa pueda marcar el ritmo |
| `FLATLINE_THREAD=1` | Hilo de presentación (activado por defecto): el juego entrega el frame y sigue; un hilo de la capa espera a que la GPU lo termine y lo entrega a gamescope a su hora, sin que la línea App baje de la meta. Sustituye al modo cola |
| `FLATLINE_APP=0` | Desactiva la regla de la línea App del hilo de presentación (sin puente de GPU) |
| `FLATLINE_MODE=timer` | Fuerza el modo temporizador |
| `DISABLE_FLATLINE_LAYER=1` | Desactiva la capa aunque esté instalada |

### Lectura en vivo (ms con 5 decimales)

Mientras juegas, abre el menú de acceso rápido (···) → FlatlineonDeck. Arriba del todo, **Lectura en vivo** se actualiza cada segundo:

- **Pantalla:** cuánto duró el último frame en pantalla, con el mínimo y el máximo del último medio segundo, los FPS reales, y cuántos frames salieron por debajo de la meta o llegaron tarde.
- **Línea App** (con el hilo de presentación): los intervalos entre las entregas de la capa a gamescope, que es lo que marca la línea App del overlay de Steam.
- **Meta:** N refrescos del periodo **real** de la pantalla, medido por la capa (por ejemplo, 3 × 11,11111 ms a 90,000 Hz).

Lo mide la capa dentro del juego, así que necesita `FLATLINE_LIVE=1` en el comando (*Lectura en vivo → Medir en el juego*, activado por defecto). Cada medio segundo escribe `~/.cache/flatlineondeck/live-<pid>.json` y `overlay.txt`, después de entregar el frame y fuera de los candados, para no afectar al ritmo. Al cerrar el juego, los borra.

La gráfica de Steam muestra los ms con 1 decimal y como **media de medio segundo**: es fijo en mangoapp y no se puede cambiar. Para verlos con 5 decimales encima del juego, en *Gráfica en pantalla* hay dos opciones:

- **Lectura precisa en la gráfica** (experimental): añade `custom_text=Ahora` y `exec=cat ~/.cache/flatlineondeck/overlay.txt`. mangoapp vuelve a ejecutar `exec` cada medio segundo y muestra, por ejemplo, `Ahora 33.33333 ms (33.33333-44.44444) | App 33.33310 ms`.
- **Gráfica sensible (escala automática):** `dynamic_frame_timing` y `frame_timing_detailed`. La gráfica usa el mínimo y el máximo reales en vez de 0–50 ms, con su escala visible, así que se ven variaciones de décimas o centésimas. Con un ritmo perfecto, el ruido de microsegundos también se ve grande: fíjate en los números de la escala.

### Comprobar que funciona

Con el modo diagnóstico activado, juega un rato, cierra el juego y ejecuta en Konsole:

```bash
grep -h flatline ~/steam-*.log | tail -20
```

Debería aparecer `display timing de gamescope: si`, `ritmo: rejilla de pantalla` y líneas como estas (cada una resume ~450 frames):

```
pantalla: 450 frames, minimo 33.33333 ms, maximo 44.44444 ms, meta 33.33333 ms, por debajo de la meta: 0, llegaron tarde (GPU/CPU): 3, refresco real 11.11111 ms (90.000 Hz)
linea App (entregas de la capa): 451 frames, minimo 33.33210 ms, maximo 44.45012 ms, meta 33.33333 ms, mas de 0,001 ms por debajo: 2
```

- **"por debajo de la meta"** debería ser siempre 0.
- **"refresco real"** es el periodo de la pantalla medido por la capa (ver *Precisión*, abajo). La meta son N veces ese periodo.
- **"linea App"** sale solo con el hilo de presentación: son los intervalos entre las entregas de la capa a gamescope, que es lo que marca la línea App del overlay.
- **"llegaron tarde"** son frames que el juego no terminó a tiempo. Salen por encima de la meta, y es falta de margen de hardware, no de la capa. Ayuda fijar la GPU en Rendimiento → *Control manual de frecuencia de GPU* → 1600 MHz, o bajar algún ajuste gráfico.

### Precisión: qué es exacto y qué no

- **La meta se calcula en nanosegundos.** 30 FPS a 90 Hz son 3 refrescos de 11.111.111 ns: 33,33333 ms. Los "33,3" o "33,33" que se ven en algunos sitios son solo redondeos al mostrarlo; el plugin, la gráfica y el log usan 5 decimales.
- **En pantalla, el tiempo de cada frame es exacto.** Cada frame dura N refrescos enteros, y el refresco lo marca el reloj del propio panel, no un temporizador. La capa mide ese periodo real con los instantes que informa gamescope (con al menos 2 s de muestras, el error queda en nanosegundos). Si el panel va a 89,99676 Hz en vez de 90,00000, la meta real es 33,33450 ms, y la capa la sigue. Si usara 33,33333 a la fuerza, se iría desfasando y cada pocos segundos perdería un refresco (un tirón).
- **La línea App no puede ser exacta a 5 decimales.** Gamescope la anota cuando recibe cada frame ya terminado, y ese instante depende de cuándo el sistema operativo despierta a cada programa. Eso varía unos microsegundos de un frame a otro (cuarto o quinto decimal). Ningún limitador puede eliminar esa variación, tampoco RivaTuner en Windows: si su lectura parece perfecta es porque la muestra con menos decimales. El overlay de Steam la muestra con 1 decimal. La capa admite hasta 0,02 ms por debajo en sus propias entregas para no ir acumulando retraso respecto a la pantalla; apretar más ese margen haría que, cada cierto tiempo, se perdiera un refresco en pantalla, que es justo lo que importa.

La capa se instala en dos versiones, una para juegos de 64 bits y otra para los de 32 bits (juegos nativos antiguos y juegos de Windows de 32 bits en Proton, muy comunes en DirectX 9):

| Versión | Librería | Manifiesto (`~/.local/share/vulkan/implicit_layer.d/`) |
|---|---|---|
| 64 bits | `~/.local/share/flatlineondeck/libflatline_layer.so` | `flatlineondeck.json` (`VK_LAYER_FLATLINE_pacing`) |
| 32 bits | `~/.local/share/flatlineondeck/libflatline_layer32.so` | `flatlineondeck32.json` (`VK_LAYER_FLATLINE_pacing_32`) |

El cargador de Vulkan de cada juego solo puede abrir la de su arquitectura y se salta la otra (los manifiestos llevan `library_arch`, y los cargadores antiguos simplemente no consiguen abrir la que no es suya), igual que hace MangoHud. Se activan con el mismo comando. Para quitarlas, pulsa **Desinstalar capa** en el plugin o borra esos cuatro archivos. Si vienes de la v1.9 o anterior, el panel pide **Actualizar capa** para instalar la de 32 bits.

### Método alternativo: VSync de DXVK

Solo para juegos DirectX 9, 10 y 11, y solo si el juego va **en ventana o ventana sin bordes**. No necesita la capa; usa `dxgi.syncInterval=N` y `d3d9.presentInterval=N`.

### Juegos nativos de Linux

La capa es una capa Vulkan del sistema: se carga igual en un juego nativo que en uno de Windows con Proton. Lo que cambia es el comando, porque en un juego nativo no hay DXVK, ni DLLs de mods, ni `PROTON_LOG`, ni `DXVK_HDR`.

Cómo activarlo:

1. En Steam → juego → Propiedades → **Compatibilidad**, comprueba que **no** está forzado a usar Proton (si lo está, Steam ejecuta la versión de Windows).
2. En el plugin, **Ritmo → Tipo de juego → Linux nativo**. El método pasa a ser la capa (es el único que existe aquí) y se ocultan las opciones de Windows (mods y HDR).
3. Elige la frecuencia y la meta como siempre, instala o actualiza la capa, **Copiar comando** y pégalo en las opciones de lanzamiento del juego.

El comando queda así (30 FPS a 90 Hz, con el hilo de presentación y la lectura en vivo):

```
FLATLINE_LAYER=1 FLATLINE_INTERVAL=3 FLATLINE_HZ=90 FLATLINE_THREAD=1 FLATLINE_LIVE=1 %command%
```

**Vulkan u OpenGL.** La capa solo ve juegos que presentan con Vulkan. Muchos juegos nativos usan OpenGL; para esos, activa **El juego usa OpenGL (Zink)**, que añade `MESA_LOADER_DRIVER_OVERRIDE=zink`: Mesa traduce el OpenGL del juego a Vulkan y lo presenta con una swapchain de Vulkan, que la capa sí ve. Es experimental: algún juego puede ir más lento o fallar con Zink; si pasa, quítalo.

**Cómo saber si funciona.** Juega un momento y abre el panel: si la **Lectura en vivo** muestra números, la capa está marcando el ritmo en ese juego. Si no aparece nada con un juego nativo, lo más probable es que use OpenGL: activa la opción de Zink, vuelve a copiar el comando y prueba otra vez.

**Juegos Flatpak** (por ejemplo Zelda 64: Recompiled instalado desde Discover). Un Flatpak vive aislado: no ve la capa de `~/.local/share` ni puede escribir la lectura en vivo en `~/.cache`. En el plugin, con *Tipo de juego → Linux nativo*, la sección **Juego Flatpak** lo resuelve:

1. **Buscar apps Flatpak**, elige el juego y pulsa **Aplicar a esta app**. El plugin:
   - copia la capa a `~/.var/app/<id>/data/flatlineondeck/` y su manifiesto a `~/.var/app/<id>/data/vulkan/implicit_layer.d/` (dentro de la app, ahí es donde busca capas su cargador de Vulkan);
   - le da acceso a `~/.cache/flatlineondeck` (`flatpak override --user --filesystem=~/.cache/flatlineondeck:create`);
   - guarda en la app las variables de la capa (`flatpak override --user --env=FLATLINE_LAYER=1 ...`).
2. **No hace falta tocar las opciones de lanzamiento** del acceso directo: abre el juego desde Steam en modo juego y mira la Lectura en vivo.
3. Si cambias la meta u otro ajuste, pulsa **Aplicar de nuevo**. **Quitar de esta app** borra la capa de la app y deshace los dos `override`.

Mientras esté aplicada, la capa se activa siempre que abras esa app, también desde el escritorio (ahí, sin gamescope, va en modo temporizador).

**Límites.**
- Juegos de **64 y 32 bits** desde la v1.10 (antes, solo 64: un juego de 32 bits no podía cargar la capa).
- En juegos nativos, `FLATLINE_DEBUG=1` escribe en la salida de error del juego, que Steam no guarda en un archivo fácil de encontrar. Para comprobar la capa, usa la Lectura en vivo.
- Probado solo en simulación; aún no en la Deck con un juego nativo.

## Gráfica en pantalla (opcional)

El plugin puede reescribir la configuración de `mangoapp`, el overlay de rendimiento de Steam:

- **Estilo** mínimo o completo, y **posición**.
- **0.1% y 0.01% low** (`fps_metrics`).
- **Aviso de meta:** muestra `Meta 33.33333 ms` y colorea los FPS: verde en la meta, naranja si no llega, rojo si va más rápido.
- **Lectura precisa en la gráfica** y **gráfica sensible:** ver *Lectura en vivo*, arriba.

Al apagarla se restaura lo que tenía Steam.

---

## Compilar

### Plugin

Necesita Node 18+ y pnpm.

```bash
./scripts/package.sh          # Linux  -> release/FlatlineonDeck-vX.Y.Z.zip
```
```powershell
.\scripts\package.ps1         # Windows -> release\FlatlineonDeck-vX.Y.Z.zip
```

### Capa Vulkan

Necesita [Zig](https://ziglang.org), que compila para Linux también desde Windows, y las cabeceras [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) descomprimidas en `layer/third_party/extract/Vulkan-Headers-main/`.

```bash
./layer/build.sh /ruta/a/zig  # -> bin/libflatline_layer.so (x86_64) y bin/libflatline_layer32.so (x86), glibc >= 2.17
python -I layer/elfcheck.py bin/libflatline_layer.so bin/libflatline_layer32.so
```

Las librerías solo dependen de la glibc del sistema y solo exportan `vkNegotiateLoaderLayerInterfaceVersion`. `layer/elfcheck.py` lo comprueba en las dos (arquitectura, símbolos exportados, glibc 2.17 como máximo y que no necesitan otras librerías) y falla si algo no cuadra.

### Pruebas de la capa

`layer/test_layer.cpp` compila la capa junto a un driver Vulkan y un compositor simulados. La rejilla es de 90 Hz, el juego tarda entre 10 y 70 ms por frame y la GPU a veces termina después del refresco pedido. La prueba comprueba que **ningún frame mostrado baja de N refrescos**, para N = 1-4 y en los dos modos.

Incluye además una pantalla que no va a 90,000 Hz justos (89,99676 Hz) con `FLATLINE_HZ=90`: la capa debe medir el periodo real con error de 5 ns como mucho y, en pantalla, cada frame debe durar exactamente N refrescos reales.

```bash
zig c++ -std=c++17 -I layer/third_party/extract/Vulkan-Headers-main/include layer/test_layer.cpp -o test_layer && ./test_layer
```

`layer/test_thread.cpp` prueba el hilo de presentación en tiempo real, con hilos de verdad y con la línea App medida como gamescope (cuando cada frame queda listo). Comprueba que nunca hay dos hilos a la vez en la cola ni en la swapchain, que tras `vkQueueWaitIdle` y al destruir la swapchain ya se entregó todo, que la línea App no baja de la meta, que en pantalla ningún frame dura menos y que se borran los semáforos y fences del puente. Compara un juego que va justo de GPU (como Spider-Man) en modo normal, con el hilo sin la regla y con la regla. En Windows hace falta `-lwinmm`.

```bash
zig c++ -std=c++17 -O1 -I layer/third_party/extract/Vulkan-Headers-main/include layer/test_thread.cpp -o test_thread -lwinmm && ./test_thread
```

Las dos simulaciones se pueden compilar también como programa de 32 bits (con `zig c++ -target x86-windows-gnu ...`, que es como se probó la v1.10 en Windows) para probar la lógica de la capa con punteros de 32 bits, como en un juego de 32 bits.

### Pruebas del plugin

`tests/test_backend.py` prueba `main.py` con un módulo `decky` falso: frecuencias y metas, el archivo del comando, la gráfica (con la meta a 5 decimales y la vuelta a la configuración de Steam) y la instalación de la capa.

```bash
python -I tests/test_backend.py
```

## Estado

- Probado en una **Steam Deck OLED con SteamOS 3.9**, sobre todo con Uncharted 4 (Uncharted: Colección Legado de los Ladrones, DirectX 12).
- Metas probadas: **30, 45 y 90 FPS con la pantalla a 90 Hz**. Pendiente probar otras frecuencias de pantalla.
- La **v1.3.1** (cuenta desde el refresco real) pasa las pruebas simuladas, pero aún falta confirmarla en la Deck.
- No probado en la Deck LCD ni con juegos nativos de Linux (Vulkan, OpenGL con Zink ni Flatpak).
- La versión de **32 bits** de la capa (v1.10) pasa las simulaciones compiladas como programa de 32 bits, pero aún no se ha probado en la Deck con un juego de 32 bits.
- El **hilo de presentación con la regla de la línea App** (v1.7) pasa las pruebas simuladas en tiempo real, pero aún no se ha probado en la Deck. Si un juego se cierra o se cuelga con él, desactívalo en el plugin.

## Licencia

MIT. Ver [LICENSE](LICENSE).
