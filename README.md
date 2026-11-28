# FlatlineonDeck

Plugin de Decky Loader para Steam Deck. Hace que cada frame se quede en pantalla **al menos** el tiempo de la meta y nunca menos: con la pantalla a 90 Hz y meta de 30 FPS, cada frame dura 33,33 ms o más, nunca 11 o 22 ms.

## La idea

Los limitadores normales (MangoHud, DXVK `DXVK_FRAME_RATE`, el límite de Steam) siguen un calendario. Si un frame llega tarde, los siguientes se adelantan para recuperar el ritmo. Eso se ve como frames de 11 o 22 ms después de uno de 44 o 66 ms: un tirón.

FlatlineonDeck usa la **sincronización vertical de DXVK** en su lugar. Cada frame se presenta cada N refrescos de pantalla como mínimo, así que un frame que llega tarde se muestra más tiempo y los siguientes no se adelantan. El frametime puede subir por encima de la meta cuando el juego no llega, pero no baja de ella.

| Pantalla | Meta | Refrescos por frame | Frametime mínimo |
|---|---|---|---|
| OLED 90 Hz | 90 FPS | 1 | 11,11 ms |
| OLED 90 Hz | 45 FPS | 2 | 22,22 ms |
| OLED 90 Hz | 30 FPS | 3 | 33,33 ms |
| LCD 60 Hz | 60 / 30 / 20 FPS | 1 / 2 / 3 | 16,67 / 33,33 / 50 ms |

## Cómo se usa

1. En el menú de acceso rápido → **Rendimiento**, pon la pantalla a **90 Hz** (60 Hz en la LCD) y **desactiva el límite de FPS de Steam**. El panel avisa si la pantalla no está a la frecuencia correcta.
2. En FlatlineonDeck elige la **Meta** y, si usas mods, marca sus DLLs.
3. Pulsa **Copiar comando** y pégalo en Steam → juego → Propiedades → General → Opciones de lanzamiento, sustituyendo lo que haya. Reinicia el juego.

Ejemplo (30 FPS a 90 Hz con un mod que usa `dinput8`):

```
DXVK_CONFIG="dxgi.syncInterval=3;dxgi.maxFrameLatency=1;d3d9.presentInterval=3;d3d9.maxFrameLatency=1" WINEDLLOVERRIDES="dinput8=n,b" %command%
```

- `dxgi.syncInterval` / `d3d9.presentInterval`: refrescos por frame (DirectX 10/11 y DirectX 9).
- `maxFrameLatency=1`: solo un frame en cola, para que no se acumulen frames que luego salen en ráfaga.
- `WINEDLLOVERRIDES`: carga los DLLs de tus mods (`n,b` = primero el del mod, luego el de Wine).

Si no puedes pegar en modo juego, el comando también queda en `~/Downloads/flatlineondeck-comando.txt` (ábrelo desde el modo escritorio).

**Método "VSync de DXVK"**: juegos DirectX 9, 10 y 11 en Proton. Ojo: con un intervalo mayor que 1, DXVK no retiene frames por refrescos; activa un limitador a Hz ÷ N, y **solo si el juego va en ventana o ventana sin bordes**. En pantalla completa exclusiva no actúa (por eso funcionó en Resident Evil 2 y no en Yakuza 7).

## Capa Vulkan de FlatlineonDeck (experimental)

Para cualquier juego que presente con Vulkan: DirectX 9-12 en Proton (DXVK y VKD3D-Proton) y juegos Vulkan nativos. Código en `layer/flatline_layer.cpp`.

Cómo garantiza el mínimo (v2):

1. La capa Vulkan de gamescope ofrece a los juegos `VK_GOOGLE_display_timing`. La capa de FlatlineonDeck lo activa y lee a qué hora se mostró de verdad cada frame, así conoce la rejilla de refrescos de la pantalla.
2. A cada frame le pide al compositor que no lo muestre antes del refresco *último mostrado + N*. Antes de soltarlo comprueba cuándo se mostró de verdad el anterior (si la GPU lo terminó tarde y salió un refresco después, este también se retrasa); si el anterior aún no ha salido, espera al menos *próximo refresco + N*. El siguiente nunca se adelanta.
3. Frena al juego en la CPU hasta poco antes de ese refresco, para que no fabrique frames de más.
4. Con `FLATLINE_DEBUG=1` escribe cada ~5 s el intervalo real entre frames mostrados (mínimo, máximo y cuántos bajaron de la meta): una lectura tipo RivaTuner, pero medida en la pantalla.

Si `VK_GOOGLE_display_timing` no está disponible, la capa usa un temporizador (sin rejilla de pantalla) que tampoco recupera el retraso.

La v1 repetía cada imagen N veces en modo FIFO. No sirvió: la capa de gamescope convierte toda swapchain a MAILBOX y hace el FIFO dentro del compositor sin bloquear al juego, así que las copias no lo frenaban (el juego iba a 100 FPS).

Uso: en *Ritmo → Método* elige **Capa FlatlineonDeck**, pulsa **Instalar capa** (una vez) y pega el comando:

```
FLATLINE_LAYER=1 FLATLINE_INTERVAL=3 FLATLINE_HZ=90 DXVK_CONFIG="dxgi.syncInterval=1;dxgi.maxFrameLatency=1;d3d9.presentInterval=1;d3d9.maxFrameLatency=1" WINEDLLOVERRIDES="dinput8=n,b" %command%
```

- `FLATLINE_LAYER=1` activa la capa solo en ese juego; `FLATLINE_INTERVAL` son los refrescos por frame (1-4).
- `dxgi.syncInterval=1`: DXVK presenta cada frame una vez, para que su limitador no se sume al de la capa.
- `FLATLINE_HZ`: frecuencia de la pantalla (la pone el plugin), por si gamescope tarda en informar del refresco.
- `FLATLINE_DEBUG=1` escribe mensajes `[flatline]` en el log de Proton; `FLATLINE_MODE=timer` fuerza el modo temporizador; `DISABLE_FLATLINE_LAYER=1` la desactiva.

La capa se instala en `~/.local/share/flatlineondeck/` y su manifiesto en `~/.local/share/vulkan/implicit_layer.d/flatlineondeck.json`. Es una capa implícita: no hace nada en los juegos que no lleven `FLATLINE_LAYER=1`.

**Estado:** probada contra un driver y un compositor simulados (`layer/test_layer.cpp`: rejilla de 90 Hz, juego con frames de 10 a 70 ms y GPU que a veces termina despues del refresco pedido; ningun frame mostrado baja de N refrescos, para N=1-4). En la Deck, la v2 ya funciona en Yakuza 7. La v1.3 corrige los frames que salian por debajo de la meta cuando la GPU terminaba tarde: ahora cada frame cuenta desde cuando se mostro de verdad el anterior.

### Compilar la capa

```bash
./layer/build.sh /ruta/a/zig      # -> bin/libflatline_layer.so (Linux x86_64, glibc >= 2.17)
```

Necesita [Zig](https://ziglang.org) (compila para Linux también desde Windows) y las cabeceras de Vulkan de Khronos (Vulkan-Headers) descomprimidas en `layer/third_party/extract/`. La librería solo depende de la glibc del sistema y solo exporta `vkNegotiateLoaderLayerInterfaceVersion`.

## Gráfica en pantalla

FlatlineonDeck puede reescribir la configuración de `mangoapp`, el overlay de rendimiento de Steam:

- **Estilo:** mínimo (FPS, ms y gráfica) o completo (más CPU, GPU, temperaturas, consumo, RAM y batería).
- **0.1% y 0.01% low:** los FPS de los frames más lentos (`fps_metrics`).
- **Aviso de meta:** muestra `Meta 33.33 ms` y colorea los FPS: verde en la meta, naranja si no llega, rojo si va más rápido (el VSync no está actuando).

Al apagarla se restaura la configuración que tenía Steam, aunque Decky se haya reiniciado entremedias. Si no encuentra el archivo, activa una vez el overlay de rendimiento de Steam.

Para comprobar el ritmo real, el overlay de Steam en nivel 4 muestra la línea **App**: con todo bien, su mínimo no debería bajar de la meta.

## Qué NO hace (a propósito)

Hasta la v0.7 el plugin cambiaba en tiempo real el limitador de gamescope, los Hz y la frecuencia de la GPU al abrir y cerrar cada juego. Eso coincidió con cuelgues al cerrar juegos, y no daba el ritmo que se buscaba. La v1 no toca nada al abrir ni al cerrar juegos: solo genera el comando, lee los Hz sin cambiarlos y, si lo activas, la gráfica.

## Compilar e instalar

Necesitas Node 18+ y pnpm.

```bash
./scripts/package.sh        # pnpm install + build + FlatlineonDeck.zip
```

En la Deck: Decky → Ajustes → **Developer mode** → Developer → **Install Plugin from ZIP**.

## Checklist de prueba en la Deck

1. [ ] Con la meta de 30 FPS y el comando pegado, la línea **App** del overlay de Steam no baja de 33,3 ms al correr por una zona pesada.
2. [ ] Al poner la pantalla a 60 Hz en la OLED, el panel avisa.
3. [ ] Copiar comando funciona en modo juego (o el archivo aparece en Descargas).
4. [ ] La gráfica aparece y desaparece con el interruptor, y al apagarla vuelve el overlay de Steam que había.
5. [ ] Cerrar el juego no cuelga nada.
6. [ ] Capa: con `FLATLINE_LAYER=1 FLATLINE_INTERVAL=3` en un juego DX12 (o Yakuza 7 en pantalla completa), la línea **App** no baja de 33,3 ms y el juego no pasa de 30 FPS.
7. [ ] Capa: con `FLATLINE_DEBUG=1`, el log de Proton muestra `display timing de gamescope: si`, `ritmo: rejilla de pantalla` y líneas `pantalla: ... minimo 33.33 ms ... por debajo de la meta: 0, llegaron tarde (GPU/CPU): X`. Los que llegan tarde suben por encima de la meta: eso es falta de margen de hardware, no de la capa.
