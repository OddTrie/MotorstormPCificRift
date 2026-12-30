"""MotorStorm PCific Rift setup window (Tk). install.sh starts it when there is a desktop and Python has
tkinter, and does the real work: this runs  install.sh --machine <choices>  and shows its output.
Lines from install.sh: STEP <text>, PROGRESS <n>, INFO <text>, ERROR <text> (\\n stands for a newline)."""
import os, queue, shutil, signal, subprocess, sys, threading
import tkinter as tk
from tkinter import filedialog, messagebox, ttk

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.dirname(os.path.dirname(HERE))
TITLE = "MotorStorm PCific Rift Setup"
try:
    VERSION = open(os.path.join(SRC, "version.txt")).read().strip()
except OSError:
    VERSION = ""
STEAMOS = shutil.which("steamos-add-to-steam") is not None
LICENSE = "https://go.microsoft.com/fwlink/?LinkId=2086102"


def old_cpu():
    """The processor's name when it lacks AVX2, which the game needs, else None. MSPR_CPUINFO: a test's own file."""
    try:
        t = open(os.environ.get("MSPR_CPUINFO", "/proc/cpuinfo")).read()
    except OSError:
        return None
    flags = next((l.split(":", 1)[1].split() for l in t.splitlines() if l.startswith("flags")), None)
    if flags is None or {"avx2", "fma"} <= set(flags):
        return None
    return next((l.split(":", 1)[1].strip() for l in t.splitlines() if l.startswith("model name")), "unknown")


def warn_cpu(cpu):
    messagebox.showwarning(TITLE, f"This PC's processor isn't supported, so the game can't be built here.\n\nYour processor: {cpu}\n"
                                  "The game needs a processor with AVX2.\n\nSetup can still install the files, without building the game.")


class Setup:
    def __init__(self, root, dest):
        self.root, self.proc, self.q, self.errors = root, None, queue.Queue(), []
        root.title(TITLE)
        root.minsize(620, 0)
        f = ttk.Frame(root, padding=16)
        f.pack(fill="both", expand=True)
        f.columnconfigure(1, weight=1)
        self.head = ttk.Label(f, font=("TkDefaultFont", 14, "bold"))
        self.head.grid(row=0, column=0, columnspan=3, sticky="w")
        self.intro = ttk.Label(f, wraplength=580, justify="left")
        self.intro.grid(row=1, column=0, columnspan=3, sticky="w", pady=(4, 12))

        self.dest = tk.StringVar(value=dest)
        self.dest.trace_add("write", lambda *a: self.sync())
        self.disc = tk.StringVar()
        self.eboot = tk.StringVar()
        self.use_rpcs3 = tk.BooleanVar(value=True)
        self.license = tk.BooleanVar(value=False)
        self.build = tk.StringVar(value="now")
        self.clean = tk.BooleanVar(value=True)
        self.steam = tk.BooleanVar(value=STEAMOS)

        r = 2
        ttk.Label(f, text="Install folder").grid(row=r, column=0, sticky="w")
        ttk.Entry(f, textvariable=self.dest).grid(row=r, column=1, sticky="ew", padx=6)
        ttk.Button(f, text="Browse...", command=self.pick_dest).grid(row=r, column=2)
        r += 1
        ttk.Label(f, text="Your disc").grid(row=r, column=0, sticky="w", pady=(6, 0))
        ttk.Entry(f, textvariable=self.disc).grid(row=r, column=1, sticky="ew", padx=6, pady=(6, 0))
        ttk.Button(f, text="Browse...", command=self.pick_disc).grid(row=r, column=2, pady=(6, 0))
        r += 1
        ttk.Label(f, foreground="gray", text="A decrypted .iso, or PS3_DISC.SFB inside a disc folder.\nIf you use a disc folder, keep it: the game plays from it. An .iso can be deleted afterwards.").grid(row=r, column=1, sticky="w", padx=6)
        r += 1
        ttk.Label(f, text="EBOOT").grid(row=r, column=0, sticky="nw", pady=(8, 0))
        eb = ttk.Frame(f)
        eb.grid(row=r, column=1, columnspan=2, sticky="ew", padx=6, pady=(8, 0))
        eb.columnconfigure(0, weight=1)
        ttk.Radiobutton(eb, variable=self.use_rpcs3, value=True, command=self.sync,
                        text="Decrypt it with the official RPCS3 (downloaded, then deleted)").grid(row=0, column=0, columnspan=2, sticky="w")
        ttk.Radiobutton(eb, variable=self.use_rpcs3, value=False, command=self.sync,
                        text="I have my own decrypted EBOOT.elf").grid(row=1, column=0, columnspan=2, sticky="w")
        self.eboot_entry = ttk.Entry(eb, textvariable=self.eboot)
        self.eboot_entry.grid(row=2, column=0, sticky="ew")
        self.eboot_btn = ttk.Button(eb, text="Browse...", command=self.pick_eboot)
        self.eboot_btn.grid(row=2, column=1, padx=(6, 0))
        r += 1
        ttk.Label(f, text="Build").grid(row=r, column=0, sticky="nw", pady=(8, 0))
        bd = ttk.Frame(f)
        bd.grid(row=r, column=1, columnspan=2, sticky="w", padx=6, pady=(8, 0))
        for i, (v, t) in enumerate((("now", "Now (fastest)"), ("background", "In the background (slower, keeps the PC usable)"), ("later", "Later"))):
            ttk.Radiobutton(bd, variable=self.build, value=v, text=t, command=self.sync).grid(row=i, column=0, sticky="w")
        r += 1
        opts = ttk.Frame(f)
        opts.grid(row=r, column=0, columnspan=3, sticky="w", pady=(10, 0))
        self.license_cb = ttk.Checkbutton(opts, variable=self.license, command=self.sync,
                                          text="I accept Microsoft's license for the C runtime and Windows SDK the build downloads")
        self.license_cb.grid(row=0, column=0, sticky="w")
        link = ttk.Label(opts, text=LICENSE, foreground="#3b82f6", cursor="hand2")
        link.grid(row=1, column=0, sticky="w", padx=(24, 0))
        link.bind("<Button-1>", lambda e: subprocess.Popen(["xdg-open", LICENSE], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        self.clean_cb = ttk.Checkbutton(opts, variable=self.clean, text="Delete the build tools afterwards (frees several GB; every update downloads them again)")
        self.clean_cb.grid(row=2, column=0, sticky="w", pady=(4, 0))
        ttk.Checkbutton(opts, variable=self.steam, text="Add to Steam (shows up in Game Mode on Steam Deck)"
                        if STEAMOS else "Add to Steam (needs SteamOS; elsewhere use Steam's \"Add a Non-Steam Game\")",
                        state="normal" if STEAMOS else "disabled").grid(row=3, column=0, sticky="w", pady=(4, 0))
        r += 1
        self.status = ttk.Label(f, text="", wraplength=580, justify="left")
        self.status.grid(row=r, column=0, columnspan=3, sticky="w", pady=(14, 4))
        r += 1
        self.bar = ttk.Progressbar(f, maximum=100)
        self.bar.grid(row=r, column=0, columnspan=3, sticky="ew")
        r += 1
        btns = ttk.Frame(f)
        btns.grid(row=r, column=0, columnspan=3, sticky="e", pady=(14, 0))
        self.cancel_btn = ttk.Button(btns, text="Cancel", command=self.cancel)
        self.cancel_btn.pack(side="right")
        self.go_btn = ttk.Button(btns, text="Install", command=self.start)
        self.go_btn.pack(side="right", padx=6)
        root.protocol("WM_DELETE_WINDOW", self.cancel)
        self.cpu = old_cpu()
        if self.cpu:
            self.build.set("later")
            root.after(200, warn_cpu, self.cpu)
        self.sync()

    def sync(self):
        building = self.build.get() != "later"
        st = "normal" if not self.use_rpcs3.get() else "disabled"
        self.eboot_entry.configure(state=st)
        self.eboot_btn.configure(state=st)
        self.license_cb.configure(state="normal" if building else "disabled")
        self.clean_cb.configure(state="normal" if building else "disabled")
        upd = self.update_mode()
        self.head.configure(text=f"MotorStorm PCific Rift: update from {upd} to {VERSION} beta" if upd else f"MotorStorm PCific Rift {VERSION} beta")
        self.intro.configure(text=(
            "Found an install in this folder. Saves, settings and mods are kept, and the game is rebuilt from the disc "
            "used last time (no disc needed). The rebuild takes about 20-60 minutes and needs the build tools; "
            "they are downloaded again if they were deleted." if upd else
            "This installs the port and builds the game from YOUR disc (BCES00129, Europe). "
            "No game files come with it. The build takes about 20-60 minutes and downloads several GB of build tools."
        ) + ("\n\nThe PC is kept awake while Setup runs." if os.environ.get("RECOMP_AWAKE") == "1" else
             "\n\nSetup cannot stop this PC from sleeping: turn automatic sleep off until it is done."))
        self.go_btn.configure(text="Update" if upd else "Install")
        ok = (not building) or self.license.get() or (upd and os.path.isdir(os.path.join(self.dest_path(), "tools", "xwin", "sdk")))
        self.go_btn.configure(state="normal" if ok and self.proc is None else "disabled")

    def dest_path(self):
        return os.path.expanduser(self.dest.get().strip())

    def update_mode(self):
        """The old version when the folder holds an install, else None."""
        d = self.dest_path()
        if not (os.path.isfile(os.path.join(d, "build", "MotorStormPR.exe")) or os.path.isfile(os.path.join(d, "installer", "linux", "install.sh"))):
            return None
        try:
            return open(os.path.join(d, "version.txt")).read().strip() or "an older version"
        except OSError:
            return "an older version"

    def old_disc(self):
        d = self.dest_path()
        if os.path.isdir(os.path.join(d, "game", "disc", "PS3_GAME", "USRDIR")) or os.path.isfile(os.path.join(d, "disc.txt")):
            return True
        try:
            return os.path.isdir(os.path.join(open(os.path.join(d, "game", "disc_tree.txt")).readline().strip(), "PS3_GAME", "USRDIR"))
        except OSError:
            return False

    def pick_dest(self):
        d = filedialog.askdirectory(title="Install folder", initialdir=os.path.dirname(self.dest.get()) or os.path.expanduser("~"))
        if d:
            self.dest.set(d)

    def pick_disc(self):
        p = filedialog.askopenfilename(title="Your MotorStorm disc (.iso or PS3_DISC.SFB)", initialdir=os.path.expanduser("~"),
                                       filetypes=[("Disc image or folder", ("*.iso", "*.ISO", "PS3_DISC.SFB")), ("All files", "*")])
        if p:
            self.disc.set(p)

    def pick_eboot(self):
        p = filedialog.askopenfilename(title="Your decrypted EBOOT.elf", initialdir=os.path.expanduser("~"),
                                       filetypes=[("ELF", ("*.elf", "*.ELF")), ("All files", "*")])
        if p:
            self.eboot.set(p)

    def start(self):
        building = self.build.get() != "later"
        if building and self.cpu:
            return warn_cpu(self.cpu)
        args = ["bash", os.path.join(HERE, "install.sh"), "--machine", "--dest", os.path.expanduser(self.dest.get().strip())]
        if building:
            disc = os.path.expanduser(self.disc.get().strip())
            if disc and not os.path.exists(disc):
                return messagebox.showerror(TITLE, f"Not found: {disc}")
            if not disc and not (self.update_mode() and self.old_disc()):
                return messagebox.showerror(TITLE, "Pick your MotorStorm disc first (a decrypted .iso, or PS3_DISC.SFB in a disc folder).")
            if disc:
                args += ["--disc", disc]
            args += ["--accept-xwin", "--clean-tools" if self.clean.get() else "--keep-tools"]
            if not self.use_rpcs3.get():
                eb = os.path.expanduser(self.eboot.get().strip())
                if not os.path.isfile(eb):
                    return messagebox.showerror(TITLE, "Pick your decrypted EBOOT.elf, or choose RPCS3.")
                args += ["--eboot", eb]
            if self.build.get() == "background":
                args.append("--background")
        else:
            args.append("--no-build")
        args.append("--steam" if self.steam.get() else "--no-steam")
        self.go_btn.configure(state="disabled")
        self.status.configure(text="Starting...")
        # Own session, so Cancel can stop the whole build (cmake, ninja, clang...).
        self.proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1, start_new_session=True)
        threading.Thread(target=self.reader, daemon=True).start()
        self.root.after(100, self.poll)
        self.sync()

    def reader(self):
        for line in self.proc.stdout:
            self.q.put(line.rstrip("\n"))
        self.q.put(None)

    def poll(self):
        try:
            while True:
                line = self.q.get_nowait()
                if line is None:
                    return self.finished()
                kind, _, rest = line.partition(" ")
                rest = rest.replace("\\n", "\n")
                if kind == "STEP":
                    self.status.configure(text=rest + "  (20-60 minutes in all)")
                elif kind == "PROGRESS":
                    try:
                        self.bar["value"] = float(rest)
                    except ValueError:
                        pass
                elif kind == "INFO":
                    messagebox.showinfo(TITLE, rest)
                elif kind == "ERROR":
                    self.errors.append(rest)
        except queue.Empty:
            pass
        self.root.after(100, self.poll)

    def finished(self):
        rc = self.proc.wait()
        if rc == 0:
            self.bar["value"] = 100
            self.status.configure(text="Done.")
            self.root.destroy()
            return
        self.proc = None
        msg = self.errors[-1] if self.errors else "Setup stopped with an error."
        log = os.path.join(os.path.expanduser(self.dest.get().strip()), "installer", "work", "setup.log")
        self.status.configure(text="Setup failed.")
        messagebox.showerror(TITLE, f"{msg}\n\nLog: {log}")
        self.sync()

    def cancel(self):
        if self.proc and self.proc.poll() is None:
            if not messagebox.askyesno(TITLE, "Stop Setup? You can run it again later to finish."):
                return
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
            except OSError:
                pass
        self.root.destroy()


def main():
    dest = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/Games/MotorStorm-PR")
    root = tk.Tk()
    try:
        ttk.Style().theme_use("clam")
    except tk.TclError:
        pass
    Setup(root, dest)
    root.mainloop()


if __name__ == "__main__":
    main()
