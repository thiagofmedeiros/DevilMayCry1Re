"""Finds every texture in the game's files and decodes it to the pixels the game sees.

The textures lie in packs ("T32"), alone or inside the files of rooms, enemies and players. A pack:
  u32 count, u16 width, u16 height, u32 pixels, u32 palettes (both offsets), u16 pictures, u16 palettes
  count x { u32 number, u32 kind, u64 TEX0, u64 }   (TEX0 counts from the start of the pack; its CBP is the palette's number)
Pixels and palettes are the packets that go to the graphics chip, so the chip's memory is rebuilt here.
"""
import re, struct
from functools import lru_cache
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
CT32, CT16, T8, T4 = 0x00, 0x02, 0x13, 0x14


@lru_cache(None)
def tables():
    source = Path(__file__).with_name("GSTables.cpp")  # next to a built program
    if not source.exists():
        source = ROOT / "third_party/pcsx2/pcsx2/GS/GSTables.cpp"
    text = re.sub(r"//.*", "", source.read_text())
    def table(name, height, width):
        body = re.search(name + r"\[\d+\](?:\[\d+\])?\s*=\s*\{(.*?)\};", text, re.S).group(1)
        return np.array(re.findall(r"\d+", body), np.int64).reshape(height, width)
    return {CT32: (table("_blockTable32", 4, 8), table("columnTable32", 8, 8)),
            CT16: (table("_blockTable16", 8, 4), table("columnTable16", 8, 16)),
            T8: (table("_blockTable8", 4, 8), table("columnTable8", 16, 16)),
            T4: (table("_blockTable4", 8, 4), table("columnTable4", 16, 32))}


@lru_cache(256)
def places(kind, pages, width, height):
    """Where each pixel lies, counted in pixels of that kind from the start of the texture."""
    blocks, column = tables()[kind]
    bh, bw = column.shape
    ph, pw = blocks.shape[0] * bh, blocks.shape[1] * bw
    y, x = np.mgrid[:height, :width]
    page = y // ph * pages + x // pw
    block = page * 32 + blocks[y % ph // bh, x % pw // bw]
    return block * bh * bw + column[y % bh, x % bw]


# Palettes lie in the first corner of their picture in an order of their own.
ORDER = np.array([(i & 0xE7) | (i & 8) << 1 | (i & 16) >> 1 for i in range(256)])


def packets(data, start, count):
    """(first block, width, height, pixels) of each picture sent."""
    for i in range(count):
        at = start + struct.unpack_from("<I", data, start + i * 16 + 4)[0]
        words = struct.unpack_from("<12Q", data, at)
        # the packet: a tag, then BITBLTBUF, TRXPOS, TRXREG, TRXDIR, and the tag of the pixels
        if words[3] != 0x50 or words[7] != 0x52:
            raise ValueError("not a picture")
        width, height = words[6] & 4095, words[6] >> 32 & 4095
        yield words[2] >> 32 & 0x3FFF, width, height, np.frombuffer(data, np.uint32, width * height, at + 0x60)


def pack(data, start):
    """The textures of the pack that starts there: (number, TEX0, pixels)."""
    count, _, _, pixels, palettes, pictures, colours = struct.unpack_from("<IHHIIHH", data, start)
    count &= 0x7FFFFFFF
    memory = np.zeros(4 << 20 >> 2, np.uint32)
    for first, width, height, picture in packets(data, start + pixels, pictures):
        memory[first * 64 + places(CT32, 1, width, height).ravel()] = picture
    palette = {number: p for number, w, h, p in packets(data, start + palettes, colours) if w * h == 256}
    for i in range(count):
        number, _, tex0, _ = struct.unpack_from("<IIQQ", data, start + 0x18 + i * 0x18)
        at, pages, kind = tex0 & 0x3FFF, tex0 >> 14 & 63, tex0 >> 20 & 63
        width, height = 1 << (tex0 >> 26 & 15), 1 << (tex0 >> 30 & 15)
        if max(width, height) > 1024 or kind not in (CT32, CT16, T8, T4):
            continue
        where = places(kind, max(pages >> (kind in (T8, T4)), 1), width, height)
        if kind == CT32:
            out = memory[(at * 64 + where) % memory.size]
        elif kind == CT16:
            continue
        else:
            colour = palette.get(tex0 >> 37 & 0x3FFF)
            if colour is None:
                continue
            if kind == T8:
                out = colour[ORDER][memory.view(np.uint8)[(at * 256 + where) % (memory.size * 4)]]
            else:
                part = tex0 >> 56 & 31
                where = at * 512 + where
                index = memory.view(np.uint8)[(where >> 1) % (memory.size * 4)] >> ((where & 1) * 4).astype(np.uint8) & 15
                out = colour[ORDER][(part & 15) * 16 + index]
        yield number, tex0, out


def packs(data):
    """Where packs start."""
    size = len(data) // 8 * 8
    head = np.frombuffer(data, np.uint16, size // 2)
    for word in np.flatnonzero(head[2::4] == 64) * 4 if size else ():
        start = int(word) * 2
        if start % 16 or start + 0x30 > size:
            continue
        count, _, height, pixels, palettes, pictures, colours = struct.unpack_from("<IHHIIHH", data, start)
        count &= 0x7FFFFFFF
        table = 0x18 + count * 0x18
        if 0 < count <= 4096 and height and table <= pixels < table + 64 and 0 < pictures < 64 and colours < 1024 and \
                pixels < palettes and start + palettes < size:
            yield start


def every(folder):
    """(file, start of the pack, number, TEX0, pixels) of every texture below the folder."""
    for path in sorted(Path(folder).rglob("*")):
        if not path.is_file() or path.suffix.lower() in (".pss", ".xag", ".irx"):
            continue
        data = path.read_bytes()
        for start in packs(data):
            try:
                for number, tex0, pixels in pack(data, start):
                    yield path, start, number, tex0, pixels
            except (ValueError, struct.error, IndexError) as error:
                print(f"{path.name} {start:x}: {error}")


def pictures(folder):
    """(file, offset, pixels) of every TIM2 picture: menus, items, weapons, maps, missions. The game cuts most of them up."""
    for path in sorted(Path(folder).rglob("*")):
        if not path.is_file() or path.suffix.lower() in (".pss", ".xag", ".irx"):
            continue
        data = path.read_bytes()
        for match in re.finditer(rb"TIM2[\3\4]", data):
            start = match.start() + 16
            if start + 0x30 > len(data):
                continue
            _, palette, size, head, colours, _, _, order, kind, width, height = struct.unpack_from("<IIIHHBBBBHH", data, start)
            at = start + head
            if kind not in (4, 5) or order & 63 != 3 or not 0 < colours <= 1024 or at + size + palette > len(data) or \
                    size < width * height // (6 - kind) or not 8 <= min(width, height) or max(width, height) > 512:
                continue
            colour = np.frombuffer(data, np.uint32, colours, at + size)
            if kind == 5:
                index = np.frombuffer(data, np.uint8, width * height, at)
            else:
                pairs = np.frombuffer(data, np.uint8, width * height // 2, at)
                index = np.stack([pairs & 15, pairs >> 4], 1).ravel()
            many = 256 if kind == 5 else 16  # some have a second set of colours, for what is selected
            for first in range(0, max(colours - many, 0) + 1, many):
                part = colour[first:first + many]
                if kind == 5 and not order & 128 and len(part) == 256:
                    part = part[ORDER]
                if index.max() < len(part):
                    yield path, match.start(), part[index].reshape(height, width)
