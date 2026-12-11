import {
  ButtonItem,
  DropdownItem,
  Field,
  PanelSection,
  PanelSectionRow,
  Router,
  TextField,
  ToggleField,
  staticClasses,
} from "@decky/ui";
import { callable, definePlugin, toaster } from "@decky/api";
import { useEffect, useState } from "react";
import { FaWaveSquare } from "react-icons/fa";
import {
  METHOD_HELP, METHOD_OPTIONS, MOD_DLLS, LaunchConfig, Method, buildLaunchCommand, copyText, parseDlls,
  PLATFORM_OPTIONS, Platform, nativeEnv,
  fpsOptions,
} from "./launchCommand";

interface Panel { name: string; max_hz: number; product: string }
interface FpsOption { interval: number; fps: number }
interface Overlay {
  enabled: boolean; style: string; position: string; lows: boolean; warn: boolean;
  live_text?: boolean; dynamic?: boolean;
}
// Lectura en vivo de la capa (get_live): tiempos en nanosegundos.
interface Live {
  active: boolean; age?: number; n?: number; period_ns?: number; goal_ns?: number; hz?: number;
  fps?: number; frames?: number; disp_last_ns?: number; disp_min_ns?: number; disp_max_ns?: number;
  below?: number; late?: number; thread?: boolean; queue?: boolean; app?: boolean;
  app_last_ns?: number; app_min_ns?: number; app_max_ns?: number; app_below?: number;
}
interface State {
  panel: Panel; options: FpsOption[]; interval: number; target_fps: number;
  hz: number; hz_options: number[]; queue: boolean; thread?: boolean; live?: boolean;
  platform?: Platform; opengl?: boolean;
  mods: string[]; proton_log: boolean; method: Method; custom_dlls: string[]; disable_hdr: boolean;
  layer: {
    bundled: boolean; installed: boolean; up_to_date: boolean; path: string;
    arches?: { arch: string; bundled: boolean; installed: boolean; up_to_date: boolean }[];
  };
  overlay: Overlay; overlay_file: string | null; current_hz: number | null;
}

const getState = callable<[], State>("get_state");
const saveConfig = callable<[LaunchConfig, string, string | null], { path: string; state: State }>("save_config");
const setOverlay = callable<[Overlay], State>("set_overlay");
const getLive = callable<[], Live>("get_live");
interface FlatpakApp { id: string; name: string; prepared: boolean; up_to_date: boolean }
interface FlatpakList { ok: boolean; error?: string; apps: FlatpakApp[] }
const getFlatpakApps = callable<[], FlatpakList>("get_flatpak_apps");
const flatpakApply = callable<[string, string[]], FlatpakList>("flatpak_apply");
const flatpakRemove = callable<[string], FlatpakList>("flatpak_remove");
// ns -> "33.33333" (ms con 5 decimales)
const ms5 = (ns?: number) => ((ns ?? 0) / 1e6).toFixed(5);
const installLayer = callable<[], State>("install_layer");
const uninstallLayer = callable<[], State>("uninstall_layer");

// ------------------------------------------------------------- helpers

function currentGameName(): string | null {
  const a: any = (Router as any).MainRunningApp;
  return a ? a.display_name ?? `App ${a.appid}` : null;
}

function toast(body: string) {
  toaster.toast({ title: "FlatlineonDeck", body });
}

function optionLabel(o: FpsOption): string {
  const ms = (1000 / o.fps).toFixed(5);
  return `${o.fps} FPS · ${ms} ms · ${o.interval} refresco${o.interval > 1 ? "s" : ""}`;
}

// Igual que warn_thresholds() en main.py: 5 % de margen, mínimo 1 FPS.
function warnText(fps: number): string {
  const m = Math.max(1, Math.round(fps * 0.05));
  return `Meta ${(1000 / fps).toFixed(5)} ms. FPS en verde en la meta, naranja por debajo de ${fps - m} ` +
    `(frames que tardan más), rojo por encima de ${fps + m} (el VSync no está actuando).`;
}

const STYLE_OPTIONS = [
  { data: "minimal", label: "Mínimo: FPS + gráfica" },
  { data: "full", label: "Completo: + CPU/GPU/temp/batería" },
];
const POSITION_OPTIONS = [
  { data: "top-left", label: "Arriba izquierda" },
  { data: "top-center", label: "Arriba centro" },
  { data: "top-right", label: "Arriba derecha" },
  { data: "bottom-left", label: "Abajo izquierda" },
  { data: "bottom-right", label: "Abajo derecha" },
];

// ------------------------------------------------------------- UI

function Content() {
  const [state, setState] = useState<State | null>(null);
  const [config, setConfig] = useState<LaunchConfig | null>(null);
  const [showMods, setShowMods] = useState(false);
  const [customText, setCustomText] = useState("");
  const [loadError, setLoadError] = useState<string | null>(null);
  const [live, setLive] = useState<Live>({ active: false });
  const [flatpak, setFlatpak] = useState<FlatpakList | null>(null);
  const [flatpakId, setFlatpakId] = useState<string>("");
  const [flatpakBusy, setFlatpakBusy] = useState(false);
  // Lectura en vivo: se pide cada segundo mientras el panel esta abierto.
  useEffect(() => {
    const poll = () => getLive().then(setLive).catch(() => setLive({ active: false }));
    poll();
    const t = setInterval(poll, 1000);
    return () => clearInterval(t);
  }, []);

  const load = () => {
    setLoadError(null);
    const timeout = new Promise<never>((_, rej) =>
      setTimeout(() => rej(new Error("El backend no responde (¿no arrancó main.py?)")), 8000));
    Promise.race([getState(), timeout])
      .then((s) => {
        setState(s);
        setConfig({ interval: s.interval, hz: s.hz, queue: s.queue, thread: !!s.thread, method: s.method, mods: s.mods, proton_log: s.proton_log, custom_dlls: s.custom_dlls, disable_hdr: s.disable_hdr, live: s.live ?? true,
          platform: s.platform ?? "proton", opengl: !!s.opengl });
        setCustomText(s.custom_dlls.join(", "));
        setShowMods(s.mods.length > 0 || s.custom_dlls.length > 0);
      })
      .catch((e) => setLoadError(String(e?.message ?? e)));
  };
  useEffect(load, []);

  if (loadError) {
    return (
      <PanelSection title="Error">
        <PanelSectionRow>
          <Field label="⚠ FlatlineonDeck no pudo cargar" description={loadError} />
        </PanelSectionRow>
        <PanelSectionRow>
          <ButtonItem layout="below" onClick={load}>Reintentar</ButtonItem>
        </PanelSectionRow>
      </PanelSection>
    );
  }
  if (!state || !config) {
    return <PanelSection><PanelSectionRow><Field label="Cargando…" /></PanelSectionRow></PanelSection>;
  }

  const panel = state.panel;
  const command = buildLaunchCommand(config);
  const native = config.platform === "native";
  const options = fpsOptions(config.hz);
  const chosen = options.find((o) => o.interval === config.interval) ?? options[options.length - 1];
  const hzOk = state.current_hz === null || state.current_hz === config.hz;
  // Al cambiar de Hz, quedarse con la meta mas parecida en FPS.
  const chooseHz = (hz: number) => {
    const opts = fpsOptions(hz);
    const best = opts.reduce((a, b) => (Math.abs(b.fps - chosen.fps) < Math.abs(a.fps - chosen.fps) ? b : a));
    update({ hz, interval: best.interval });
  };

  const update = (patch: Partial<LaunchConfig>) => {
    const next = { ...config, ...patch };
    setConfig(next);
    // Se guarda al momento para que no se pierda al cerrar el panel.
    saveConfig(next, buildLaunchCommand(next), currentGameName())
      .then((r) => setState(r.state))
      .catch(() => {});
  };

  const loadFlatpak = async () => {
    setFlatpakBusy(true);
    try {
      setFlatpak(await getFlatpakApps());
    } catch (e) {
      setFlatpak({ ok: false, error: String(e), apps: [] });
    } finally {
      setFlatpakBusy(false);
    }
  };

  const flatpakAction = async (id: string, apply: boolean) => {
    setFlatpakBusy(true);
    try {
      setFlatpak(apply ? await flatpakApply(id, nativeEnv(config)) : await flatpakRemove(id));
      toast(apply ? "Listo. Abre el juego desde Steam; la Lectura en vivo dirá si la capa funciona."
                  : "Capa quitada de la app.");
    } catch (e) {
      toast(`Error con Flatpak: ${e}`);
    } finally {
      setFlatpakBusy(false);
    }
  };

  const layerAction = async () => {
    try {
      const remove = state.layer.installed && state.layer.up_to_date;
      setState(remove ? await uninstallLayer() : await installLayer());
      toast(remove ? "Capa desinstalada." : "Capa instalada. Pega el comando y reinicia el juego.");
    } catch (e) {
      toast(`Error con la capa: ${e}`);
    }
  };

  const toggleMod = (id: string, on: boolean) =>
    update({ mods: on ? [...config.mods, id] : config.mods.filter((m) => m !== id) });

  const copyCommand = async () => {
    const copied = await copyText(command);
    let path = "";
    try {
      path = (await saveConfig(config, command, currentGameName())).path;
    } catch {
      // El archivo es solo un respaldo: si falla, el comando sigue en pantalla.
    }
    toast(copied
      ? "Comando copiado. Pégalo en Propiedades → Opciones de lanzamiento y reinicia el juego."
      : `No pude copiarlo al portapapeles.${path ? ` Lo dejé en ${path}` : ""}`);
  };

  const updateOverlay = async (patch: Partial<Overlay>) => {
    try {
      setState(await setOverlay({ ...state.overlay, ...patch }));
    } catch (e) {
      toast(`Error: ${e}`);
    }
  };

  return (
    <>
      <PanelSection title="Lectura en vivo">
        {config.method !== "layer" ? (
          <PanelSectionRow>
            <Field label="Solo con la capa" description="Elige Ritmo → Método → Capa FlatlineonDeck: es la capa la que mide cada frame." />
          </PanelSectionRow>
        ) : (
          <>
            <PanelSectionRow>
              <ToggleField
                label="Medir en el juego (FLATLINE_LIVE=1)"
                description="La capa mide cada frame y deja aquí la lectura cada medio segundo, en ms con 5 decimales. Si lo cambias, vuelve a copiar el comando."
                checked={config.live ?? true}
                onChange={(v) => update({ live: v })}
              />
            </PanelSectionRow>
            {live.active ? (
              <>
                <PanelSectionRow>
                  <Field
                    label={`Pantalla: ${ms5(live.disp_last_ns)} ms`}
                    description={`Último frame. Mín ${ms5(live.disp_min_ns)} · máx ${ms5(live.disp_max_ns)} ms · ${(live.fps ?? 0).toFixed(2)} FPS · por debajo de la meta: ${live.below} · llegaron tarde: ${live.late}`}
                  />
                </PanelSectionRow>
                {live.app && (
                  <PanelSectionRow>
                    <Field
                      label={`Línea App: ${ms5(live.app_last_ns)} ms`}
                      description={`Entregas a gamescope. Mín ${ms5(live.app_min_ns)} · máx ${ms5(live.app_max_ns)} ms · más de 0,001 ms por debajo: ${live.app_below}`}
                    />
                  </PanelSectionRow>
                )}
                <PanelSectionRow>
                  <Field
                    label={`Meta: ${ms5(live.goal_ns)} ms`}
                    description={`${live.n} refresco${(live.n ?? 1) > 1 ? "s" : ""} de ${ms5(live.period_ns)} ms (pantalla real a ${(live.hz ?? 0).toFixed(3)} Hz)`}
                  />
                </PanelSectionRow>
              </>
            ) : (
              <PanelSectionRow>
                <Field
                  label="Sin lectura ahora"
                  description="Aparece al jugar un juego con la capa y FLATLINE_LIVE=1 en su comando (se actualiza cada segundo)."
                />
              </PanelSectionRow>
            )}
          </>
        )}
      </PanelSection>

      <PanelSection title="Ritmo">
        <PanelSectionRow>
          <Field
            label={`Pantalla ${panel.name}`}
            description={
              state.current_hz === null
                ? "No pude leer los Hz actuales."
                : hzOk
                  ? `Ahora a ${state.current_hz} Hz ✓`
                  : `⚠ Ahora está a ${state.current_hz} Hz. Pon ${config.hz} Hz en Rendimiento (y quita el límite de FPS de Steam), o la meta no será la que eliges.`
            }
          />
        </PanelSectionRow>
        <PanelSectionRow>
          <DropdownItem
            label="Frecuencia de pantalla"
            description="Ponla igual en Rendimiento. Cada frecuencia ofrece las metas que la dividen exacto."
            rgOptions={state.hz_options.map((hz) => ({
              data: hz,
              label: `${hz} Hz (${fpsOptions(hz).map((o) => o.fps).sort((a, b) => b - a).join(" / ")} FPS)`,
            }))}
            selectedOption={config.hz}
            onChange={(o) => chooseHz(o.data as number)}
          />
        </PanelSectionRow>
        <PanelSectionRow>
          <DropdownItem
            label="Meta"
            description={`Cada frame se queda en pantalla al menos ${chosen.interval} refresco${chosen.interval > 1 ? "s" : ""}: el frametime nunca baja de ${(1000 / chosen.fps).toFixed(5)} ms.`}
            rgOptions={options.map((o) => ({ data: o.interval, label: optionLabel(o) }))}
            selectedOption={config.interval}
            onChange={(o) => update({ interval: o.data as number })}
          />
        </PanelSectionRow>
        <PanelSectionRow>
          <DropdownItem
            label="Tipo de juego"
            description={native
              ? "Juego nativo de Linux: el ritmo lo marca la capa (Vulkan). Comprueba en Propiedades → Compatibilidad que el juego no está forzado a usar Proton."
              : "Juego de Windows con Proton."}
            rgOptions={PLATFORM_OPTIONS}
            selectedOption={native ? "native" : "proton"}
            onChange={(o) => {
              const p = o.data as Platform;
              update(p === "native" ? { platform: p, method: "layer" } : { platform: p });
            }}
          />
        </PanelSectionRow>
        {native && (
          <PanelSectionRow>
            <ToggleField
              label="El juego usa OpenGL (Zink)"
              description="La capa solo ve juegos Vulkan. Con esto, Mesa traduce el OpenGL del juego a Vulkan (Zink, MESA_LOADER_DRIVER_OVERRIDE=zink) y la capa puede marcar el ritmo. Experimental: algún juego puede ir más lento o fallar; si pasa, desactívalo. Si no sabes qué usa el juego, déjalo apagado y mira si aparece la Lectura en vivo: si no aparece, prueba con esto."
              checked={!!config.opengl}
              onChange={(v) => update({ opengl: v })}
            />
          </PanelSectionRow>
        )}
        {!native && (
          <PanelSectionRow>
            <DropdownItem
              label="Método"
              description={METHOD_HELP[config.method]}
              rgOptions={METHOD_OPTIONS}
              selectedOption={config.method}
              onChange={(o) => update({ method: o.data as Method })}
            />
          </PanelSectionRow>
        )}
        {config.method === "layer" && (
          <>
            <PanelSectionRow>
              <ToggleField
                label="Modo cola (más margen)"
                description="El juego prepara frames por adelantado y la capa solo marca cuándo sale cada uno. Para juegos que con el modo normal llegan tarde aunque la GPU vaya sobrada (p. ej. RE4). Línea más plana; a cambio, algo más de retraso en los controles y, muy de vez en cuando, un frame corto."
                checked={config.queue}
                onChange={(v) => update({ queue: v, thread: v ? false : config.thread })}
              />
            </PanelSectionRow>
            <PanelSectionRow>
              <ToggleField
                label="Línea App ≥ meta (hilo de presentación)"
                description="Recomendado. El juego entrega cada frame y sigue trabajando; un hilo de la capa espera a que la GPU lo termine y se lo entrega a gamescope a su hora. Así la línea App nunca baja de la meta (33,33 / 25 / 22,22 / 16,67 / 11,11 ms) y la CPU y la GPU trabajan en paralelo. Gasta un poco de CPU. Si un juego se cierra o se cuelga con esto, desactívalo. Sustituye al modo cola."
                checked={!!config.thread}
                onChange={(v) => update({ thread: v, queue: v ? false : config.queue })}
              />
            </PanelSectionRow>
            <PanelSectionRow>
              <Field
                label="Capa Vulkan"
                description={
                  !state.layer.bundled
                    ? "⚠ Este paquete no trae la capa (bin/libflatline_layer.so)."
                    : !state.layer.installed
                      ? "No instalada. Instálala una vez; solo se activa en los juegos con FLATLINE_LAYER=1."
                      : state.layer.up_to_date
                        ? `Instalada ✓ (${(state.layer.arches ?? []).filter((a) => a.installed).map((a) => a.arch).join(" y ") || "64"} bits, en ${state.layer.path})`
                        : "Instalada, pero hay una versión nueva en el plugin: actualízala."
                }
              />
            </PanelSectionRow>
            <PanelSectionRow>
              <ButtonItem layout="below" disabled={!state.layer.bundled} onClick={layerAction}>
                {state.layer.installed && state.layer.up_to_date ? "Desinstalar capa" : state.layer.installed ? "Actualizar capa" : "Instalar capa"}
              </ButtonItem>
            </PanelSectionRow>
          </>
        )}
      </PanelSection>

      {native ? (
      <>
      <PanelSection title="Juego Flatpak">
        <PanelSectionRow>
          <Field
            label="Para juegos instalados como Flatpak"
            description="Por ejemplo desde Discover (Zelda 64: Recompiled...). El plugin copia la capa dentro de la app, le da acceso a la lectura en vivo y guarda en ella las variables de la capa: no hace falta tocar sus opciones de lanzamiento. Si cambias la meta u otro ajuste, vuelve a pulsar Aplicar."
          />
        </PanelSectionRow>
        {!flatpak ? (
          <PanelSectionRow>
            <ButtonItem layout="below" disabled={flatpakBusy} onClick={loadFlatpak}>Buscar apps Flatpak</ButtonItem>
          </PanelSectionRow>
        ) : !flatpak.ok ? (
          <PanelSectionRow>
            <Field label="⚠ No pude leer las apps Flatpak" description={flatpak.error} />
          </PanelSectionRow>
        ) : flatpak.apps.length === 0 ? (
          <PanelSectionRow>
            <Field label="No hay apps Flatpak instaladas" />
          </PanelSectionRow>
        ) : (
          <>
            <PanelSectionRow>
              <DropdownItem
                label="App"
                rgOptions={flatpak.apps.map((a) => ({
                  data: a.id,
                  label: `${a.name}${a.prepared ? (a.up_to_date ? " ✓" : " (actualizar)") : ""}`,
                }))}
                selectedOption={flatpakId || flatpak.apps[0].id}
                onChange={(o) => setFlatpakId(o.data as string)}
              />
            </PanelSectionRow>
            {(() => {
              const app = flatpak.apps.find((a) => a.id === (flatpakId || flatpak.apps[0].id))!;
              return (
                <>
                  <PanelSectionRow>
                    <Field
                      label={app.id}
                      description={app.prepared
                        ? `Preparada${app.up_to_date ? "" : ", pero con una capa vieja: pulsa Aplicar"}. Variables: ${nativeEnv(config).join(" ")}`
                        : `Sin preparar. Al aplicar se guardan: ${nativeEnv(config).join(" ")}`}
                    />
                  </PanelSectionRow>
                  <PanelSectionRow>
                    <ButtonItem layout="below" disabled={flatpakBusy} onClick={() => flatpakAction(app.id, true)}>
                      {app.prepared ? "Aplicar de nuevo (meta y ajustes actuales)" : "Aplicar a esta app"}
                    </ButtonItem>
                  </PanelSectionRow>
                  {app.prepared && (
                    <PanelSectionRow>
                      <ButtonItem layout="below" disabled={flatpakBusy} onClick={() => flatpakAction(app.id, false)}>
                        Quitar de esta app
                      </ButtonItem>
                    </PanelSectionRow>
                  )}
                </>
              );
            })()}
          </>
        )}
      </PanelSection>

      <PanelSection title="Diagnóstico">
        <PanelSectionRow>
          <ToggleField
            label="Modo diagnóstico"
            description="Añade FLATLINE_DEBUG=1: la capa escribe sus mensajes [flatline] en la salida de error del juego. Para comprobar que funciona es más fácil mirar la Lectura en vivo, arriba."
            checked={config.proton_log}
            onChange={(v) => update({ proton_log: v })}
          />
        </PanelSectionRow>
      </PanelSection>
      </>
      ) : (
      <PanelSection title="Mods">
        <PanelSectionRow>
          <ToggleField
            label="Añadir mods"
            description="DLLs que tus mods necesitan cargar en Proton"
            checked={showMods}
            onChange={setShowMods}
          />
        </PanelSectionRow>
        {showMods && MOD_DLLS.map((m) => (
          <PanelSectionRow key={m.id}>
            <ToggleField
              label={`${m.id}.dll`}
              description={m.desc}
              checked={config.mods.includes(m.id)}
              onChange={(v) => toggleMod(m.id, v)}
            />
          </PanelSectionRow>
        ))}
        {showMods && (
          <PanelSectionRow>
            <TextField
              label="Otros DLL"
              description={`Separados por comas, p. ej. d3dcompiler_47, xinput1_3. Se cargan como el del mod (n,b).${config.custom_dlls.length ? ` Ahora: ${config.custom_dlls.join(", ")}` : ""}`}
              value={customText}
              onChange={(e) => {
                setCustomText(e.target.value);
                update({ custom_dlls: parseDlls(e.target.value) });
              }}
            />
          </PanelSectionRow>
        )}
        {showMods && (
          <PanelSectionRow>
            <ToggleField
              label="Modo diagnóstico"
              description={config.method === "layer"
                ? "Añade PROTON_LOG=1 y FLATLINE_DEBUG=1: el log steam-<appid>.log de tu carpeta personal incluye las medidas de la capa. Quítalo cuando todo funcione."
                : "PROTON_LOG=1: guarda steam-<appid>.log en tu carpeta personal para depurar mods. Quítalo cuando todo funcione."}
              checked={config.proton_log}
              onChange={(v) => update({ proton_log: v })}
            />
          </PanelSectionRow>
        )}
      </PanelSection>
      )}

      {!native && (
      <PanelSection title="Imagen">
        <PanelSectionRow>
          <ToggleField
            label="Desactivar HDR"
            description="Añade DXVK_HDR=0 al comando: el juego no ve la pantalla como HDR y se queda en SDR. Para juegos DirectX en Proton; no afecta a juegos Vulkan nativos. Solo cambia este juego, no el ajuste de HDR de Steam."
            checked={config.disable_hdr}
            onChange={(v) => update({ disable_hdr: v })}
          />
        </PanelSectionRow>
      </PanelSection>
      )}

      <PanelSection title="Comando de lanzamiento">
        <PanelSectionRow>
          <Field label="Comando" description={command} />
        </PanelSectionRow>
        <PanelSectionRow>
          <ButtonItem
            layout="below"
            description="Pégalo en Propiedades del juego → Opciones de lanzamiento (sustituyendo lo que haya) y reinicia el juego. Si no puedes pegar en modo juego, también queda en Descargas/flatlineondeck-comando.txt"
            onClick={copyCommand}
          >
            Copiar comando
          </ButtonItem>
        </PanelSectionRow>
        <PanelSectionRow>
          <Field
            label="Funciona con"
            description={native
              ? (config.opengl
                ? "Juego nativo de Linux con OpenGL, traducido a Vulkan con Zink (experimental). Juegos de 64 y 32 bits."
                : "Juego nativo de Linux con Vulkan. Si el juego usa OpenGL, activa «El juego usa OpenGL (Zink)». Juegos de 64 y 32 bits.")
              : config.method === "layer"
                ? "Cualquier juego que presente con Vulkan: DirectX 9-12 en Proton y Vulkan nativo, de 64 y 32 bits."
                : "Juegos DirectX 9, 10 y 11 en Proton (DXVK), en ventana o ventana sin bordes."}
          />
        </PanelSectionRow>
      </PanelSection>

      <PanelSection title="Gráfica en pantalla">
        <PanelSectionRow>
          <ToggleField
            label="Mostrar gráfica de frametime"
            description={
              state.overlay_file
                ? "Se dibuja encima del juego con mangoapp"
                : "No encuentro la config de mangoapp: activa una vez el overlay de rendimiento de Steam"
            }
            checked={state.overlay.enabled}
            onChange={(v) => updateOverlay({ enabled: v })}
          />
        </PanelSectionRow>
        {state.overlay.enabled && (
          <>
            <PanelSectionRow>
              <ToggleField
                label="Lectura precisa en la gráfica"
                description="Añade «Ahora» con el último frame en ms con 5 decimales (el número de Steam lleva 1 decimal y es la media de medio segundo). Necesita la capa con FLATLINE_LIVE=1. Experimental."
                checked={!!state.overlay.live_text}
                onChange={(v) => updateOverlay({ live_text: v })}
              />
            </PanelSectionRow>
            <PanelSectionRow>
              <ToggleField
                label="Gráfica sensible (escala automática)"
                description="La gráfica usa el mínimo y el máximo reales en vez de 0-50 ms, así se ven variaciones de décimas o centésimas. Ojo: con un ritmo perfecto, el ruido de microsegundos también se ve grande."
                checked={!!state.overlay.dynamic}
                onChange={(v) => updateOverlay({ dynamic: v })}
              />
            </PanelSectionRow>
          </>
        )}
        {state.overlay.enabled && (
          <>
            <PanelSectionRow>
              <DropdownItem
                label="Estilo"
                rgOptions={STYLE_OPTIONS}
                selectedOption={state.overlay.style}
                onChange={(o) => updateOverlay({ style: o.data })}
              />
            </PanelSectionRow>
            <PanelSectionRow>
              <DropdownItem
                label="Posición"
                rgOptions={POSITION_OPTIONS}
                selectedOption={state.overlay.position}
                onChange={(o) => updateOverlay({ position: o.data })}
              />
            </PanelSectionRow>
            <PanelSectionRow>
              <ToggleField
                label="0.1% y 0.01% low"
                description="Los FPS de los frames más lentos: muestran los tirones que la media esconde"
                checked={state.overlay.lows}
                onChange={(v) => updateOverlay({ lows: v })}
              />
            </PanelSectionRow>
            <PanelSectionRow>
              <ToggleField
                label="Aviso de meta"
                description={warnText(state.target_fps)}
                checked={state.overlay.warn}
                onChange={(v) => updateOverlay({ warn: v })}
              />
            </PanelSectionRow>
          </>
        )}
      </PanelSection>
    </>
  );
}

export default definePlugin(() => ({
  name: "FlatlineonDeck",
  titleView: <div className={staticClasses.Title}>FlatlineonDeck</div>,
  content: <Content />,
  icon: <FaWaveSquare />,
}));
