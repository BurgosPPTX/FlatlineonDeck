"""Pruebas del backend (main.py) sin Decky ni Steam Deck: un modulo `decky` falso y una carpeta temporal.

    python -I tests/test_backend.py
"""

import asyncio
import json
import logging
import os
import sys
import tempfile
import time
import types

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

fake = types.ModuleType("decky")
fake.logger = logging.getLogger("test")
TMP = tempfile.mkdtemp()
fake.DECKY_PLUGIN_SETTINGS_DIR = TMP
fake.DECKY_USER_HOME = TMP
sys.modules["decky"] = fake
sys.path.insert(0, ROOT)
import main  # noqa: E402

OLED = {"name": "OLED", "min_hz": 45, "max_hz": 90, "product": "Galileo"}
LCD = {"name": "LCD", "min_hz": 40, "max_hz": 60, "product": "Jupiter"}


def check(cond, msg=""):
    if not cond:
        raise SystemExit(f"FALLO: {msg}")


# Modos de pantalla y metas (siempre divisores exactos de los Hz)
check(main.hz_options(OLED) == [90, 80, 60], main.hz_options(OLED))
check(main.hz_options(LCD) == [60], main.hz_options(LCD))
fps = lambda hz: [o["fps"] for o in main.fps_options(hz)]  # noqa: E731
check(fps(90) == [90, 45, 30] and fps(80) == [40, 20] and fps(60) == [60, 30], (fps(90), fps(80), fps(60)))

# Sin Deck: Hz leidos por "xprop" simulado, sesion vacia, config de mangoapp en la carpeta temporal
MANGO = os.path.join(TMP, "mangohud.config")
with open(MANGO, "w") as f:
    f.write("fps_limit=0\nno_display\n")  # lo que escribe Steam
main.subprocess.run = lambda *a, **k: type("P", (), {"stdout": "X(CARDINAL) = 90", "returncode": 0})()
main.detect_panel = lambda: dict(OLED)
main.find_session_env = lambda: {"DISPLAY": ":0", "MANGOHUD_CONFIGFILE": MANGO}


async def run():
    p = main.Plugin()
    p._ensure_init()
    p.watch_task.cancel()

    st = await p.get_state()
    check(st["hz"] == 90 and st["target_fps"] == 30 and st["current_hz"] == 90, st)

    # Meta con 5 decimales en el archivo del comando
    r = await p.save_config({"interval": 3, "hz": 90, "mods": ["dinput8", "evil;rm"]}, "CMD %command%", "Juego")
    text = open(r["path"], encoding="utf-8").read()
    check("Meta: 30 FPS (33.33333 ms) con la pantalla a 90 Hz" in text, text)
    check("CMD %command%" in text and r["state"]["mods"] == ["dinput8"], r["state"])

    # Grafica: "Meta 33.33333 ms" y colores segun la meta; al apagarla vuelve lo de Steam
    await p.set_overlay({"enabled": True})
    txt = open(MANGO).read()
    check(txt.startswith(main.OVERLAY_MARK), txt)
    check("custom_text=Meta 33.33333 ms" in txt and "fps_value=28,32" in txt, txt)
    await p.save_config({"interval": 2, "hz": 80}, "x")
    check("custom_text=Meta 25.00000 ms" in p._overlay_text(), p._overlay_text())
    await p.save_config({"interval": 3, "hz": 90}, "x")
    await p.set_overlay({"enabled": False})
    check(open(MANGO).read() == "fps_limit=0\nno_display\n", open(MANGO).read())

    # Frecuencias y metas no validas
    r = (await p.save_config({"hz": 80, "interval": 3}, "x"))["state"]
    check(r["hz"] == 80 and r["target_fps"] in (40, 20), r)
    r = (await p.save_config({"hz": 75, "interval": 2}, "x"))["state"]
    check(r["hz"] == 80, r)  # 75 Hz no se ofrece: se queda la anterior

    # Tipo de juego: nativo de Linux fuerza la capa; OpenGL (Zink) se guarda; valores raros se ignoran
    check(st["platform"] == "proton" and st["opengl"] is False, st)
    r = (await p.save_config({"interval": 3, "hz": 90, "method": "dxvk", "platform": "native", "opengl": True}, "x"))["state"]
    check(r["platform"] == "native" and r["method"] == "layer" and r["opengl"] is True, r)
    r = (await p.save_config({"interval": 3, "hz": 90, "platform": "mac"}, "x"))["state"]
    check(r["platform"] == "native" and r["opengl"] is False, r)
    r = (await p.save_config({"interval": 3, "hz": 90, "method": "dxvk", "platform": "proton"}, "x"))["state"]
    check(r["platform"] == "proton" and r["method"] == "dxvk", r)

    # Lectura en vivo: el comando la activa por defecto y se puede quitar
    check(st["live"] is True, st)
    r = (await p.save_config({"interval": 3, "hz": 90, "live": False}, "x"))["state"]
    check(r["live"] is False, r)
    await p.save_config({"interval": 3, "hz": 90}, "x")

    # Lectura en vivo: archivo reciente de la capa -> activa; viejo -> sin lectura
    check((await p.get_live()) == {"active": False}, "sin archivos")
    os.makedirs(main.LIVE_DIR, exist_ok=True)
    live_path = os.path.join(main.LIVE_DIR, "live-4242.json")
    with open(live_path, "w") as f:
        f.write('{"n": 3, "period_ns": 11111111, "goal_ns": 33333333, "hz": 90.00000, "fps": 30.000, '
                '"frames": 15, "disp_last_ns": 33333333, "disp_min_ns": 33333333, "disp_max_ns": 44444444, '
                '"below": 0, "late": 1, "thread": true, "queue": false, "app": true, "app_last_ns": 33333210, '
                '"app_min_ns": 33331000, "app_max_ns": 33336000, "app_below": 2}\n')
    live = await p.get_live()
    check(live["active"] and live["goal_ns"] == 33333333 and live["app_last_ns"] == 33333210, live)
    old = time.time() - 10
    os.utime(live_path, (old, old))
    check((await p.get_live()) == {"active": False}, "archivo viejo")
    # Limpieza: overlay.txt viejo y live-*.json de hace mas de un minuto se borran
    with open(main.LIVE_OVERLAY, "w") as f:
        f.write("33.33333 ms (33.33333-33.33333)")
    os.utime(main.LIVE_OVERLAY, (old, old))
    very_old = time.time() - 120
    os.utime(live_path, (very_old, very_old))
    p._clean_live()
    check(not os.path.exists(main.LIVE_OVERLAY) and not os.path.exists(live_path), os.listdir(main.LIVE_DIR))

    # Grafica: lectura precisa (exec) y escala automatica, solo si se activan
    txt = p._overlay_text()
    check("exec=" not in txt and "dynamic_frame_timing" not in txt, txt)
    await p.set_overlay({"enabled": False, "live_text": True, "dynamic": True})
    txt = p._overlay_text()
    check("custom_text=Ahora" in txt and f"exec=cat '{main.LIVE_OVERLAY}' 2>/dev/null" in txt, txt)
    check("dynamic_frame_timing" in txt and "frame_timing_detailed" in txt, txt)
    check(txt.index("custom_text=Ahora") < txt.index("exec="), txt)  # la lectura va tras su etiqueta

    # Flatpak: con un comando flatpak simulado
    calls = []
    zelda = "io.github.zelda64recomp.zelda64recomp"

    def fake_flatpak(args):
        calls.append(args)
        if args[0] == "list":
            return f"{zelda}\tZelda 64: Recompiled\norg.mozilla.firefox\tFirefox\n"
        return ""
    main.run_flatpak = fake_flatpak
    r = await p.get_flatpak_apps()
    check(r["ok"] and [a["id"] for a in r["apps"]] == ["org.mozilla.firefox", zelda], r)
    check(not any(a["prepared"] for a in r["apps"]), r)
    env = ["FLATLINE_LAYER=1", "FLATLINE_INTERVAL=3", "FLATLINE_HZ=90", "FLATLINE_THREAD=1", "FLATLINE_LIVE=1"]
    calls.clear()
    r = await p.flatpak_apply(zelda, env)
    lib, manifest = main.flatpak_paths(zelda)
    check(lib == os.path.join(TMP, ".var", "app", zelda, "data", "flatlineondeck", "libflatline_layer.so"), lib)
    check(open(lib, "rb").read() == open(main.LAYER_BUNDLED, "rb").read(), lib)
    man = json.load(open(manifest))["layer"]
    check(man["library_path"] == lib and man["enable_environment"] == {"FLATLINE_LAYER": "1"}, man)
    unset, setcall = calls[0], calls[1]
    check(unset[:2] == ["override", "--user"] and unset[-1] == zelda, unset)
    check({a for a in unset if a.startswith("--unset-env=")} ==
          {f"--unset-env={k}" for k in main.FLATPAK_ENV_KEYS}, unset)
    check(setcall == ["override", "--user", "--filesystem=~/.cache/flatlineondeck:create",
                      *[f"--env={e}" for e in env], zelda], setcall)
    app = [a for a in r["apps"] if a["id"] == zelda][0]
    check(app["prepared"] and app["up_to_date"], app)
    for bad_id, bad_env in ((zelda + "; rm -rf ~", env), ("--system", env),
                            (zelda, ["LD_PRELOAD=/tmp/x.so"]), (zelda, ["FLATLINE_HZ=90 --filesystem=host"])):
        try:
            await p.flatpak_apply(bad_id, bad_env)
            check(False, f"acepto {bad_id!r} {bad_env!r}")
        except ValueError:
            pass
    calls.clear()
    r = await p.flatpak_remove(zelda)
    check(not os.path.exists(lib) and not os.path.exists(manifest), "quedan archivos")
    check(calls[0][:3] == ["override", "--user", "--nofilesystem=~/.cache/flatlineondeck"] and calls[0][-1] == zelda, calls)
    check(not [a for a in r["apps"] if a["id"] == zelda][0]["prepared"], r)

    # Capa: instalar / desinstalar en la carpeta del usuario, en 64 y 32 bits
    check([a["arch"] for a in main.LAYER_ARCHES] == ["64", "32"], main.LAYER_ARCHES)
    for a in main.LAYER_ARCHES:
        check(os.path.exists(a["bundled"]), f"el repositorio no trae {a['bundled']}")
    st = await p.get_state()
    check(not st["layer"]["installed"] and not st["layer"]["up_to_date"], st["layer"])
    st = await p.install_layer()
    check(st["layer"]["installed"] and st["layer"]["up_to_date"], st["layer"])
    check([(a["arch"], a["installed"]) for a in st["layer"]["arches"]] == [("64", True), ("32", True)], st["layer"])
    names = set()
    for a in main.LAYER_ARCHES:
        man = json.load(open(a["json"]))["layer"]
        check(man["library_path"] == a["lib"] and man["library_arch"] == a["arch"], man)
        check(man["enable_environment"] == {"FLATLINE_LAYER": "1"}, man)
        check(open(a["lib"], "rb").read() == open(a["bundled"], "rb").read(), a["lib"])
        names.add(man["name"])
    check(names == {"VK_LAYER_FLATLINE_pacing", "VK_LAYER_FLATLINE_pacing_32"}, names)
    # Instalacion de la v1.9 (solo 64 bits): el panel debe ofrecer "Actualizar capa"
    os.remove(main.LAYER_ARCHES[1]["lib"])
    os.remove(main.LAYER_ARCHES[1]["json"])
    st = await p.get_state()
    check(st["layer"]["installed"] and not st["layer"]["up_to_date"], st["layer"])
    st = await p.uninstall_layer()
    check(not st["layer"]["installed"], st["layer"])
    for a in main.LAYER_ARCHES:
        check(not os.path.exists(a["lib"]) and not os.path.exists(a["json"]), a)

    print("OK backend")


asyncio.run(run())
