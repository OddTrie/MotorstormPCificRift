"""Example file edit: Kanaloa Bay's first event (Light Fantastic) at evening, 1 lap.

Run once (needs only Python 3; the launcher runs it for you when you enable the mod):

    python mods/example_evening_race/build.py [--disc <PS3_GAME/USRDIR>]

It pulls data/events/tickets/light_fantastic.ticket out of your own ms2.psarc,
changes three fields and saves it to files/, where the mod loader replaces the
original.
"""
import argparse, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)
import find_disc  # noqa: E402

TICKET = "data/events/tickets/light_fantastic.ticket"
EDITS = [
    ("<TicketTitle>Light Fantastic</TicketTitle>", "<TicketTitle>Light Fantastic (Evening)</TicketTitle>"),
    ("<Data>Track1a_KanaloaBay_Sky2_Midday</Data>", "<Data>Track1a_KanaloaBay_Sky4_Evening</Data>"),
    ("<Num_laps>2</Num_laps>", "<Num_laps>1</Num_laps>"),
]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--disc", default=find_disc.usrdir(ROOT), help="the game's PS3_GAME/USRDIR folder")
    a = ap.parse_args()
    psarc = os.path.join(a.disc, "ms2.psarc")
    if not os.path.isfile(psarc):
        sys.exit(f"no ms2.psarc in {a.disc}; pass --disc <PS3_GAME/USRDIR>")

    with tempfile.TemporaryDirectory() as work:
        subprocess.run([sys.executable, os.path.join(TOOLS, "psarc_extract.py"), psarc, "--out", work, TICKET],
                       check=True, stdout=subprocess.DEVNULL)
        with open(os.path.join(work, *TICKET.split("/")), newline="") as f:
            text = f.read()
    for old, new in EDITS:
        if text.count(old) != 1:
            sys.exit(f"unexpected ticket: {old} not found once")
        text = text.replace(old, new)

    dst = os.path.join(HERE, "files", *TICKET.split("/"))
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(dst, "w", newline="") as f:
        f.write(text)
    print(f"wrote {os.path.relpath(dst, ROOT)}")


if __name__ == "__main__":
    main()
