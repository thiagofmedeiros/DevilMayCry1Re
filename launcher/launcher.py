"""DMC1 Recomp launcher: aspect ratio, resolution (up to 4K), SeedVR2 movie upscaling, cheats."""
import configparser, pathlib, subprocess, sys, threading, tkinter as tk
from tkinter import ttk, filedialog, messagebox

ROOT = pathlib.Path(__file__).resolve().parent.parent
INI = ROOT / "dmc1_settings.ini"
GAME_EXE = ROOT / "build" / "Release" / "dmc1_recomp.exe"
RESOLUTIONS = {"4:3": ["640x480", "1024x768", "1440x1080", "1920x1440", "2880x2160"],
               "16:9": ["1280x720", "1920x1080", "2560x1440", "3200x1800", "3840x2160"]}


class Launcher(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title("Devil May Cry - Recomp Launcher"); self.resizable(False, False)
        cfg = configparser.ConfigParser(); cfg.read(INI)
        s = cfg["settings"] if "settings" in cfg else {}
        self.aspect = tk.StringVar(value=s.get("aspect", "16:9"))
        self.res = tk.StringVar(value=f'{s.get("width", "3840")}x{s.get("height", "2160")}')
        self.fullscreen = tk.BooleanVar(value=s.get("fullscreen", "1") == "1")
        self.gpu_sharpen = tk.BooleanVar(value=s.get("gpu_sharpen", "1") == "1")
        self.inf_hp = tk.BooleanVar(value=s.get("infinite_health", "0") == "1")
        self.movies = tk.BooleanVar(value=s.get("upscaled_movies", "0") == "1")
        self.seedvr2 = tk.StringVar(value=s.get("seedvr2_path", str(ROOT / "third_party" / "SeedVR2")))
        self.vheight = tk.StringVar(value=s.get("movie_height", "2160"))
        self.vmodel = tk.StringVar(value=s.get("seedvr2_model", "3b"))

        f = ttk.Frame(self, padding=12); f.grid()
        g = ttk.LabelFrame(f, text="Display", padding=8); g.grid(sticky="ew")
        ttk.Label(g, text="Aspect").grid(row=0, column=0, sticky="w")
        for i, a in enumerate(("4:3", "16:9")):
            ttk.Radiobutton(g, text=a, value=a, variable=self.aspect, command=self._aspect).grid(row=0, column=1 + i)
        ttk.Label(g, text="Resolution").grid(row=1, column=0, sticky="w")
        self.rbox = ttk.Combobox(g, textvariable=self.res, width=12); self.rbox.grid(row=1, column=1, columnspan=2)
        ttk.Checkbutton(g, text="Fullscreen", variable=self.fullscreen).grid(row=2, column=1, columnspan=2, sticky="w")
        ttk.Checkbutton(g, text="GPU upscale + sharpen shader", variable=self.gpu_sharpen).grid(row=3, column=1, columnspan=2, sticky="w")
        self._aspect(keep=True)

        m = ttk.LabelFrame(f, text="Movies (SeedVR2 AI upscale)", padding=8); m.grid(sticky="ew", pady=6)
        ttk.Checkbutton(m, text="Play upscaled movies", variable=self.movies).grid(row=0, column=0, columnspan=3, sticky="w")
        ttk.Label(m, text="SeedVR2 folder").grid(row=1, column=0, sticky="w")
        ttk.Entry(m, textvariable=self.seedvr2, width=30).grid(row=1, column=1)
        ttk.Button(m, text="...", width=3, command=lambda: self.seedvr2.set(filedialog.askdirectory())).grid(row=1, column=2)
        ttk.Label(m, text="Target height").grid(row=2, column=0, sticky="w")
        ttk.Combobox(m, textvariable=self.vheight, values=["1080", "1440", "2160"], width=8).grid(row=2, column=1, sticky="w")
        ttk.Label(m, text="Model").grid(row=3, column=0, sticky="w")
        ttk.Combobox(m, textvariable=self.vmodel, values=["3b", "7b"], width=8).grid(row=3, column=1, sticky="w")
        self.upbtn = ttk.Button(m, text="Upscale movies now", command=self._upscale); self.upbtn.grid(row=4, column=0, columnspan=3, pady=4)

        c = ttk.LabelFrame(f, text="Cheats", padding=8); c.grid(sticky="ew")
        ttk.Checkbutton(c, text="Infinite health", variable=self.inf_hp).grid(sticky="w")

        b = ttk.Frame(f); b.grid(pady=8)
        ttk.Button(b, text="Save", command=self._save).grid(row=0, column=0, padx=4)
        ttk.Button(b, text="Play", command=self._play).grid(row=0, column=1, padx=4)
        self.status = ttk.Label(f, text=""); self.status.grid()

    def _aspect(self, keep=False):
        opts = RESOLUTIONS[self.aspect.get()]; self.rbox["values"] = opts
        if not keep or self.res.get() not in opts: self.res.set(opts[-1])  # default: highest (4K class)

    def _save(self):
        w, h = self.res.get().lower().split("x")
        if int(w) > 3840 or int(h) > 2160:
            messagebox.showerror("Resolution", "Maximum is 3840x2160 (4K)."); return False
        cfg = configparser.ConfigParser()
        cfg["settings"] = {"aspect": self.aspect.get(), "width": w, "height": h,
                           "fullscreen": int(self.fullscreen.get()), "gpu_sharpen": int(self.gpu_sharpen.get()), "infinite_health": int(self.inf_hp.get()),
                           "upscaled_movies": int(self.movies.get()), "seedvr2_path": self.seedvr2.get(),
                           "movie_height": self.vheight.get(), "seedvr2_model": self.vmodel.get()}
        with open(INI, "w") as fh: cfg.write(fh)
        on, off = ROOT / "shaders" / "present.fs", ROOT / "shaders" / "present.fs.off"
        if self.gpu_sharpen.get() and off.exists() and not on.exists(): off.rename(on)
        if not self.gpu_sharpen.get() and on.exists(): on.replace(off)
        self.status["text"] = "Settings saved."; return True

    def _upscale(self):
        if not self.seedvr2.get():
            messagebox.showerror("SeedVR2", "Select the SeedVR2 folder first."); return
        self.upbtn["state"] = "disabled"; self.status["text"] = "Upscaling movies (this takes hours)..."
        cmd = [sys.executable, str(ROOT / "tools" / "upscale_videos.py"), "--movies", str(ROOT / "extracted/DATA/MOVIE"),
               "--out", str(ROOT / "mods/movies"), "--seedvr2", self.seedvr2.get(),
               "--height", self.vheight.get(), "--model", self.vmodel.get()]
        def work():
            r = subprocess.run(cmd)
            self.after(0, lambda: (self.upbtn.configure(state="normal"),
                                   self.status.configure(text="Upscale done." if r.returncode == 0 else "Upscale failed - see console.")))
        threading.Thread(target=work, daemon=True).start()

    def _play(self):
        if not self._save(): return
        if not GAME_EXE.exists():
            messagebox.showerror("Not built", f"{GAME_EXE} not found. Build the recompilation first (see README)."); return
        subprocess.Popen([str(GAME_EXE), str(ROOT / "extracted")], cwd=ROOT)


if __name__ == "__main__":
    Launcher().mainloop()
