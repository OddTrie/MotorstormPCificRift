"""Create a new mod skeleton in mods/<name>/.

    python tools/new_mod.py my_mod [--title "My mod"] [--author me] [--lua] [--patches]

Always writes mod.toml and an empty files/ folder (put replacement game files there,
using their USRDIR paths, e.g. files/data/events/tickets/light_fantastic.ticket).
--lua adds a main.lua starter, --patches a patches.txt template.
"""
import argparse, os, re, sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), ".."))
MODS = os.path.join(ROOT, "mods")

LUA = '''-- {title}: runs while the mod is enabled. Output goes to the game log.
-- API: ms.key("F7"), ms.log(...), ms.frame(), require("other_file_in_this_mod")

ms.log("loaded")

function on_frame(frame)
    -- called once per presented frame
end

function on_shutdown()
end
'''

PATCHES = '''# Memory patches for {title}. Addresses are guest (PS3) addresses.
# Lines outside a [section] are applied whenever the mod is enabled:
# be32 0x00A1B2C0 0x00000001

# A [section] is a cheat the player can toggle in the F10 menu:
[Example cheat]
desc = What it does
mode = frame
default = off
# f32 0x00C0FFEE 1.0
'''


def main():
    ap = argparse.ArgumentParser(description="Create a new mod skeleton in mods/<name>/")
    ap.add_argument("name", help="folder name: letters, digits, _ and -")
    ap.add_argument("--title", help="display name (default: from the folder name)")
    ap.add_argument("--author", default="")
    ap.add_argument("--lua", action="store_true", help="add a main.lua starter")
    ap.add_argument("--patches", action="store_true", help="add a patches.txt template")
    a = ap.parse_args()

    if not re.fullmatch(r"[A-Za-z0-9_-]+", a.name) or a.name.startswith("_"):
        sys.exit("name must be letters, digits, _ or -, and not start with _")
    d = os.path.join(MODS, a.name)
    if os.path.exists(d):
        sys.exit(f"mods/{a.name} already exists")
    title = a.title or a.name.replace("_", " ").replace("-", " ").capitalize()

    os.makedirs(os.path.join(d, "files"))
    with open(os.path.join(d, "mod.toml"), "w", newline="\n") as f:
        f.write(f'name = "{title}"\nversion = "1.0"\nauthor = "{a.author}"\ndescription = ""\n')
    made = ["mod.toml", "files/"]
    if a.lua:
        open(os.path.join(d, "main.lua"), "w", newline="\n").write(LUA.format(title=title))
        made.append("main.lua")
    if a.patches:
        open(os.path.join(d, "patches.txt"), "w", newline="\n").write(PATCHES.format(title=title))
        made.append("patches.txt")

    print(f"created mods/{a.name}/: " + ", ".join(made))
    print("it is enabled automatically the next time the game starts (toggle with F10)")


if __name__ == "__main__":
    main()
