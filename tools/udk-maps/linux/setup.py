#!/usr/bin/env python3
"""Prepares UDK for editing a Global Agenda map, like setup.bat does on Windows.

Copies the packages the map needs from your own game into UDK and patches the
copies. Game files are only read. Needs Python 3.6 or newer, nothing else.

  python3 setup.py [game folder] [UDK folder]
"""
import os
import shutil
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
WINE_HELP = """
Start UDK from its folder with: wine Binaries/Win64/UDK.exe editor

The first time, in the Wine prefix you use for UDK:
  - winetricks dotnet40 d3dcompiler_43 d3dx9_43
    and set d3dcompiler_43 and d3dx9_43 to "native,builtin" in winecfg.
  - Black panels, or "Fully Load" greyed out:
    wine reg add "HKCU\\Software\\Microsoft\\Avalon.Graphics" /v DisableHWAcceleration /t REG_DWORD /d 1 /f
  - Slow in full maps: put DXVK's 64-bit d3d9.dll next to UDK.exe (needs Vulkan 1.3).
  - Dragging from the Content Browser can crash UDK. Click the mesh there
    once, then right-click a surface in the 3D view and choose Add StaticMesh."""


def ask_folder(path, text, check):
    while True:
        path = os.path.expanduser((path or input(text + ": ")).strip().strip("'\""))
        if path and os.path.isdir(os.path.join(path, check)):
            return path
        print(f"  '{path}' is not the right folder (no {check} inside).")
        path = ""


def patched(source):
    with open(source, "rb") as f:
        d = bytearray(f.read())
    if len(d) < 64 or d[:4] != b"\xC1\x83\x2A\x9E":
        raise ValueError(f"{source} is not a game package")
    d[6:8] = b"\0\0"  # licensee version
    n = struct.unpack_from("<i", d, 12)[0]  # folder name length; negative means UTF-16
    d[16 + (n if n >= 0 else -2 * n)] &= 0xF7  # "cooked" flag
    return d


def main(args):
    game = ask_folder(args[0] if args else "", 'Global Agenda folder (contains "tggame")', "tggame/CookedPC")
    udk = ask_folder(args[1] if len(args) > 1 else "", 'UDK folder (contains "UDKGame")', "UDKGame/Content")
    cooked = os.path.join(game, "tggame", "CookedPC")
    packages = os.path.join(udk, "UDKGame", "Content", "GlobalAgenda")
    maps = os.path.join(udk, "UDKGame", "Content", "Maps", "GlobalAgenda")
    os.makedirs(packages, exist_ok=True)
    os.makedirs(maps, exist_ok=True)

    print("Looking for the game packages...")
    # File names are matched without case, as on Windows.
    found = {f.lower(): os.path.join(folder, f) for folder, _, files in os.walk(cooked) for f in files}
    have = {f.lower() for f in os.listdir(packages)}
    copied, kept, missing = 0, 0, []
    with open(os.path.join(HERE, "packages.txt")) as f:
        wanted = [line.strip() for line in f if line.strip()]
    for rel in wanted:
        name = rel.split("/")[-1]
        if name.lower() in have:
            kept += 1
            continue
        source = os.path.join(cooked, rel)
        if not os.path.isfile(source):
            source = found.get(name.lower())
        if not source:
            missing.append(name)
            continue
        target = os.path.join(packages, name)
        with open(target + ".tmp", "wb") as f:
            f.write(patched(source))
        os.replace(target + ".tmp", target)
        copied += 1
    print(f"{copied} packages copied, {kept} already there.")

    for name in sorted(os.listdir(HERE)):
        if name.lower().endswith(".udk"):
            target = os.path.join(maps, name)
            if os.path.exists(target):
                print(f"Kept your existing {target} (rename it first if you want the downloaded copy)")
            else:
                shutil.copyfile(os.path.join(HERE, name), target)
                print(f"Map: {target}")
    if missing:
        sys.exit("NOT FOUND in your game: " + ", ".join(missing))
    print("Done." if os.name == "nt" else "Done.\n" + WINE_HELP)


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except (OSError, ValueError) as e:
        sys.exit(f"FAILED: {e}")
    except (KeyboardInterrupt, EOFError):
        sys.exit("\nStopped.")
