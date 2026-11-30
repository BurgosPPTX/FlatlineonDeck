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

Probado con **30, 45 y 90 FPS a 90 Hz**. A **90 FPS** (1 refresco por frame) la capa no retiene nada: el mínimo de 11,11 ms ya lo garantiza gamescope, que no muestra dos frames en el mismo refresco, y retener solo añadiría retraso. Desde la v1.3.2 la capa solo mide a esa meta. Ten en cuenta que 90 FPS solo quedan planos si el juego aguanta 90 de verdad. Si no llega, los frames salen de 11, 22 o 33 ms según toque, y no hay limitador que lo arregle: para eso están 45 y 30. Pendiente probar los modos de 80 Hz (40 / 20 FPS) y de 60 Hz (60 / 30 FPS).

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
| `FLATLINE_MODE=timer` | Fuerza el modo temporizador |
| `DISABLE_FLATLINE_LAYER=1` | Desactiva la capa aunque esté instalada |

### Comprobar que funciona

Con el modo diagnóstico activado, juega un rato, cierra el juego y ejecuta en Konsole:

```bash
grep -h flatline ~/steam-*.log | tail -20
```

Debería aparecer `display timing de gamescope: si`, `ritmo: rejilla de pantalla` y líneas como esta:

```
pantalla: 150 frames, minimo 33.33 ms, maximo 44.44 ms, por debajo de la meta: 0, llegaron tarde (GPU/CPU): 3
```

- **"por debajo de la meta"** debería ser siempre 0.
- **"llegaron tarde"** son frames que el juego no terminó a tiempo. Salen por encima de la meta, y es falta de margen de hardware, no de la capa. Ayuda fijar la GPU en Rendimiento → *Control manual de frecuencia de GPU* → 1600 MHz, o bajar algún ajuste gráfico.

La capa se instala en `~/.local/share/flatlineondeck/` y su manifiesto en `~/.local/share/vulkan/implicit_layer.d/flatlineondeck.json`. Para quitarla, pulsa **Desinstalar capa** en el plugin o borra esos dos archivos.

### Método alternativo: VSync de DXVK

Solo para juegos DirectX 9, 10 y 11, y solo si el juego va **en ventana o ventana sin bordes**. No necesita la capa; usa `dxgi.syncInterval=N` y `d3d9.presentInterval=N`.

## Gráfica en pantalla (opcional)

El plugin puede reescribir la configuración de `mangoapp`, el overlay de rendimiento de Steam:

- **Estilo** mínimo o completo, y **posición**.
- **0.1% y 0.01% low** (`fps_metrics`).
- **Aviso de meta:** muestra `Meta 33.33 ms` y colorea los FPS: verde en la meta, naranja si no llega, rojo si va más rápido.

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
./layer/build.sh /ruta/a/zig  # -> bin/libflatline_layer.so (Linux x86_64, glibc >= 2.17)
```

La librería solo depende de la glibc del sistema y solo exporta `vkNegotiateLoaderLayerInterfaceVersion`.

### Pruebas de la capa

`layer/test_layer.cpp` compila la capa junto a un driver Vulkan y un compositor simulados. La rejilla es de 90 Hz, el juego tarda entre 10 y 70 ms por frame y la GPU a veces termina después del refresco pedido. La prueba comprueba que **ningún frame mostrado baja de N refrescos**, para N = 1-4 y en los dos modos.

```bash
zig c++ -std=c++17 -I layer/third_party/extract/Vulkan-Headers-main/include layer/test_layer.cpp -o test_layer && ./test_layer
```

## Estado

- Probado en una **Steam Deck OLED con SteamOS 3.9**, sobre todo con Uncharted 4 (Uncharted: Colección Legado de los Ladrones, DirectX 12).
- Metas probadas: **30, 45 y 90 FPS con la pantalla a 90 Hz**. Pendiente probar otras frecuencias de pantalla.
- La **v1.3.1** (cuenta desde el refresco real) pasa las pruebas simuladas, pero aún falta confirmarla en la Deck.
- No probado en la Deck LCD ni con juegos Vulkan nativos.

## Licencia

MIT. Ver [LICENSE](LICENSE).
