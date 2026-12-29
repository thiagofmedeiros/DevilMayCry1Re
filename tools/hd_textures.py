"""Makes the textures that Capcom repainted for the HD Collection, from the player's own copy of it (Steam).

Most of its textures are the PS2's, enlarged and sharpened by a program: for those tools/make_textures.py does better.
hd_textures.txt lists the others: the name of the texture in the game's store, its file, which picture in the HD
Collection's file, and that file's name when its better copy is in another one. They get the PS2's colours and transparency, and the same network as all the others.

  python tools/hd_textures.py [game folder] [textures folder] [output folder]

Run make_textures.py first. The game uses the output folder (textures_hd) when "HD Collection textures" is ticked.
"""
import io
import re
import struct
import sys
import time
import zipfile
from collections import defaultdict
from pathlib import Path

import numpy as np
import torch
import torch.nn.functional as F
from PIL import Image
from spandrel import ModelLoader

import game_textures
import make_textures as M

ROOT = Path(__file__).resolve().parent.parent
PIECE, EDGE = 128, 16  # the network sees pieces of this size with so much around them: larger ones need too much memory


def archive():
    """The HD Collection's file with the first game's data, if Steam has it on this PC."""
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as key:
            steam = Path(winreg.QueryValueEx(key, "SteamPath")[0])
        text = (steam / "steamapps/libraryfolders.vdf").read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    for library in re.findall(r'"path"\s+"([^"]+)"', text):
        file = Path(library.replace("\\\\", "\\"), "steamapps/common/Devil May Cry HD Collection/data/dmc1/dmc1-0.nbz")
        if file.is_file():
            return file
    return None


def picture(data, number):
    """The so-manyth picture (DDS) in a file, as height x width x 4."""
    at = -4
    for _ in range(number + 1):
        at = data.find(b"DDS ", at + 4)
        if at < 0:
            return None
    height, width = struct.unpack_from("<II", data, at + 12)
    if not (8 <= width <= 2048 and 8 <= height <= 2048):
        return None
    return np.array(Image.open(io.BytesIO(data[at:at + width * height * 8 + 4096])).convert("RGBA"))


def same(old, new):
    """Whether they show the same thing: another edition of the HD Collection may have another order."""
    def small(a):
        a = np.asarray(Image.fromarray(a).convert("RGB").resize((24, 24), Image.BOX), np.float32)
        a = a - a.mean((0, 1))
        return a.ravel() / max(np.linalg.norm(a), 1)
    return small(old) @ small(new) > 0.5


class Pieces:
    def __init__(self, network):
        self.network = network

    def __call__(self, x):
        height, width = x.shape[2:]
        out = torch.zeros(*x.shape[:2], height * 4, width * 4, device=x.device)
        for top in range(0, height, PIECE):
            for left in range(0, width, PIECE):
                y, x0 = max(0, top - EDGE), max(0, left - EDGE)
                bottom, right = min(height, top + PIECE), min(width, left + PIECE)
                part = self.network(x[..., y:bottom + EDGE, x0:right + EDGE]).float()
                out[..., top * 4:bottom * 4, left * 4:right * 4] = \
                    part[..., (top - y) * 4:(bottom - y) * 4, (left - x0) * 4:(right - x0) * 4]
        return out


@torch.no_grad()
def make(model, pixels, new, clear):
    """The new picture at 4 times the size of the original."""
    height, width = pixels.shape

    def tensor(a):
        return torch.from_numpy(a[..., :3].copy()).cuda().permute(2, 0, 1)[None].float() / 255
    old, x = tensor(pixels.view(np.uint8).reshape(height, width, 4)), tensor(new)
    M.REPEATS = M.repeats(pixels)
    x = M.smooth(x, 0.03, 1)  # the blocks of its compression
    # the colours of the original, over areas; the fine drawing stays the new one's
    difference = F.avg_pool2d(M.around(old - F.avg_pool2d(x, 2), 4), 9, 1)
    x = (x + F.interpolate(difference, scale_factor=2, mode="bilinear")).clamp(0, 1)
    y = F.avg_pool2d(M.sharpen(model, x, 0.15), 2)[0].permute(1, 2, 0)
    return np.dstack([(y * 255).round().to(torch.uint8).cpu().numpy(), clear])


def main():
    folders = [Path(a) for a in sys.argv[1:4]]
    defaults = [ROOT / "build/Release" / n for n in ("game", "textures", "textures_hd")]
    game, textures, out = folders + defaults[len(folders):]
    hd = archive()
    if not hd:
        sys.exit("The Devil May Cry HD Collection was not found in Steam.")
    todo = defaultdict(dict)
    for line in (Path(__file__).parent / "hd_textures.txt").read_text().splitlines():
        if line and line[0] != "#":
            name, file, number, source = (line.split() + [line.split()[1]])[:4]
            if not (out / (name + ".htx")).exists():
                todo[file][name + ".htx"] = int(number), source
    count = sum(map(len, todo.values()))
    print(f"{count} textures to make from {hd.name}", flush=True)
    if not count:
        return
    out.mkdir(parents=True, exist_ok=True)
    network = ModelLoader().load_from_file(next((ROOT / "tools/models").glob("*HAT-L*.safetensors"))).cuda().eval()
    model = Pieces(network)
    done, start = 0, time.time()
    with zipfile.ZipFile(hd) as pack:
        inside = {n.lower().rsplit("/", 1)[-1]: n for n in pack.namelist()}
        for path in sorted(game.rglob("*")):
            names = todo.pop(path.name.lower(), None) if path.is_file() else None
            if not names:
                continue
            data = path.read_bytes()
            new = {source: pack.read(inside[source]) for _, source in names.values() if source in inside}
            for at in game_textures.packs(data):
                for _, _, pixels in game_textures.pack(data, at):
                    pixels = np.ascontiguousarray(pixels.astype(np.uint32))
                    name = M.name(pixels)
                    if name not in names:
                        continue
                    height, width = pixels.shape
                    number, source = names.pop(name)
                    better, usual = picture(new.get(source, b""), number), textures / name
                    if better is None or better.shape[:2] != (height * 2, width * 2) or not usual.exists() or \
                            not same(pixels.view(np.uint8).reshape(height, width, 4), better):
                        print(f"left out: {name} in {path.name}", flush=True)
                        continue
                    clear = M.load(usual, height, width)[..., 3]
                    M.save(out / name, pixels, make(model, pixels, better, clear))
                    done += 1
                    if done % 10 == 0:
                        print(f"{done}/{count}  {time.time() - start:.0f} s", flush=True)
    print(f"{done} made in {time.time() - start:.0f} s")


if __name__ == "__main__":
    main()
