"""Makes every texture of the game at 4 times its resolution with a big network (HAT-L), ahead of time.
Icons of the menus come from the large paintings on the disc instead (paintings.py).

The game takes them from its "textures" folder. What is not there it makes itself with a small network, and it leaves
the original in "textures/wanted", so running this again after playing makes those too.

  pip install torch spandrel safetensors scipy
  python tools/make_textures.py [game folder] [textures folder] [network]

The network: 4xNomos8kHAT-L_otf.safetensors (github.com/Phhofm/models), in tools/models.
The launcher runs this too, with a Python of its own: ai/build_textures.ps1.
"""
import ctypes
import os
import struct
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np
import torch
import torch.nn.functional as F
from spandrel import ModelLoader

sys.path.insert(0, str(Path(__file__).resolve().parent))  # a portable Python does not look here by itself
import digits
import game_textures
import paintings

ROOT = Path(__file__).resolve().parent.parent
MAGIC = 0x34585448  # as in gs_texture_store.cpp, like the names and the way the files are packed
MASK = (1 << 64) - 1
XPRESS_HUFF = 4
BORDER = 16
REPEATS = True, True  # the textures being made: across, down


# --- the files of the game's texture store

def mix(data, h):
    for v in np.frombuffer(data, np.uint64, len(data) // 8).tolist():
        h = (h ^ v) * 0x9E3779B97F4A7C15 & MASK
        h ^= h >> 32
    for v in data[len(data) // 8 * 8:]:
        h = (h ^ v) * 0x100000001B3 & MASK
    return h ^ h >> 29


def name(pixels):
    height, width = pixels.shape
    data = pixels.tobytes()
    a = mix(data, (MAGIC ^ MAGIC >> 29) ^ (width << 32 | height))
    return f"{a:016x}{mix(data, ~a & MASK):016x}.htx"


cabinet = ctypes.WinDLL("cabinet")
for f in (cabinet.Compress, cabinet.Decompress):
    f.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t,
                  ctypes.POINTER(ctypes.c_size_t)]


def codec(create, run, close, data, room):
    handle, size, out = ctypes.c_void_p(), ctypes.c_size_t(), ctypes.create_string_buffer(room)
    if not create(XPRESS_HUFF, None, ctypes.byref(handle)):
        raise OSError("no compression here")
    good = run(handle, data, len(data), out, room, ctypes.byref(size))
    close(handle)
    if not good:
        raise OSError("compression failed")
    return out.raw[:size.value]


def save(path, original, sharp):
    data = np.diff(sharp.reshape(-1, 4), axis=0, prepend=np.zeros((1, 4), np.uint8)).tobytes()
    packed = codec(cabinet.CreateCompressor, cabinet.Compress, cabinet.CloseCompressor, data, len(data) * 5 // 4 + 4096)
    part = path.with_suffix(".part")
    part.write_bytes(struct.pack("<4I", MAGIC, original.shape[1], original.shape[0], len(data) // 4) + packed)
    os.replace(part, path)


def wanted(folder):
    for path in sorted(folder.glob("*.htx")):
        data = path.read_bytes()
        magic, width, height, count = struct.unpack_from("<4I", data)
        if magic == MAGIC and count == width * height:
            raw = codec(cabinet.CreateDecompressor, cabinet.Decompress, cabinet.CloseDecompressor, data[16:], count * 4)
            steps = np.frombuffer(raw, np.uint8).reshape(-1, 4)
            yield np.add.accumulate(steps, axis=0, dtype=np.uint8).copy().view(np.uint32).reshape(height, width)


def load(path, height, width):
    data = path.read_bytes()
    count = struct.unpack_from("<4I", data)[3]
    raw = codec(cabinet.CreateDecompressor, cabinet.Decompress, cabinet.CloseDecompressor, data[16:], count * 4)
    return np.add.accumulate(np.frombuffer(raw, np.uint8).reshape(-1, 4), axis=0, dtype=np.uint8).reshape(height * 4, width * 4, 4)


# --- the pictures: batch x 3 x height x width, 0..1

def repeats(pixels):
    """Whether the last column goes on in the first one, and the last row in the first row. Pictures cut out of a larger
    texture, and those whose edges do not fit, must not get a line of the other side along an edge."""
    if any(n & n - 1 for n in pixels.shape):
        return False, False
    p = pixels.view(np.uint8).reshape(*pixels.shape, 4).astype(np.float32)
    p[..., :3] *= p[..., 3:] > 0  # colours nobody sees
    result = []
    for q in (p, p.swapaxes(0, 1)):  # across, down
        inside = np.abs(np.diff(q, axis=1)).mean((0, 2))
        seam = np.abs(q[:, 0] - q[:, -1]).mean()
        result.append(bool(seam <= max(2 * inside.mean(), 1.5 * inside[[0, 1, -2, -1]].max(), 1)))
    return tuple(result)


def around(x, n):
    """With n more pixels on each side: the other side where the texture repeats, the edge itself where it does not."""
    def places(size, repeat):
        at = torch.arange(-n, size + n, device=x.device)
        return at % size if repeat else at.clamp(0, size - 1)
    across, down = REPEATS
    return x[..., places(x.shape[2], down)[:, None], places(x.shape[3], across)]


def larger(x, mode):
    return F.interpolate(around(x, 4), scale_factor=4, mode=mode, align_corners=False)[..., 16:-16, 16:-16]


def smooth(x, step, times):
    """Without the dots that stand for in-between shades: averages of neighbours that differ by little."""
    for _ in range(times):
        a, total, weights = around(x, 2), 0, 0
        for dy in range(5):
            for dx in range(5):
                other = a[..., dy:dy + x.shape[2], dx:dx + x.shape[3]]
                weight = torch.exp(-((other - x) / step).square().amax(1, keepdim=True) / 2 - ((dx - 2) ** 2 + (dy - 2) ** 2) / 2)
                total, weights = total + other * weight, weights + weight
        x = total / weights
    return x


def blur(x):
    """Rounds off the steps in slanting lines."""
    curve = torch.tensor([0.0032, 0.1654, 0.6628, 0.1654, 0.0032], device=x.device)
    return F.conv2d(around(x, 2), (curve[:, None] * curve)[None, None])


def network(model, x):
    height, width = x.shape[2:]
    with torch.autocast("cuda", torch.bfloat16):
        y = model(around(x, BORDER))
    return y.float()[..., 4 * BORDER:4 * (BORDER + height), 4 * BORDER:4 * (BORDER + width)]


def sharpen(model, x, room):
    """The network's picture with the colours of the original, and hardly more contrast than there is around each pixel."""
    y = network(model, x)
    curve = torch.tensor([1, 4, 6, 4, 1.], device=x.device) / 16
    curve = (curve[:, None] * curve)[None, None].repeat(3, 1, 1, 1)
    y = y + larger(F.conv2d(around(x - F.avg_pool2d(y, 4), 2), curve, groups=3), "bicubic")
    high, low = F.max_pool2d(around(x, 1), 3, 1), -F.max_pool2d(-around(x, 1), 3, 1)
    more = (high - low) * room
    return y.maximum(larger(low - more, "bilinear")).minimum(larger(high + more, "bilinear")).clamp(0, 1)


@torch.no_grad()
def make(model, originals, repeat, menu):
    global REPEATS
    REPEATS = repeat
    height, width = originals[0].shape
    x = torch.from_numpy(np.stack(originals).view(np.uint8).reshape(-1, height, width, 4)).cuda()
    x = x.permute(0, 3, 1, 2).float() / 255
    if menu:  # flat pictures of few colours, seen from near
        x = torch.cat([smooth(x[:, :3], 0.06, 1), blur(smooth(x[:, 3:], 0.06, 2))], 1)
    colour = sharpen(model, x[:, :3], 0.15)
    clear = larger(x[:, 3:], "bilinear")
    for i in range(len(x)):  # the transparency, where there is any
        a = x[i:i + 1, 3:]
        top = a.max()
        if a.min() < top:
            clear[i:i + 1] = sharpen(model, (a / top).expand(-1, 3, -1, -1), 0).mean(1, keepdim=True) * top
    out = torch.cat([colour, clear], 1).permute(0, 2, 3, 1)
    return (out * 255).round().to(torch.uint8).cpu().numpy()


def make_any(model, originals, repeat, menu):
    """make(), in smaller groups when the card's memory is not enough. None for a picture that does not fit even alone."""
    try:
        return list(make(model, originals, repeat, menu))
    except torch.OutOfMemoryError:
        pass
    torch.cuda.empty_cache()
    if len(originals) == 1:
        return [None]
    half = len(originals) // 2
    return make_any(model, originals[:half], repeat, menu) + make_any(model, originals[half:], repeat, menu)


def main():
    game = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build/Release/game"
    folder = Path(sys.argv[2]) if len(sys.argv) > 2 else ROOT / "build/Release/textures"
    networks = [Path(sys.argv[3])] if len(sys.argv) > 3 else sorted((ROOT / "tools/models").glob("*HAT-L*.safetensors"))
    folder.mkdir(parents=True, exist_ok=True)
    have, seen, todo = {p.name for p in folder.glob("*.htx")}, set(), {}
    menus, large, numbers = [], [], []
    for path, _, pixels in game_textures.pictures(game):
        menus.append(pixels)
        numbers.append((path.name, pixels))
        if path.name in ("ITEM_BIG.ITM", "WPN_IMG.ITM", "SPD_IMG.ITM"):
            large.append(paintings.layers(pixels))
    textures = []
    for path, _, _, _, pixels in game_textures.every(game):
        (menus if path.name.startswith("COCKPIT") else textures).append(pixels)
        numbers.append((path.name, pixels))
    for pixels in wanted(folder / "wanted"):  # cut out of something larger: a menu
        (menus if any(n & n - 1 for n in pixels.shape) else textures).append(pixels)
    for menu, sources in (True, menus), (False, textures):
        for pixels in sources:
            pixels = np.ascontiguousarray(pixels.astype(np.uint32))
            key = pixels.shape, pixels.tobytes()
            # the sizes the game asks for; a picture of one colour needs nothing
            if key in seen or min(pixels.shape) < 8 or max(pixels.shape) > 512 or (pixels == pixels.flat[0]).all():
                continue
            seen.add(key)
            file = name(pixels)
            if file not in have:
                todo.setdefault((pixels.shape, (False, False) if menu else repeats(pixels), menu), []).append((file, pixels))
    count = sum(map(len, todo.values()))
    print(f"{len(seen)} textures, {count} to make", flush=True)
    if count:
        model = ModelLoader().load_from_file(networks[0]).cuda().eval()
        torch.cuda.set_per_process_memory_fraction(0.92)  # beyond the card's own memory it would become very slow
        done, skipped, start = 0, 0, time.time()
        with ThreadPoolExecutor(6) as pool:
            for (shape, repeat, menu), items in sorted(todo.items()):
                together = max(1, min(8, 128 * 128 * 8 // (shape[0] * shape[1])))
                for i in range(0, len(items), together):
                    part = items[i:i + together]
                    results = make_any(model, [p for _, p in part], repeat, menu)
                    done += len(part)
                    skipped += sum(r is None for r in results)
                    part = [p for p, r in zip(part, results) if r is not None]
                    results = [r for r in results if r is not None]
                    if menu and max(shape) <= 256:
                        icons = sum(paintings.paint(original, sharp, large) for (_, original), sharp in zip(part, results))
                        if icons:
                            print(f"{icons} icons from their paintings", flush=True)
                    files = [pool.submit(save, folder / file, original, sharp) for (file, original), sharp in zip(part, results)]
                    for f in files:
                        f.result()
                    if i // together % 16 == 0:
                        print(f"{done}/{count}  {shape[1]}x{shape[0]}  {time.time() - start:.0f} s", flush=True)
        print(f"done in {time.time() - start:.0f} s, {torch.cuda.max_memory_reserved() / 2**30:.1f} GB of the card's memory")
        if skipped:
            print(f"{skipped} were too large for this graphics card; the game makes them while you play")
    for file, sheet in numbers:
        if digits.places(file, sheet):
            sheet = np.ascontiguousarray(sheet.astype(np.uint32))
            if not (folder / name(sheet)).exists():
                continue
            for original, sharp in digits.cut(file, sheet, load(folder / name(sheet), *sheet.shape)):
                save(folder / name(original), np.ascontiguousarray(original), np.ascontiguousarray(sharp))
    for path in (folder / "wanted").glob("*.htx"):
        if (folder / path.name).exists():
            path.unlink()


if __name__ == "__main__":
    main()
