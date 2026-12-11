"""Pruebas del backend (main.py) sin Decky ni Steam Deck: un modulo `decky` falso y una carpeta temporal.

    python -I tests/test_backend.py
"""

import asyncio
import json
import logging
import os
import sys
import tempfile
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

    # Capa: instalar / desinstalar en la carpeta del usuario
    if os.path.exists(main.LAYER_BUNDLED):
        st = await p.install_layer()
        check(st["layer"]["installed"] and st["layer"]["up_to_date"], st["layer"])
        man = json.load(open(main.LAYER_JSON))
        check(man["layer"]["library_path"] == main.LAYER_LIB, man)
        check(man["layer"]["enable_environment"] == {"FLATLINE_LAYER": "1"}, man)
        st = await p.uninstall_layer()
        check(not st["layer"]["installed"], st["layer"])

    print("OK backend")


asyncio.run(run())
