"""Finds files in the Vagante install. Set VAGANTE_DIR to the game's folder to skip the Steam lookup."""
import os, re, winreg

def _steam_root():
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as k:
            return winreg.QueryValueEx(k, "SteamPath")[0]
    except OSError:
        return r"C:\Program Files (x86)\Steam"

def _game_dirs():
    if os.environ.get("VAGANTE_DIR"):
        return [os.environ["VAGANTE_DIR"]]
    steam = _steam_root()
    libs = []
    try:
        with open(os.path.join(steam, "steamapps", "libraryfolders.vdf"), encoding="utf-8") as f:
            libs = [p.replace("\\\\", "\\") for p in re.findall(r'"path"\s*"([^"]+)"', f.read(), re.I)]
    except OSError:
        pass
    return [os.path.join(lib, "steamapps", "common", "Vagante") for lib in libs + [steam]]

def game_file(name):
    dirs = _game_dirs()
    for d in dirs:
        p = os.path.join(d, name)
        if os.path.isfile(p):
            return p
    raise SystemExit("%s not found in: %s\nSet VAGANTE_DIR to the folder it's in." % (name, ", ".join(dirs)))
