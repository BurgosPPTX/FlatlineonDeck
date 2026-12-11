// Generador del comando de lanzamiento. El plugin no escribe en las opciones de
// Steam: arma el comando y el usuario lo copia y lo pega en Propiedades del juego.
//
// El ritmo lo marca la sincronizacion vertical de DXVK: cada frame se presenta
// cada N refrescos como minimo (N = syncInterval). Con la pantalla a 90 Hz,
// N=3 -> 30 FPS (33,33 ms), N=2 -> 45 FPS, N=1 -> 90 FPS. Si un frame llega
// tarde se muestra mas tiempo, pero los siguientes no se adelantan.

// dxvk  = VSync de DXVK (dxgi.syncInterval): DX9-11, juego en ventana sin bordes.
// layer = capa Vulkan de FlatlineonDeck: cualquier juego Vulkan (DX11, DX12, nativos).
export type Method = "dxvk" | "layer";

// proton = juego de Windows con Proton; native = juego nativo de Linux. En los nativos solo
// sirve la capa (no hay DXVK, ni DLLs de mods, ni PROTON_LOG, ni DXVK_HDR).
export type Platform = "proton" | "native";

export const PLATFORM_OPTIONS: { data: Platform; label: string }[] = [
  { data: "proton", label: "Windows (Proton)" },
  { data: "native", label: "Linux nativo" },
];

export interface LaunchConfig {
  interval: number;   // refrescos por frame
  hz: number;         // frecuencia de pantalla elegida (90, 80 o 60)
  queue: boolean;     // modo cola de la capa
  thread?: boolean;   // hilo de presentacion de la capa (experimental; excluye el modo cola)
  method: Method;
  mods: string[];
  proton_log: boolean;
  custom_dlls: string[];  // otros DLL escritos a mano (sin .dll)
  disable_hdr: boolean;   // juego en SDR aunque la pantalla admita HDR
  live?: boolean;         // lectura en vivo de la capa (FLATLINE_LIVE=1)
  platform?: Platform;    // tipo de juego (por defecto proton)
  opengl?: boolean;       // juego nativo OpenGL: traducirlo a Vulkan con Zink para que lo vea la capa
}

export const METHOD_OPTIONS: { data: Method; label: string }[] = [
  { data: "layer", label: "Capa FlatlineonDeck (DX11/DX12/Vulkan, experimental)" },
  { data: "dxvk", label: "VSync de DXVK (DX9-11, juego en ventana)" },
];

export const METHOD_HELP: Record<Method, string> = {
  layer:
    "La capa pide a gamescope que cada frame no salga antes de N refrescos después del anterior, " +
    "contando desde cuando se mostró de verdad: si uno llega tarde, los siguientes no se adelantan. " +
    "Hay que instalarla una vez (abajo).",
  dxvk:
    "DXVK limita a Hz ÷ N cuando el juego va en ventana o ventana sin bordes. " +
    "En pantalla completa exclusiva no actúa.",
};

// DLLs que los mods suelen necesitar cargar en Proton (WINEDLLOVERRIDES=...=n,b).
export const MOD_DLLS: { id: string; desc: string }[] = [
  { id: "dinput8", desc: "REFramework, Fluffy Mod Manager, ASI Loader" },
  { id: "dxgi", desc: "ReShade (DX10-12), Special K" },
  { id: "d3d11", desc: "ReShade (DX11) y algunos mods" },
  { id: "d3d9", desc: "ReShade (DX9)" },
  { id: "winmm", desc: "ASI Loader, mods de audio" },
  { id: "version", desc: "Ultimate ASI Loader y otros loaders" },
  { id: "dsound", desc: "ASI Loader (juegos antiguos)" },
  { id: "winhttp", desc: "BepInEx (juegos Unity)" },
  { id: "d3dcompiler_47", desc: "ReShade y mods que compilan shaders" },
];

// Modos de pantalla: Hz -> refrescos por frame ofrecidos (igual que HZ_MODES en main.py).
export const HZ_MODES: Record<number, number[]> = { 90: [1, 2, 3], 80: [2, 4], 60: [1, 2] };

export function fpsOptions(hz: number): { interval: number; fps: number }[] {
  return (HZ_MODES[hz] ?? [1, 2, 3]).filter((n) => hz % n === 0).map((n) => ({ interval: n, fps: hz / n }));
}

export function buildLaunchCommand(cfg: LaunchConfig): string {
  const hz = cfg.hz;
  const n = Math.max(1, Math.round(cfg.interval));
  if (cfg.platform === "native") return buildNativeCommand(cfg, n, hz);
  // Con la capa, el ritmo lo pone ella: DXVK presenta cada frame una vez (intervalo 1)
  // para que su propio limitador no se sume al de la capa.
  const dxvkInterval = cfg.method === "layer" ? 1 : n;
  // dxgi.* = DirectX 10/11/12 (la DXGI de Proton es la de DXVK), d3d9.* = DirectX 9.
  // maxFrameLatency=1: un solo frame en cola, asi no se acumulan frames que luego salen en rafaga.
  // Modo cola: el juego tiene que poder adelantar frames, asi que sin maxFrameLatency=1.
  const thread = cfg.method === "layer" && !!cfg.thread;
  const queue = cfg.method === "layer" && cfg.queue && !thread;
  const dxvk = [
    `dxgi.syncInterval=${dxvkInterval}`,
    ...(queue ? [] : ["dxgi.maxFrameLatency=1"]),
    `d3d9.presentInterval=${dxvkInterval}`,
    ...(queue ? [] : ["d3d9.maxFrameLatency=1"]),
  ].join(";");
  const parts: string[] = [];
  if (cfg.method === "layer")
    parts.push(
      `FLATLINE_LAYER=1 FLATLINE_INTERVAL=${n} FLATLINE_HZ=${hz}` +
        (queue ? " FLATLINE_QUEUE=1" : "") +
        (thread ? " FLATLINE_THREAD=1" : "") +
        (cfg.live ? " FLATLINE_LIVE=1" : ""),
    );
  parts.push(`DXVK_CONFIG="${dxvk}"`);
  // DXVK_HDR=0: la DXGI de DXVK (tambien la de DX12 en Proton) no ofrece HDR al juego.
  // Es lo mismo que pone la capa de gamescope cuando el HDR esta apagado.
  if (cfg.disable_hdr) parts.push("DXVK_HDR=0 PROTON_ENABLE_HDR=0");
  const mods = MOD_DLLS.map((m) => m.id).filter((id) => cfg.mods.includes(id));
  for (const d of cfg.custom_dlls ?? []) if (!mods.includes(d)) mods.push(d);
  if (mods.length) parts.push(`WINEDLLOVERRIDES="${mods.map((m) => `${m}=n,b`).join(";")}"`);
  // Modo diagnostico: log de Proton y, con la capa, sus mensajes [flatline] dentro del log.
  if (cfg.proton_log) parts.push(cfg.method === "layer" ? "FLATLINE_DEBUG=1 PROTON_LOG=1" : "PROTON_LOG=1");
  parts.push("%command%");
  return parts.join(" ");
}

// Juego nativo de Linux: solo la capa. Si el juego usa OpenGL, Zink (Mesa) lo traduce a
// Vulkan y presenta con una swapchain de Vulkan, que es lo que la capa sabe ritmar.
function buildNativeCommand(cfg: LaunchConfig, n: number, hz: number): string {
  return [...nativeEnv(cfg, n, hz), "%command%"].join(" ");
}

// Variables de la capa para un juego nativo ("CLAVE=valor"). Las usa el comando y, en los
// juegos Flatpak, el plugin las guarda en la app con flatpak override --env.
export function nativeEnv(cfg: LaunchConfig, n = Math.max(1, Math.round(cfg.interval)), hz = cfg.hz): string[] {
  const thread = !!cfg.thread;
  const queue = cfg.queue && !thread;
  const env = ["FLATLINE_LAYER=1", `FLATLINE_INTERVAL=${n}`, `FLATLINE_HZ=${hz}`];
  if (queue) env.push("FLATLINE_QUEUE=1");
  if (thread) env.push("FLATLINE_THREAD=1");
  if (cfg.live) env.push("FLATLINE_LIVE=1");
  if (cfg.opengl) env.push("MESA_LOADER_DRIVER_OVERRIDE=zink");
  if (cfg.proton_log) env.push("FLATLINE_DEBUG=1");  // modo diagnostico (aqui no hay PROTON_LOG)
  return env;
}

/** "d3dcompiler_47.dll, foo" -> ["d3dcompiler_47", "foo"]: nombres validos, sin .dll ni repetidos. */
export function parseDlls(text: string): string[] {
  const out: string[] = [];
  // Quitar los modos que la gente copia de otros comandos: "=n,b", "= n,b-", " n,b"...
  const cleaned = text.replace(/=\s*[nb](\s*,\s*[nb])?\s*-?/gi, " ");
  for (let t of cleaned.split(/[\s,;]+/)) {
    t = t.trim().toLowerCase().replace(/\.dll$/, "");
    if (/^(n|b|nb)-?$/.test(t)) continue;  // restos de un modo escrito sin "="
    if (/^[a-z][a-z0-9_.-]{1,39}$/.test(t) && !out.includes(t)) out.push(t);
  }
  return out;
}

/** Copia al portapapeles de Steam. Devuelve false si no se pudo. */
export async function copyText(text: string): Promise<boolean> {
  try {
    await navigator.clipboard.writeText(text);
    return true;
  } catch {
    // Algunas versiones de Steam no dejan usar navigator.clipboard: metodo clasico.
  }
  try {
    const el = document.createElement("textarea");
    el.value = text;
    el.style.position = "fixed";
    el.style.opacity = "0";
    document.body.appendChild(el);
    el.select();
    const ok = document.execCommand("copy");
    el.remove();
    return ok;
  } catch {
    return false;
  }
}
