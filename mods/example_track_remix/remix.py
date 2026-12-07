"""Example event remix: run an existing event on another track, sky and vehicle mix.

    python mods/example_track_remix/remix.py [--event light_fantastic] [--track rift]
        [--sky evening] [--laps 2] [--vehicles bike,atv] [--title "..."] [--disc <USRDIR>]

With no options it rebuilds the shipped remix: Light Fantastic moved to The Rift
at evening, 2 laps, bikes and ATVs only.

An event is one XML file, data/events/tickets/<event>.ticket. This script pulls
the original out of ms2.psarc, rewrites the fields below and saves it to
files/data/events/tickets/, where the mod loader replaces the original:

    World, AI_Folder    which track geometry and AI racing lines load
    Track_Name          name shown in menus
    Environment         sky and lighting (env/<name>.rpk); any sky works on any track
    Gag_Abort_Volumes   per-track trigger volumes (GagAbort1..N)
    Num_laps, TicketTitle
    <Bike>..<Monster>   which classes the player may pick
    Grid                each AI racer's Vehicle_Class (Index is the class number)

Each AI driver only has vehicles for some classes. Giving a driver a class they
never race in stock crashes the race load (missing split_vehicles/<car>.rpk), so
drivers are swapped for ones the stock tickets show in that class.
"""
import argparse, os, re, shutil, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
TOOLS = os.path.join(ROOT, "tools")
sys.path.insert(0, TOOLS)
import find_disc  # noqa: E402

# short name: (World, AI_Folder, Track_Name, sky prefix, number of GagAbort volumes)
TRACKS = {
    "kanaloa":    ("track_happy_jungle",       "track_happy_jungle",       "Kanaloa Bay",     "Track1a_KanaloaBay",     8),
    "sugarrush":  ("track_sugarplant",         "track_sugarplant",         "Sugar Rush",      "Track2a_SugarRush",      17),
    "mudslide":   ("track_mudslide",           "track_mudslide",           "Mudslide",        "Track3a_Mudslide",       5),
    "cascade":    ("track_jurassicwaterfall",  "track_jurassicwaterfall",  "Cascade Falls",   "Track4a_CascadeFalls",   2),
    "beachcomber":("track_coastlinerun",       "track_coastlinerun",       "Beachcomber",     "Track5a_BeachComber",    6),
    "colossus":   ("track_colossus_canyon",    "track_colossus_canyon",    "Colossus Canyon", "Track6a_ColossusCanyon", 6),
    "caldera":    ("track_calderaRidgeRace",   "track_calderaRidgeRace",   "Caldera Ridge",   "Track7a_CalderaRidge",   10),
    "badlands":   ("track_volcanicwastelands", "track_volcanicwastelands", "Badlands",        "Track8a_Badlands",       10),
    "edge":       ("track_edge",               "track_edge",               "The Edge",        "Track9a_TheEdge",        9),
    "paradise":   ("track_blackrock",          "track_blackRock",          "Paradise Beach",  "Track10a_ParadiseBeach", 1),
    "rift":       ("track_rift",               "track_rift",               "The Rift",        "Track11a_TheRift",       6),
    "scorched":   ("track_scorched",           "track_scorched",           "Scorched",        "Track12a_Scorched",      5),
    "razorback":  ("track_reborn",             "track_reborn",             "Razorback",       "Track13a_Razorback",     5),
    "raingod":    ("track_raingod_spire",      "track_raingod_spire",      "Rain God Spires", "Track14a_RaingodSpires", 8),
    "wildfire":   ("Track_davetona",           "Track_davetona",           "Wildfire",        "Track15a_Wildfire",      13),
    "riptide":    ("track_XBeach",             "track_Xbeach",             "Riptide",         "Track16a_Riptide",       6),
}
SKIES = {"morning": "Sky1_Morning", "midday": "Sky2_Midday", "afternoon": "Sky3_Afternoon", "evening": "Sky4_Evening"}
CLASSES = ["Monster", "BigRig", "Mudplugger", "RaceTruck", "RallyCar", "Buggy", "Atv", "Bike"]  # Index = position


def field(t, tag, value):
    """Set <tag>value</tag> or <tag><Data>value</Data></tag>, whichever the ticket uses."""
    t, n = re.subn(rf"(<{tag}>\s*<Data>)[^<]*(</Data>)", rf"\g<1>{value}\g<2>", t, count=1)
    if not n:
        t, n = re.subn(rf"(<{tag}>)[^<]*(</{tag}>)", rf"\g<1>{value}\g<2>", t, count=1)
    if not n:
        sys.exit(f"ticket has no <{tag}>")
    return t


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--event", default="light_fantastic", help="ticket name in data/events/tickets/")
    ap.add_argument("--track", default="rift", choices=sorted(TRACKS))
    ap.add_argument("--sky", default="evening", help="morning, midday, afternoon, evening, or <track>:<sky>")
    ap.add_argument("--laps", type=int, default=2)
    ap.add_argument("--vehicles", default="bike,atv", help="comma list of " + ",".join(c.lower() for c in CLASSES)
                    + ", or 'keep'")
    ap.add_argument("--title", help="event name in menus (default: '<event> (<track>)')")
    ap.add_argument("--disc", default=find_disc.usrdir(ROOT))
    a = ap.parse_args()

    psarc = os.path.join(a.disc, "ms2.psarc")
    if not os.path.isfile(psarc):
        sys.exit(f"no ms2.psarc in {a.disc}; pass --disc <PS3_GAME/USRDIR>")
    world, ai, name, sky_prefix, gags = TRACKS[a.track]
    sky_track, _, sky = a.sky.rpartition(":")
    if sky not in SKIES:
        sys.exit(f"--sky must be one of {', '.join(SKIES)}")
    env = f"{TRACKS[sky_track][3] if sky_track else sky_prefix}_{SKIES[sky]}"

    rel = f"data/events/tickets/{a.event}.ticket"
    work = tempfile.mkdtemp(prefix="remix_")
    try:
        subprocess.run([sys.executable, os.path.join(TOOLS, "psarc_extract.py"), psarc, "--out", work,
                        "data/events/tickets/"], check=True, stdout=subprocess.DEVNULL)
        tdir = os.path.join(work, "data", "events", "tickets")
        src = os.path.join(tdir, f"{a.event}.ticket")
        if not os.path.isfile(src):
            sys.exit(f"no event '{a.event}' (see data/events/tickets/ in ms2.psarc)")
        t = open(src, encoding="utf-8", newline="").read()
        drivers = {c: set() for c in CLASSES}     # class -> AI drivers that race it in stock events
        for f in os.listdir(tdir):
            for m in re.finditer(r'<StartGridCar Name="([^"]*)"[^>]*Class="(\w+)" PlayerSlot="False"',
                                 open(os.path.join(tdir, f), encoding="utf-8").read()):
                drivers.setdefault(m.group(2), set()).add(m.group(1))
    finally:
        shutil.rmtree(work, ignore_errors=True)

    title = a.title or f"{re.search(r'<TicketTitle>(.*?)<', t).group(1)} ({name})"
    t = field(t, "TicketTitle", title)
    t = field(t, "World", world)
    t = field(t, "AI_Folder", ai)
    t = field(t, "Track_Name", name)
    t = field(t, "Environment", env)
    t = field(t, "Num_laps", a.laps)
    nl = "\r\n" if "\r\n" in t else "\n"
    vols = "".join(f"{nl}            <Volume>GagAbort{i}</Volume>" for i in range(1, gags + 1))
    t = re.sub(r"(<Gag_Abort_Volumes>).*?(\s*</Gag_Abort_Volumes>)", rf"\g<1>{vols}\g<2>", t, count=1, flags=re.S)

    if a.vehicles != "keep":
        want = [c for v in a.vehicles.split(",") for c in CLASSES if c.lower() == v.strip().lower()]
        if not want:
            sys.exit("--vehicles: no known class given")
        for c in CLASSES:
            t = field(t, c, "True" if c in want else "False")
        # Hand AI racers the chosen classes in turn. The player's slot keeps its entry:
        # the player picks their own vehicle from the classes allowed above.
        n = 0
        used = set(re.findall(r'<StartGridCar Name="([^"]*)"', t))
        def car(m):
            nonlocal n
            c = want[n % len(want)]
            n += 1
            s = re.sub(r'Class="\w+"', f'Class="{c}"', m.group(0), count=1)
            s = re.sub(r"<Index>\d+</Index>(\s*)<Data>\w+</Data>",
                       rf"<Index>{CLASSES.index(c)}</Index>\g<1><Data>{c}</Data>", s, count=1)
            who = re.search(r'Name="([^"]*)"', s).group(1)
            if who not in drivers[c]:              # no vehicle for this class: pick a free driver who has one
                new = sorted(drivers[c] - used)[0]
                used.add(new)
                s = s.replace(f'Name="{who}"', f'Name="{new}"', 1).replace(f"<Data>{who}</Data>", f"<Data>{new}</Data>", 1)
            return s
        t = re.sub(r'<StartGridCar [^>]*PlayerSlot="False">.*?</StartGridCar>', car, t, flags=re.S)

    out_dir = os.path.join(HERE, "files", "data", "events", "tickets")
    shutil.rmtree(os.path.join(HERE, "files"), ignore_errors=True)
    os.makedirs(out_dir)
    dst = os.path.join(out_dir, f"{a.event}.ticket")
    open(dst, "w", encoding="utf-8", newline="").write(t)
    print(f"wrote {os.path.relpath(dst, ROOT)}: '{title}' on {name}, sky {env}, {a.laps} laps")


if __name__ == "__main__":
    main()
