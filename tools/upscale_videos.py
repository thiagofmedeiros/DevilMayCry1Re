"""Enlarge DMC1's movies (DATA/MOVIE/*.PSS, MPEG-2 512x448 @30fps) with SeedVR2.

SeedVR2 restores each movie at about its own size (it draws the lost detail there) and the result is enlarged plainly to
4K, as in FearEffectRe: made directly in 4K, only a few frames at a time would fit a 24 GB card, and the picture flickers.

Each movie is done in parts of --chunk frames, a lossless clip each. A part begins with the last frames of the one
before, and the two are blended there, so nothing jumps where they meet. Finished parts are kept, so the job can be
stopped and resumed. They are joined into mods/movies/<NAME>.mp4 (H.264, x264 slow, CRF 18), which the game decodes on
the GPU and shows in place of the disc movie.

    python upscale_videos.py --movies game/DATA/MOVIE --out mods/movies [--height 2160]

SeedVR2 comes from ai/seedvr2 (installed by ai/setup_seedvr2.ps1), or --seedvr2 <dir>
holding repo/ and models/SEEDVR2/, else the third_party/SeedVR2 checkout.
"""
import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # the portable Python does not look there by itself
import memory_guard  # noqa: E402

ROOT = pathlib.Path(__file__).resolve().parent.parent
ENV = dict(os.environ, PYTHONIOENCODING="utf-8", PYTHONUTF8="1")


def run(cmd, **kw):
    cmd = list(map(str, cmd))
    print(">", " ".join(cmd), flush=True)
    return subprocess.run(cmd, env=ENV, **kw).returncode


def probe(path):
    out = subprocess.run(["ffprobe", "-v", "error", "-select_streams", "v:0", "-count_packets",
                          "-show_entries", "stream=nb_read_packets,r_frame_rate", "-of", "json", str(path)],
                         capture_output=True, text=True, check=True).stdout
    s = json.loads(out)["streams"][0]
    return int(s["nb_read_packets"]), s["r_frame_rate"]


def find_seedvr2(arg):
    """Returns (python, repo dir, model dir)."""
    base = pathlib.Path(arg) if arg else ROOT / "ai" / "seedvr2"
    for py in (base / "python" / "python.exe", base / "venv" / "Scripts" / "python.exe"):
        if py.exists() and (base / "repo" / "inference_cli.py").exists():
            return py, base / "repo", base / "models" / "SEEDVR2"
    checkout = ROOT / "third_party" / "SeedVR2"
    if (checkout / "inference_cli.py").exists():
        return pathlib.Path(sys.executable), checkout, checkout / "models" / "SEEDVR2"
    sys.exit("SeedVR2 not found: run ai/setup_seedvr2.ps1 -Dir ai/seedvr2 (or use the launcher)")


MODELS = ("seedvr2_ema_7b_sharp-Q4_K_M.gguf", "seedvr2_ema_7b-Q4_K_M.gguf", "seedvr2_ema_3b-Q8_0.gguf",
          "seedvr2_ema_3b_fp16.safetensors")  # best first; the first one installed is used
GROUPS = [21, 13, 9]  # frames the model sees together: the more, the steadier. The first size that fits is kept.
BLEND = 4  # frames two parts have in common


def upscale_chunk(clip, out_dir, size, py, repo, models, model):
    log = out_dir.parent / (out_dir.name + ".log")
    while GROUPS:
        shutil.rmtree(out_dir, ignore_errors=True)
        cmd = [py, ROOT / "tools" / "seedvr2_run.py", repo, clip, "--output", out_dir, "--output_format", "png",
               "--model_dir", models, "--dit_model", model, "--resolution", size,
               "--batch_size", GROUPS[0], "--uniform_batch_size", "--temporal_overlap", 4 if GROUPS[0] > 9 else 2,
               "--color_correction", "lab", "--vae_encode_tiled", "--vae_decode_tiled", "--vae_encode_tile_size", 512,
               "--vae_decode_tile_size", 384, "--vae_offload_device", "cpu", "--tensor_offload_device", "cpu"]
        print(f"  SeedVR2 ({model}, {GROUPS[0]} frames together)", flush=True)
        # what the card's memory may take of the PC's budget; the program itself and the pictures need about 4.7 GB
        card = min(8.5, max(5.0, memory_guard.room(10) - 4.7))
        with open(log, "w", encoding="utf-8") as f:
            code = memory_guard.run(list(map(str, cmd)), need=10, cwd=repo, stdout=f, stderr=subprocess.STDOUT,
                                    env=dict(ENV, SEEDVR2_CARD_GB=f"{card:.1f}",
                                             OPENBLAS_NUM_THREADS="1", PYTHONDONTWRITEBYTECODE="1"))
        if code is None:
            print("  Not enough free memory on the PC. Close some programs and start again; it continues here.", flush=True)
            return False
        text = log.read_text(encoding="utf-8", errors="replace")
        print(f"  up to {card:.1f} GB on the card; the PC had {memory_guard.lowest:.1f} GB left at the worst moment", flush=True)
        if code == 0 and "Error during processing" not in text and any(out_dir.rglob("*.png")):
            return True
        if len(GROUPS) == 1 or not (code == 99 or "memory" in text.lower()):
            print(f"  SeedVR2 failed, see {log}", flush=True)
            return False
        shutil.copyfile(log, log.with_suffix(f".{GROUPS[0]}.log"))
        print(f"  {GROUPS.pop(0)} frames together do not fit in memory", flush=True)
    return False


# PS2 movie name -> HD Collection (Steam) file stem, for names that differ beyond letter case.
HD_ALIASES = {"DEMO1U": "demo1", "S0502U": "s0502", "S0502US": "S0502S", "S1402B2U": "s1402b2j"}


# Measured against the disc's movies: the HD Collection has the whole picture of every one of them, without the black
# lines above and below, and 6.7 % too wide. Per kind: where the picture is in its 1280x720, and which of the disc's
# 448 lines those are.
HD_SHAPES = {"DEMO0": (1030, 125, 0, 448), "S1402B2U": (1030, 125, 0, 448), "S15_2": (1030, 125, 0, 448),
             "S15_2S": (1030, 125, 0, 448), "TITLE": (1030, 125, 0, 448), "S01_1": (1168, 56, 26, 420)}
HD_USUAL = 1250, 15, 40, 408


def steam_hd():
    """The movie folder of the HD Collection, if Steam has it on this PC."""
    try:
        import winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as key:
            steam = pathlib.Path(winreg.QueryValueEx(key, "SteamPath")[0])
        text = (steam / "steamapps" / "libraryfolders.vdf").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    for lib in re.findall(r'"path"\s+"([^"]+)"', text):
        folder = pathlib.Path(lib.replace("\\\\", "\\"), "steamapps/common/Devil May Cry HD Collection/data/dmc1/Video")
        if folder.is_dir():
            return folder
    return None


def find_hd(pss, hd_dir):
    """The HD Collection's 1280x720 WebM of this movie, or None."""
    if not hd_dir:
        return None
    want = HD_ALIASES.get(pss.stem.upper(), pss.stem).lower()
    for f in pathlib.Path(hd_dir).glob("*.webm"):
        if f.stem.lower() == want:
            return f
    return None


def upscale_movie(pss, out, work, height, size, chunk, py, repo, models, model, hd_dir=None):
    dst = out / (pss.stem + ".mp4")
    if dst.exists():
        print("done already:", dst.name); return True
    hd = find_hd(pss, hd_dir)
    src = hd or pss
    # PS2: 512x448 with 8:7 pixels -> square-pixel 4:3 (600x448).
    if hd:
        wide, left, first, last = HD_SHAPES.get(pss.stem.upper(), HD_USUAL)
        shape = f"crop={wide}:720:{left}:0,setsar=1"
    else:
        first, last, shape = 0, 448, "bwdif=mode=send_frame,scale=600:448:flags=lanczos,setsar=1"
    # The finished movie is the disc's whole 4:3 frame again, in its proportions: the game leaves the black lines out.
    even = lambda v: round(v / 2) * 2
    width, whole, above = even(height * 600 / (last - first)), even(height * 448 / (last - first)), even(height * first / (last - first))
    finish = f"scale={width}:{height}:flags=lanczos:out_color_matrix=bt709:out_range=tv,pad={width}:{max(whole, height + above)}:0:{above}"
    print(f"{pss.stem}: source {src.name}", flush=True)
    frames, rate = probe(src)
    mdir = work / pss.stem
    mdir.mkdir(parents=True, exist_ok=True)
    segments = []
    starts = range(0, max(1, frames - BLEND), chunk - BLEND)
    for i, start in enumerate(starts):
        seg = mdir / f"{i:04d}.mp4"
        segments.append(seg)
        if seg.exists():
            continue
        last_part = i + 1 == len(starts)
        n = frames - start if last_part else chunk
        print(f"{pss.stem}: part {i + 1}/{len(starts)} (frames {start}-{start + n - 1})", flush=True)
        clip = mdir / f"{i:04d}.avi"  # .mkv and .mov lose the last frame
        # exact time stamps: the HD movies' own count in 1/1000 s, and rounding those made ffmpeg drop frames
        run(["ffmpeg", "-y", "-v", "error", "-i", src, "-vf",
             f"select='between(n\\,{start}\\,{start + n - 1})',settb=1/({rate}),setpts=N,{shape}",
             "-fps_mode", "passthrough", "-frames:v", n, "-c:v", "ffv1", "-an", clip])
        res = mdir / f"{i:04d}_png"
        if not upscale_chunk(clip, res, size, py, repo, models, model):
            return False
        pngs = sorted(res.rglob("*.png"))
        if len(pngs) != n:
            print(f"  expected {n} pictures, got {len(pngs)}"); return False
        if i:  # its first frames and the end of the part before are the same ones: change over gradually
            before = mdir / f"{i - 1:04d}_end"
            for k in range(BLEND):
                if run(["ffmpeg", "-y", "-v", "error", "-i", before / f"{k}.png", "-i", pngs[k], "-filter_complex",
                        f"blend=all_expr=A+(B-A)*{k + 1}/{BLEND + 1}", "-update", 1, mdir / "blend.png"]):
                    return False
                os.replace(mdir / "blend.png", pngs[k])
        if not last_part:
            end = mdir / f"{i:04d}_end"
            end.mkdir(exist_ok=True)
            for k, p in enumerate(pngs[-BLEND:]):
                shutil.copyfile(p, end / f"{k}.png")
            pngs = pngs[:-BLEND]
        lst = mdir / f"{i:04d}.txt"
        lst.write_text("".join(f"file '{p.as_posix()}'\n" for p in pngs))
        # Same encode as FearEffectRe's HD cache: H.264 (x264 slow, CRF 18), no B-frames,
        # a keyframe every 30 frames, BT.709 limited range. Even dimensions for 4:2:0.
        part = mdir / f"{i:04d}.part.mp4"
        if run(["ffmpeg", "-y", "-v", "error", "-r", rate, "-f", "concat", "-safe", "0", "-i", lst,
                "-vf", finish,
                "-pix_fmt", "yuv420p", "-c:v", "libx264", "-preset", "slow", "-crf", 18, "-bf", 0, "-g", 30,
                "-x264-params", "keyint=30:min-keyint=30:scenecut=0",
                "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-color_range", "tv",
                part]):
            return False
        part.rename(seg)
        shutil.rmtree(res, ignore_errors=True)
        if i:
            shutil.rmtree(mdir / f"{i - 1:04d}_end", ignore_errors=True)
        clip.unlink(missing_ok=True)
    lst = mdir / "segments.txt"
    lst.write_text("".join(f"file '{s.as_posix()}'\n" for s in segments))
    if run(["ffmpeg", "-y", "-v", "error", "-f", "concat", "-safe", "0", "-i", lst, "-c", "copy",
            "-movflags", "+faststart", dst]):
        return False
    shutil.rmtree(mdir, ignore_errors=True)
    print("finished:", dst, flush=True)
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--movies", default=str(ROOT / "game" / "DATA" / "MOVIE"))
    ap.add_argument("--out", default=str(ROOT / "mods" / "movies"))
    ap.add_argument("--seedvr2", default=None, help="folder with repo/ and models/ (default ai/seedvr2)")
    ap.add_argument("--height", type=int, default=2160, help="output height (short side)")
    ap.add_argument("--size", type=int, default=720, help="height at which SeedVR2 works")
    ap.add_argument("--chunk", type=int, default=55, help="frames per resumable part (17n+4 fills the groups of 21); more need more memory")
    ap.add_argument("--model", default=None, help="model file in models/SEEDVR2 (default: the best one installed)")
    ap.add_argument("--hd-source", default=None,
                    help="the HD Collection's data/dmc1/Video folder (720p, sharper); found through Steam by itself. "
                         "'none': the disc's movies")
    ap.add_argument("--only", nargs="*", help="movie names to do (default: all)")
    a = ap.parse_args()
    for tool in ("ffmpeg", "ffprobe"):
        if not shutil.which(tool):
            sys.exit(f"{tool} not found on PATH")
    py, repo, models = find_seedvr2(a.seedvr2)
    model = a.model or next((m for m in MODELS if (models / m).exists()), None)
    if not model:
        sys.exit(f"no SeedVR2 model in {models}: run ai/setup_seedvr2.ps1")
    out = pathlib.Path(a.out).resolve(); out.mkdir(parents=True, exist_ok=True)
    work = out / "_work"
    hd_dir = None if a.hd_source == "none" else a.hd_source or steam_hd()
    print("HD Collection movies:", hd_dir or "not used", flush=True)
    movies = sorted(pathlib.Path(a.movies).resolve().glob("*.PSS"))
    if a.only:
        movies = [m for m in movies if m.stem.upper() in {o.upper() for o in a.only}]
    failed = [m.name for m in movies if not upscale_movie(m, out, work, a.height, a.size, a.chunk, py, repo, models, model, hd_dir)]
    print("all movies done" if not failed else f"failed: {', '.join(failed)} (run again to resume)")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
