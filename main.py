"""
FlatlineonDeck - backend de Decky Loader (v1).

Idea: cada frame tiene que quedarse en pantalla al menos N refrescos y nunca
menos. Con la pantalla a 90 Hz:
    90 FPS = 1 refresco  (11,11 ms)
    45 FPS = 2 refrescos (22,22 ms)
    30 FPS = 3 refrescos (33,33 ms)

Eso lo hace la sincronizacion vertical de DXVK (dxgi.syncInterval / d3d9.presentInterval),
que se pone en el comando de lanzamiento del juego. Si un frame llega tarde se
muestra mas tiempo, pero los siguientes no se adelantan para "recuperar":
el frametime puede subir por encima de la meta, nunca bajar.

El plugin NO toca nada al abrir o cerrar juegos (ni gamescope, ni la GPU, ni los
Hz). Solo:
  - guarda la configuracion y deja el comando en ~/Downloads,
  - lee (sin escribir) a cuantos Hz esta la pantalla,
  - opcionalmente reescribe la config de mangoapp (la grafica de Steam).
"""

import asyncio
import hashlib
import json
import os
import re
import shutil
import subprocess
import time

import decky


def _decky_attr(*names, default=None):
    """Lee la primera constante de Decky que exista (los nombres cambian entre versiones)."""
    for name in names:
        value = getattr(decky, name, None)
        if value:
            return value
    return default


DECKY_USER = _decky_attr("DECKY_USER", default="deck")
DECKY_USER_HOME = _decky_attr("DECKY_USER_HOME", default=f"/home/{DECKY_USER}")
SETTINGS_DIR = _decky_attr(
    "DECKY_PLUGIN_SETTINGS_DIR", "DECKY_SETTINGS_DIR",
    default=os.path.join(DECKY_USER_HOME, "homebrew", "settings", "FlatlineonDeck"),
)
SETTINGS_PATH = os.path.join(SETTINGS_DIR, "settings.json")
OVERLAY_BACKUP_PATH = os.path.join(SETTINGS_DIR, "mangoapp_backup.conf")
LAUNCH_FILE = os.path.join(DECKY_USER_HOME, "Downloads", "flatlineondeck-comando.txt")
# Lectura en vivo de la capa (FLATLINE_LIVE=1): live-<pid>.json y overlay.txt.
LIVE_DIR = os.path.join(DECKY_USER_HOME, ".cache", "flatlineondeck")
LIVE_OVERLAY = os.path.join(LIVE_DIR, "overlay.txt")
LIVE_MAX_AGE = 3.0  # s: mas viejo que esto = no hay juego midiendo ahora
WATCH_INTERVAL = 2.0
SESSION_REFRESH_TICKS = 15  # re-buscar la config de mangoapp cada ~30 s

MIN_FPS = 15
METHODS = {"dxvk", "layer"}  # dxvk = VSync de DXVK; layer = capa Vulkan de FlatlineonDeck
PLATFORMS = {"proton", "native"}  # juego de Windows con Proton / juego nativo de Linux

# Capa Vulkan propia (layer/flatline_layer.cpp). Va dentro del plugin y se instala
# en la carpeta del usuario como capa implicita: solo se activa con FLATLINE_LAYER=1.
PLUGIN_DIR = os.path.dirname(os.path.abspath(__file__))
LAYER_DIR = os.path.join(DECKY_USER_HOME, ".local", "share", "flatlineondeck")
LAYER_JSON_DIR = os.path.join(DECKY_USER_HOME, ".local", "share", "vulkan", "implicit_layer.d")
# Dos versiones de la capa: x86_64 para juegos de 64 bits y x86 para los de 32 bits (nativos
# antiguos y juegos DX9 de 32 bits en Proton). Cada una con su manifiesto: el cargador de Vulkan
# de cada juego solo puede abrir la de su arquitectura y se salta la otra (como MangoHud).
LAYER_ARCHES = [
    {"arch": "64", "name": "VK_LAYER_FLATLINE_pacing",
     "bundled": os.path.join(PLUGIN_DIR, "bin", "libflatline_layer.so"),
     "lib": os.path.join(LAYER_DIR, "libflatline_layer.so"),
     "json": os.path.join(LAYER_JSON_DIR, "flatlineondeck.json")},
    {"arch": "32", "name": "VK_LAYER_FLATLINE_pacing_32",
     "bundled": os.path.join(PLUGIN_DIR, "bin", "libflatline_layer32.so"),
     "lib": os.path.join(LAYER_DIR, "libflatline_layer32.so"),
     "json": os.path.join(LAYER_JSON_DIR, "flatlineondeck32.json")},
]
# La de 64 bits con los nombres de antes (instalaciones y pruebas existentes).
LAYER_BUNDLED = LAYER_ARCHES[0]["bundled"]
LAYER_LIB = LAYER_ARCHES[0]["lib"]
LAYER_JSON = LAYER_ARCHES[0]["json"]
LAYER_NAME = LAYER_ARCHES[0]["name"]
MOD_DLLS = {"dinput8", "dxgi", "d3d11", "d3d9", "winmm", "version", "dsound", "winhttp",
            "d3dcompiler_47"}
CUSTOM_DLL_RE = re.compile(r"^[a-z][a-z0-9_.-]{1,39}$")  # otros DLL escritos a mano

OVERLAY_MARK = "# flatlineondeck-overlay"
OVERLAY_MARKS = (OVERLAY_MARK, "# framelock-overlay")  # marcas de versiones antiguas

DEFAULT_SETTINGS = {
    # Refrescos por frame (1 = 90 FPS, 2 = 45, 3 = 30 con la pantalla a 90 Hz).
    "interval": 3,
    "hz": 0,          # frecuencia elegida (0 = la maxima de la pantalla)
    "queue": False,   # modo cola de la capa (FLATLINE_QUEUE=1)
    # Hilo de presentacion de la capa (FLATLINE_THREAD=1). Desde la v1.7 activa la regla de la
    # linea App (nunca baja de la meta), asi que va activado por defecto.
    "thread": True,
    "settings_version": 2,
    "method": "dxvk",
    "platform": "proton",  # proton o native (juego nativo de Linux: solo la capa)
    "opengl": False,       # juego nativo OpenGL: Zink lo traduce a Vulkan para la capa
    "mods": [],
    "custom_dlls": [],
    "disable_hdr": False,
    "proton_log": False,
    # Lectura en vivo de la capa en el comando (FLATLINE_LIVE=1).
    "live": True,
    # live_text: lectura precisa en la grafica (exec=cat overlay.txt).
    # dynamic: grafica con escala automatica (dynamic_frame_timing), mas sensible.
    "overlay": {"enabled": False, "style": "minimal", "position": "top-left",
                "live_text": False, "dynamic": False,
                "lows": True, "warn": True},
}

# product_name de /sys/class/dmi/id -> pantalla interna
PANELS = {
    "Jupiter": {"name": "LCD", "min_hz": 40, "max_hz": 60},
    "Galileo": {"name": "OLED", "min_hz": 45, "max_hz": 90},
}

# Modos de pantalla: frecuencia -> refrescos por frame ofrecidos (meta = Hz / N, siempre exacta).
#   90 Hz: 90, 45, 30 FPS     80 Hz: 40, 20 FPS     60 Hz: 60, 30 FPS
HZ_MODES = {90: (1, 2, 3), 80: (2, 4), 60: (1, 2)}

OVERLAY_STYLES = {
    "minimal": ["fps", "frametime", "frame_timing=1", "cpu_stats=0", "gpu_stats=0"],
    "full": ["fps", "frametime", "frame_timing=1", "cpu_stats", "cpu_temp", "gpu_stats",
             "gpu_temp", "gpu_power", "ram", "battery"],
}
POSITIONS = {"top-left", "top-right", "top-center", "bottom-left", "bottom-right"}
WARN_COLORS = {"slow": "FFA500", "ok": "39F900", "fast": "FF3B30"}  # naranja, verde, rojo


# ---------------------------------------------------------------- utilidades

def detect_panel():
    try:
        with open("/sys/class/dmi/id/product_name") as f:
            product = f.read().strip()
    except OSError:
        product = ""
    panel = dict(PANELS.get(product, {"name": "Desconocida", "max_hz": 60}))
    panel["product"] = product
    return panel


def hz_options(panel):
    """Frecuencias de HZ_MODES que admite la pantalla (OLED: 90/80/60; LCD: 60)."""
    lo, hi = panel.get("min_hz", 60), panel["max_hz"]
    return [hz for hz in sorted(HZ_MODES, reverse=True) if lo <= hz <= hi] or [hi]


def fps_options(refresh_hz):
    """Las metas de ese modo: refresco / N, con N entero y resultado entero."""
    options = []
    for interval in HZ_MODES.get(refresh_hz, (1, 2, 3)):
        if refresh_hz % interval == 0 and refresh_hz // interval >= MIN_FPS:
            options.append({"interval": interval, "fps": refresh_hz // interval})
    return options


def warn_thresholds(target):
    """Margen alrededor de la meta antes de cambiar de color (5 %, minimo 1 FPS)."""
    margin = max(1, round(target * 0.05))
    return target - margin, target + margin


def read_environ(pid):
    try:
        with open(f"/proc/{pid}/environ", "rb") as f:
            raw = f.read()
    except OSError:
        return {}
    env = {}
    for item in raw.split(b"\0"):
        if b"=" in item:
            k, v = item.split(b"=", 1)
            env[k.decode(errors="ignore")] = v.decode(errors="ignore")
    return env


def find_session_env():
    """DISPLAY / XAUTHORITY de Steam y la config de mangoapp, leidos de /proc."""
    priority = {"steam": 0, "gamescope": 1, "gamescope-sessi": 1, "mangoapp": 2}
    best, found = {}, {}
    try:
        pids = os.listdir("/proc")
    except OSError:
        pids = []
    for pid in pids:
        if not pid.isdigit():
            continue
        try:
            with open(f"/proc/{pid}/comm") as f:
                comm = f.read().strip()
        except OSError:
            continue
        if comm not in priority:
            continue
        env = read_environ(pid)
        for key in ("DISPLAY", "XAUTHORITY"):
            if key in env and (key not in best or priority[comm] < best[key][0]):
                best[key] = (priority[comm], env[key])
        cfg = env.get("MANGOHUD_CONFIGFILE")
        if cfg and (comm == "mangoapp" or "MANGOHUD_CONFIGFILE" not in found):
            found["MANGOHUD_CONFIGFILE"] = cfg
    for key, (_, value) in best.items():
        found[key] = value
    return found


def _user_ids():
    try:
        import pwd
        pw = pwd.getpwnam(DECKY_USER)
        return pw.pw_uid, pw.pw_gid
    except Exception:
        return None


def ensure_user_dir(path):
    """Crea las carpetas que falten y se las da al usuario (Decky corre como root)."""
    missing = []
    current = path
    while current and not os.path.isdir(current):
        missing.append(current)
        current = os.path.dirname(current)
    os.makedirs(path, exist_ok=True)
    ids = _user_ids()
    if ids:
        for d in missing:
            try:
                os.chown(d, *ids)
            except OSError:
                pass


def file_sha256(path):
    try:
        with open(path, "rb") as f:
            return hashlib.sha256(f.read()).hexdigest()
    except OSError:
        return None


def layer_manifest(arch=None):
    arch = arch or LAYER_ARCHES[0]
    return {
        "file_format_version": "1.0.0",
        "layer": {
            "name": arch["name"],
            "type": "GLOBAL",
            "library_path": arch["lib"],
            # Los cargadores recientes se saltan la de otra arquitectura sin intentar abrirla.
            "library_arch": arch["arch"],
            "api_version": "1.4.0",
            "implementation_version": "1",
            "description": "FlatlineonDeck: cada frame se queda en pantalla al menos N refrescos",
            "functions": {
                "vkNegotiateLoaderLayerInterfaceVersion": "vkNegotiateLoaderLayerInterfaceVersion",
            },
            "enable_environment": {"FLATLINE_LAYER": "1"},
            "disable_environment": {"DISABLE_FLATLINE_LAYER": "1"},
        },
    }


def layer_status():
    arches = []
    for a in LAYER_ARCHES:
        bundled = file_sha256(a["bundled"])
        installed = file_sha256(a["lib"])
        arches.append({
            "arch": a["arch"],
            "bundled": bundled is not None,
            "installed": installed is not None and os.path.exists(a["json"]),
            "up_to_date": bundled is None or (installed is not None and installed == bundled),
        })
    main_arch = arches[0]
    return {
        "bundled": main_arch["bundled"],
        "installed": main_arch["installed"],
        # Al dia = todas las que trae el plugin instaladas e iguales (tras actualizar desde la
        # v1.9, falta la de 32 bits y el panel ofrece "Actualizar capa").
        "up_to_date": all(a["up_to_date"] and (a["installed"] or not a["bundled"]) for a in arches),
        "arches": arches,
        "path": LAYER_DIR,
    }


def install_layer():
    if not os.path.exists(LAYER_BUNDLED):
        raise FileNotFoundError("Este plugin no trae bin/libflatline_layer.so")
    ensure_user_dir(LAYER_DIR)
    ensure_user_dir(LAYER_JSON_DIR)
    ids = _user_ids()
    installed = []
    for a in LAYER_ARCHES:
        if not os.path.exists(a["bundled"]):
            continue  # paquete sin la de 32 bits: se instala solo la de 64
        tmp = a["lib"] + ".tmp"
        shutil.copyfile(a["bundled"], tmp)
        os.chmod(tmp, 0o755)
        os.replace(tmp, a["lib"])  # reemplazo atomico: un juego abierto sigue con la version vieja
        with open(a["json"], "w") as f:
            json.dump(layer_manifest(a), f, indent=2)
        if ids:
            for path in (a["lib"], a["json"]):
                try:
                    os.chown(path, *ids)
                except OSError:
                    pass
        installed.append(a["arch"])
    decky.logger.info(f"Capa instalada en {LAYER_DIR} ({' y '.join(installed)} bits)")


def uninstall_layer():
    for a in LAYER_ARCHES:
        for path in (a["json"], a["lib"]):
            try:
                os.remove(path)
            except FileNotFoundError:
                pass
    decky.logger.info("Capa desinstalada")


# ------------------------------------------------------------- Flatpak
#
# Un juego Flatpak (p. ej. Zelda 64: Recompiled desde Discover) vive aislado: no ve la capa de
# ~/.local/share ni puede escribir en ~/.cache. Para esa app, el plugin:
#   1. copia la capa de 64 bits a ~/.var/app/<id>/data/flatlineondeck/ y su manifiesto a
#      ~/.var/app/<id>/data/vulkan/implicit_layer.d/ (dentro, XDG_DATA_HOME apunta ahi y el
#      cargador de Vulkan busca capas en esa carpeta);
#   2. le da acceso a ~/.cache/flatlineondeck (lectura en vivo) con flatpak override;
#   3. guarda las variables de la capa en la app (flatpak override --env), asi no hace falta
#      tocar las opciones de lanzamiento del acceso directo.

FLATPAK_ID_RE = re.compile(r"^(?=.{3,200}$)[A-Za-z][A-Za-z0-9_-]*(\.[A-Za-z0-9_-]+)+$")  # p. ej. org.foo.Bar; nunca "-..."
FLATPAK_ENV_KEYS = ("FLATLINE_LAYER", "FLATLINE_INTERVAL", "FLATLINE_HZ", "FLATLINE_THREAD",
                    "FLATLINE_QUEUE", "FLATLINE_LIVE", "FLATLINE_DEBUG", "MESA_LOADER_DRIVER_OVERRIDE")
FLATPAK_ENV_VALUE_RE = re.compile(r"^[A-Za-z0-9_.]{1,20}$")
FLATPAK_LIVE_FS = "~/.cache/flatlineondeck"


def run_flatpak(args):
    """flatpak como el usuario de la Deck (sus overrides van en ~/.local/share/flatpak)."""
    env = {"PATH": "/usr/bin:/bin", "HOME": DECKY_USER_HOME, "LANG": "C"}
    try:
        p = subprocess.run(["flatpak", *args], env=env, capture_output=True, text=True,
                           timeout=20, user=DECKY_USER)
    except FileNotFoundError:
        raise RuntimeError("flatpak no esta instalado")
    if p.returncode != 0:
        raise RuntimeError(f"flatpak {' '.join(args[:2])}: {p.stderr.strip()[:300]}")
    return p.stdout


def flatpak_paths(app_id):
    base = os.path.join(DECKY_USER_HOME, ".var", "app", app_id, "data")
    lib = os.path.join(base, "flatlineondeck", "libflatline_layer.so")
    manifest = os.path.join(base, "vulkan", "implicit_layer.d", "flatlineondeck.json")
    return lib, manifest


def flatpak_apps():
    """Apps Flatpak instaladas (del usuario o del sistema) y si ya tienen la capa."""
    out = run_flatpak(["list", "--app", "--columns=application,name"])
    apps, seen = [], set()
    bundled = file_sha256(LAYER_BUNDLED)
    for line in out.splitlines():
        parts = line.split("\t")
        app_id = parts[0].strip()
        if not FLATPAK_ID_RE.match(app_id) or app_id in seen:
            continue
        seen.add(app_id)
        lib, manifest = flatpak_paths(app_id)
        have = file_sha256(lib)
        apps.append({
            "id": app_id,
            "name": (parts[1].strip() if len(parts) > 1 else "") or app_id,
            "prepared": have is not None and os.path.exists(manifest),
            "up_to_date": have is not None and have == bundled,
        })
    apps.sort(key=lambda a: a["name"].lower())
    return apps


def check_flatpak_id(app_id):
    if not isinstance(app_id, str) or not FLATPAK_ID_RE.match(app_id):
        raise ValueError(f"id de Flatpak no valido: {app_id!r}")


def flatpak_apply(app_id, env):
    """Prepara la app: capa en su carpeta, acceso a la lectura en vivo y variables de la capa."""
    check_flatpak_id(app_id)
    if not os.path.exists(LAYER_BUNDLED):
        raise FileNotFoundError("Este plugin no trae bin/libflatline_layer.so")
    pairs = []
    for item in env or []:
        key, _, value = str(item).partition("=")
        if key not in FLATPAK_ENV_KEYS or not FLATPAK_ENV_VALUE_RE.match(value):
            raise ValueError(f"variable no permitida: {item!r}")
        pairs.append(f"{key}={value}")
    lib, manifest = flatpak_paths(app_id)
    ensure_user_dir(os.path.dirname(lib))
    ensure_user_dir(os.path.dirname(manifest))
    tmp = lib + ".tmp"
    shutil.copyfile(LAYER_BUNDLED, tmp)
    os.chmod(tmp, 0o755)
    os.replace(tmp, lib)
    data = layer_manifest()
    data["layer"]["library_path"] = lib  # ~/.var/app/<id> se ve igual dentro de la app
    with open(manifest, "w") as f:
        json.dump(data, f, indent=2)
    ids = _user_ids()
    if ids:
        for path in (lib, manifest):
            try:
                os.chown(path, *ids)
            except OSError:
                pass
    # Primero quitar las variables de antes (p. ej. FLATLINE_THREAD al pasar a modo cola).
    run_flatpak(["override", "--user", *[f"--unset-env={k}" for k in FLATPAK_ENV_KEYS], app_id])
    run_flatpak(["override", "--user", f"--filesystem={FLATPAK_LIVE_FS}:create",
                 *[f"--env={p}" for p in pairs], app_id])
    decky.logger.info(f"Capa preparada para el Flatpak {app_id}: {pairs}")


def flatpak_remove(app_id):
    check_flatpak_id(app_id)
    lib, manifest = flatpak_paths(app_id)
    for path in (manifest, lib):
        try:
            os.remove(path)
        except FileNotFoundError:
            pass
    run_flatpak(["override", "--user", f"--nofilesystem={FLATPAK_LIVE_FS}",
                 *[f"--unset-env={k}" for k in FLATPAK_ENV_KEYS], app_id])
    decky.logger.info(f"Capa quitada del Flatpak {app_id}")


def write_user_file(path, text):
    """Escribe un archivo en el home del usuario y se lo da a el (Decky corre como root)."""
    try:
        ensure_user_dir(os.path.dirname(path))
        with open(path, "w") as f:
            f.write(text)
        try:
            import pwd
            pw = pwd.getpwnam(DECKY_USER)
            os.chown(path, pw.pw_uid, pw.pw_gid)
        except Exception:
            pass
        return path
    except OSError as e:
        decky.logger.exception(f"No se pudo escribir {path}")
        return f"(no se pudo guardar: {e})"


# ------------------------------------------------------------------- plugin

class Plugin:
    async def _main(self):
        self._ensure_init()

    def _ensure_init(self):
        # Decky puede llamar a get_state antes de que termine _main.
        if getattr(self, "_initialized", False):
            return
        self._initialized = True
        self.settings = self._load_settings()
        self.panel = detect_panel()
        self.session = find_session_env()
        self.overlay_backup = self._load_overlay_backup()
        self._ticks = 0
        self.watch_task = asyncio.get_event_loop().create_task(self._watch())
        decky.logger.info(f"FlatlineonDeck iniciado. Pantalla: {self.panel}. Sesion: {self.session}")

    async def _unload(self):
        if getattr(self, "watch_task", None):
            self.watch_task.cancel()
        await asyncio.to_thread(self._restore_overlay)
        decky.logger.info("FlatlineonDeck descargado")

    async def _uninstall(self):
        pass

    # ---------------- ajustes
    def _load_settings(self):
        data = json.loads(json.dumps(DEFAULT_SETTINGS))
        try:
            with open(SETTINGS_PATH) as f:
                stored = json.load(f)
            for key in data:
                if key in stored:
                    if isinstance(data[key], dict) and isinstance(stored[key], dict):
                        data[key].update(stored[key])
                    else:
                        data[key] = stored[key]
            # v1.7: el hilo de presentacion pasa a estar activado (regla de la linea App).
            if int(stored.get("settings_version", 1)) < 2:
                data["thread"] = True
                data["queue"] = False
                data["settings_version"] = 2
        except FileNotFoundError:
            pass
        except Exception:
            decky.logger.exception("No se pudieron leer los ajustes; usando valores por defecto")
        return data

    def _save_settings(self):
        os.makedirs(os.path.dirname(SETTINGS_PATH), exist_ok=True)
        tmp = SETTINGS_PATH + ".tmp"
        with open(tmp, "w") as f:
            json.dump(self.settings, f, indent=2)
        os.replace(tmp, SETTINGS_PATH)

    def _hz(self):
        options = hz_options(self.panel)
        hz = self.settings.get("hz") or self.panel["max_hz"]
        return hz if hz in options else options[0]

    def _valid_interval(self, interval):
        allowed = [o["interval"] for o in fps_options(self._hz())]
        try:
            interval = int(interval)
        except (TypeError, ValueError):
            return allowed[-1]
        return interval if interval in allowed else allowed[-1]

    def _target_fps(self):
        return self._hz() // self._valid_interval(self.settings["interval"])

    def _state(self):
        return {
            "panel": self.panel,
            "hz": self._hz(),
            "hz_options": hz_options(self.panel),
            "queue": bool(self.settings.get("queue")),
            "thread": bool(self.settings.get("thread")),
            "live": bool(self.settings.get("live", True)),
            "options": fps_options(self._hz()),
            "interval": self._valid_interval(self.settings["interval"]),
            "method": self.settings["method"] if self.settings["method"] in METHODS else "dxvk",
            "platform": self.settings["platform"] if self.settings.get("platform") in PLATFORMS else "proton",
            "opengl": bool(self.settings.get("opengl")),
            "layer": layer_status(),
            "target_fps": self._target_fps(),
            "mods": self.settings["mods"],
            "custom_dlls": self.settings["custom_dlls"],
            "disable_hdr": self.settings["disable_hdr"],
            "proton_log": self.settings["proton_log"],
            "overlay": self.settings["overlay"],
            "overlay_file": self.session.get("MANGOHUD_CONFIGFILE"),
            "current_hz": self._read_current_hz(),
        }

    # ---------------- lectura de los Hz actuales (solo lectura)
    def _read_current_hz(self):
        """Lee GAMESCOPE_DISPLAY_REFRESH_RATE_FEEDBACK de la pantalla de Steam. No escribe nada."""
        env = {"PATH": "/usr/bin:/bin", "DISPLAY": self.session.get("DISPLAY", ":0"),
               "HOME": DECKY_USER_HOME, "LANG": "C"}
        if "XAUTHORITY" in self.session:
            env["XAUTHORITY"] = self.session["XAUTHORITY"]
        try:
            p = subprocess.run(["xprop", "-root", "GAMESCOPE_DISPLAY_REFRESH_RATE_FEEDBACK"],
                               env=env, capture_output=True, text=True, timeout=3, user=DECKY_USER)
        except Exception:
            return None
        m = re.search(r"=\s*(\d+)", p.stdout) if p.returncode == 0 else None
        return int(m.group(1)) if m else None

    # ---------------- overlay (mangoapp)
    def _overlay_text(self):
        ov = self.settings["overlay"]
        lines = [OVERLAY_MARK, "legacy_layout=0", "horizontal", "hud_compact",
                 "background_alpha=0.4", "round_corners=8", "font_size=20",
                 f"position={ov['position']}"]
        target = self._target_fps()
        if ov.get("warn", True):
            lo, hi = warn_thresholds(target)
            lines.append(f"custom_text=Meta {1000.0 / target:.5f} ms")
            lines += ["fps_color_change", f"fps_value={lo},{hi}",
                      f"fps_color={WARN_COLORS['slow']},{WARN_COLORS['ok']},{WARN_COLORS['fast']}"]
        if ov.get("live_text"):
            # mangoapp vuelve a ejecutar exec cada fps_sampling_period (0,5 s): muestra la
            # ultima lectura de la capa con 5 decimales (su propio numero de ms lleva 1 y es
            # la media de medio segundo).
            lines += ["custom_text=Ahora", f"exec=cat '{LIVE_OVERLAY}' 2>/dev/null"]
        lines += OVERLAY_STYLES.get(ov["style"], OVERLAY_STYLES["minimal"])
        if ov.get("dynamic"):
            # Escala de la grafica = minimo y maximo reales (no 0-50 ms) y con eje visible.
            lines += ["dynamic_frame_timing", "frame_timing_detailed"]
        if ov.get("lows", True):
            lines.append("fps_metrics=0.001,0.0001")  # 0.1% y 0.01% low
        return "\n".join(lines) + "\n"

    def _overlay_path(self):
        path = self.session.get("MANGOHUD_CONFIGFILE")
        return path if path and os.path.exists(path) else None

    @staticmethod
    def _write_in_place(path, text):
        # Escribir sobre el mismo inodo para que el inotify de mangoapp lo detecte.
        with open(path, "r+" if os.path.exists(path) else "w") as f:
            f.seek(0)
            f.write(text)
            f.truncate()

    def _enforce_overlay(self):
        if not self.settings["overlay"]["enabled"]:
            return
        path = self._overlay_path()
        if not path:
            return
        try:
            with open(path) as f:
                current = f.read()
        except OSError:
            return
        wanted = self._overlay_text()
        if current == wanted:
            return
        if not current.startswith(OVERLAY_MARKS):
            self._save_overlay_backup(current)  # lo que escribio Steam
        self._write_in_place(path, wanted)

    def _restore_overlay(self):
        path = self._overlay_path()
        if not path:
            return
        try:
            with open(path) as f:
                current = f.read()
            if current.startswith(OVERLAY_MARKS):
                self._write_in_place(path, self.overlay_backup or "no_display\n")
                self._save_overlay_backup(None)
        except OSError:
            decky.logger.exception("No se pudo restaurar la config de mangoapp")

    @staticmethod
    def _load_overlay_backup():
        try:
            with open(OVERLAY_BACKUP_PATH) as f:
                return f.read()
        except OSError:
            return None

    def _save_overlay_backup(self, text):
        """Guarda (o borra, con None) la copia de la config de Steam en disco."""
        self.overlay_backup = text
        try:
            if text is None:
                if os.path.exists(OVERLAY_BACKUP_PATH):
                    os.remove(OVERLAY_BACKUP_PATH)
                return
            os.makedirs(SETTINGS_DIR, exist_ok=True)
            tmp = OVERLAY_BACKUP_PATH + ".tmp"
            with open(tmp, "w") as f:
                f.write(text)
            os.replace(tmp, OVERLAY_BACKUP_PATH)
        except OSError:
            decky.logger.exception("No se pudo guardar la copia de la config de mangoapp")

    # ---------------- bucle (solo la grafica)
    def _clean_live(self):
        """Borra lecturas viejas (juego cerrado o colgado): que la grafica no muestre datos de antes."""
        now = time.time()
        try:
            names = os.listdir(LIVE_DIR)
        except OSError:
            return
        for name in names:
            path = os.path.join(LIVE_DIR, name)
            try:
                age = now - os.path.getmtime(path)
                if (name == "overlay.txt" and age > LIVE_MAX_AGE + 2) or \
                        (name.startswith("live-") and age > 60):
                    os.remove(path)
            except OSError:
                pass

    def _read_live(self):
        """La lectura mas reciente de la capa, o {"active": False} si no hay ninguna al dia."""
        best, best_mtime = None, 0.0
        try:
            names = os.listdir(LIVE_DIR)
        except OSError:
            names = []
        for name in names:
            if not (name.startswith("live-") and name.endswith(".json")):
                continue
            path = os.path.join(LIVE_DIR, name)
            try:
                mtime = os.path.getmtime(path)
            except OSError:
                continue
            if mtime > best_mtime:
                best, best_mtime = path, mtime
        age = time.time() - best_mtime
        if not best or age > LIVE_MAX_AGE:
            return {"active": False}
        try:
            with open(best) as f:
                data = json.load(f)
        except (OSError, ValueError):
            return {"active": False}
        data["active"] = True
        data["age"] = round(age, 2)
        return data

    def _tick(self):
        self._ticks += 1
        self._clean_live()
        if self._ticks % SESSION_REFRESH_TICKS == 0 or not self._overlay_path():
            self.session = find_session_env()
        self._enforce_overlay()

    async def _watch(self):
        while True:
            try:
                await asyncio.sleep(WATCH_INTERVAL)
                await asyncio.to_thread(self._tick)
            except asyncio.CancelledError:
                raise
            except Exception:
                decky.logger.exception("Error en el bucle de FlatlineonDeck")

    # ---------------- API para el frontend
    async def get_state(self):
        self._ensure_init()
        self.session = await asyncio.to_thread(find_session_env)
        return await asyncio.to_thread(self._state)

    async def save_config(self, config, command, game_name=None):
        """Guarda la meta y los mods, y deja el comando en ~/Downloads para copiarlo."""
        self._ensure_init()
        try:
            hz = int(config.get("hz") or 0)
        except (TypeError, ValueError):
            hz = 0
        if hz in hz_options(self.panel):
            self.settings["hz"] = hz
        self.settings["thread"] = bool(config.get("thread", False))
        self.settings["live"] = bool(config.get("live", True))
        self.settings["queue"] = bool(config.get("queue", False)) and not self.settings["thread"]
        self.settings["interval"] = self._valid_interval(config.get("interval"))
        if config.get("method") in METHODS:
            self.settings["method"] = config["method"]
        if config.get("platform") in PLATFORMS:
            self.settings["platform"] = config["platform"]
        self.settings["opengl"] = bool(config.get("opengl", False))
        if self.settings["platform"] == "native":
            self.settings["method"] = "layer"  # en juegos nativos solo existe la capa
        self.settings["mods"] = [m for m in config.get("mods", []) if m in MOD_DLLS]
        custom = []
        for d in config.get("custom_dlls", []) or []:
            d = str(d).strip().lower()
            if d.endswith(".dll"):
                d = d[:-4]
            if CUSTOM_DLL_RE.match(d) and d not in custom:
                custom.append(d)
        self.settings["custom_dlls"] = custom[:16]
        self.settings["disable_hdr"] = bool(config.get("disable_hdr", False))
        self.settings["proton_log"] = bool(config.get("proton_log", False))
        self._save_settings()
        text = (
            "Comando de lanzamiento generado por FlatlineonDeck\n"
            f"Juego: {game_name or '-'}\n"
            f"Meta: {self._target_fps()} FPS ({1000.0 / self._target_fps():.5f} ms) con la pantalla a {self._hz()} Hz\n\n"
            "Copia la linea de abajo en Steam > juego > Propiedades > General > Opciones de lanzamiento\n"
            "(sustituye lo que haya, ya incluye los mods que marcaste) y reinicia el juego.\n\n"
            f"{str(command)[:2000]}\n"
        )
        path = await asyncio.to_thread(write_user_file, LAUNCH_FILE, text)
        return {"path": path, "state": await asyncio.to_thread(self._state)}

    async def get_live(self):
        self._ensure_init()
        return await asyncio.to_thread(self._read_live)

    async def install_layer(self):
        self._ensure_init()
        await asyncio.to_thread(install_layer)
        return await asyncio.to_thread(self._state)

    async def uninstall_layer(self):
        self._ensure_init()
        await asyncio.to_thread(uninstall_layer)
        return await asyncio.to_thread(self._state)

    async def get_flatpak_apps(self):
        self._ensure_init()
        try:
            return {"ok": True, "apps": await asyncio.to_thread(flatpak_apps)}
        except Exception as e:
            return {"ok": False, "error": str(e), "apps": []}

    async def flatpak_apply(self, app_id, env):
        self._ensure_init()
        await asyncio.to_thread(flatpak_apply, app_id, env)
        return await self.get_flatpak_apps()

    async def flatpak_remove(self, app_id):
        self._ensure_init()
        await asyncio.to_thread(flatpak_remove, app_id)
        return await self.get_flatpak_apps()

    async def set_overlay(self, overlay):
        self._ensure_init()
        ov = self.settings["overlay"]
        ov["enabled"] = bool(overlay.get("enabled", ov["enabled"]))
        if overlay.get("style") in OVERLAY_STYLES:
            ov["style"] = overlay["style"]
        if overlay.get("position") in POSITIONS:
            ov["position"] = overlay["position"]
        for key in ("lows", "warn", "live_text", "dynamic"):
            if key in overlay:
                ov[key] = bool(overlay[key])
        self._save_settings()
        self.session = await asyncio.to_thread(find_session_env)
        if ov["enabled"]:
            await asyncio.to_thread(self._enforce_overlay)
        else:
            await asyncio.to_thread(self._restore_overlay)
        return await asyncio.to_thread(self._state)
