"""Comprueba una libreria de la capa (ELF de 32 o 64 bits) antes de publicarla.

    python -I layer/elfcheck.py bin/libflatline_layer.so bin/libflatline_layer32.so

Para cada archivo muestra la arquitectura, las librerias que necesita (DT_NEEDED), los simbolos
que exporta y las versiones de glibc que pide, y falla si:
  - exporta algo mas que vkNegotiateLoaderLayerInterfaceVersion (un operator new exportado,
    por ejemplo, podria mezclarse con el del juego);
  - pide una glibc mas nueva que la 2.17 (no cargaria en runtimes de Steam mas antiguos);
  - necesita librerias que no sean de glibc.
"""

import re
import struct
import sys

MACHINES = {3: "x86 (32 bits)", 62: "x86_64 (64 bits)"}
ALLOWED_NEEDED = {"libc.so.6", "libm.so.6", "libpthread.so.0", "libdl.so.2",
                  "ld-linux.so.2", "ld-linux-x86-64.so.2"}
MAX_GLIBC = (2, 17)


def check(path):
    data = open(path, "rb").read()
    if data[:4] != b"\x7fELF":
        raise SystemExit(f"{path}: no es un ELF")
    is64 = data[4] == 2
    end = "<"
    if is64:
        shoff, = struct.unpack_from(end + "Q", data, 0x28)
        shentsize, shnum, shstrndx = struct.unpack_from(end + "HHH", data, 0x3A)
        sec_fmt, sym_fmt, sym_size, dyn_fmt, dyn_size = end + "IIQQQQIIQQ", end + "IBBHQQ", 24, end + "qQ", 16
    else:
        shoff, = struct.unpack_from(end + "I", data, 0x20)
        shentsize, shnum, shstrndx = struct.unpack_from(end + "HHH", data, 0x2E)
        sec_fmt, sym_fmt, sym_size, dyn_fmt, dyn_size = end + "IIIIIIIIII", end + "IIIBBH", 16, end + "iI", 8
    machine, = struct.unpack_from(end + "H", data, 0x12)

    secs = []
    for i in range(shnum):
        f = struct.unpack_from(sec_fmt, data, shoff + i * shentsize)
        name, typ, off, size = f[0], f[1], f[4], f[5]
        secs.append({"name": name, "type": typ, "off": off, "size": size})

    def cstr(sec, off):
        o = sec["off"] + off
        return data[o:data.index(b"\0", o)].decode()

    shstr = secs[shstrndx]
    by = {cstr(shstr, s["name"]): s for s in secs}
    dyn, dynstr, dynsym = by[".dynamic"], by[".dynstr"], by[".dynsym"]

    needed = []
    for i in range(dyn["size"] // dyn_size):
        tag, val = struct.unpack_from(dyn_fmt, data, dyn["off"] + i * dyn_size)
        if tag == 1:
            needed.append(cstr(dynstr, val))

    exports = []
    for i in range(dynsym["size"] // sym_size):
        f = struct.unpack_from(sym_fmt, data, dynsym["off"] + i * sym_size)
        if is64:
            st_name, st_info, st_other, st_shndx = f[0], f[1], f[2], f[3]
        else:
            st_name, st_info, st_other, st_shndx = f[0], f[3], f[4], f[5]
        name = cstr(dynstr, st_name)
        if name and st_shndx != 0 and (st_info >> 4) in (1, 2) and (st_other & 3) == 0:
            exports.append(name)

    blob = data[dynstr["off"]:dynstr["off"] + dynstr["size"]]
    glibc = sorted({tuple(int(x) for x in v.split(b"."))
                    for v in re.findall(rb"GLIBC_([0-9]+(?:\.[0-9]+)+)", blob)})

    print(f"{path}: {MACHINES.get(machine, machine)}, ELF{'64' if is64 else '32'}")
    print(f"  necesita: {needed}")
    print(f"  exporta:  {exports}")
    print(f"  glibc:    {['.'.join(map(str, v)) for v in glibc]}")
    errors = []
    if exports != ["vkNegotiateLoaderLayerInterfaceVersion"]:
        errors.append("exporta algo mas que vkNegotiateLoaderLayerInterfaceVersion")
    if glibc and max(glibc) > MAX_GLIBC:
        errors.append(f"pide glibc {'.'.join(map(str, max(glibc)))} (> 2.17)")
    extra = set(needed) - ALLOWED_NEEDED
    if extra:
        errors.append(f"necesita librerias que no son de glibc: {sorted(extra)}")
    for e in errors:
        print(f"  FALLO: {e}")
    return machine, not errors


if __name__ == "__main__":
    ok = True
    for p in sys.argv[1:]:
        _, good = check(p)
        ok = ok and good
    print("OK" if ok else "HAY FALLOS")
    sys.exit(0 if ok else 1)
