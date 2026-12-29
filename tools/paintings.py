"""The small pictures of items and weapons in the menus, from the large paintings of the same things that are on the disc.

An icon is 56 pixels wide, its painting 300 to 460, so nothing has to be invented. The two are matched by their outlines
and compared; an icon without a good match is left to the network.
"""
import numpy as np
import torch
import torch.nn.functional as F
from scipy import ndimage

SOLID = 0.45  # of full opacity: the outline of the thing, without its glow
TIMES = 4
GOOD = 0.29  # largest difference between an icon and its painting; the wrong ones start above


def layers(pixels):
    """4 x height x width: colours times opacity, and the opacity (0..1)."""
    p = torch.from_numpy(pixels.copy().view(np.uint8).reshape(*pixels.shape, 4)).permute(2, 0, 1).float()
    clear = (p[3:] / 128).clamp(0, 1)
    return torch.cat([p[:3] / 255 * clear, clear])


def outline(clear):
    rows, columns = torch.nonzero(clear.amax(1) > SOLID)[:, 0], torch.nonzero(clear.amax(0) > SOLID)[:, 0]
    return None if not len(rows) else (int(columns[0]), int(rows[0]), int(columns[-1]) + 1, int(rows[-1]) + 1)


def pieces(small):
    """Boxes around the things in a sheet, and which pixels belong to each. The unused part of a sheet is solid black."""
    solid = (small[3] > SOLID).numpy()
    empty = ndimage.binary_opening(solid & (small[:3].amax(0) == 0).numpy(), np.ones((16, 16)))
    names, _ = ndimage.label(solid & ~empty, np.ones((3, 3)))
    for number, (rows, columns) in enumerate(ndimage.find_objects(names), 1):
        if min(rows.stop - rows.start, columns.stop - columns.start) >= 12:
            yield (columns.start, rows.start, columns.stop, rows.stop), names, number


def place(painting, wide, high, x, y, width, height, times):
    """The painting drawn that much narrower and lower with its corner at (x, y) of a picture of that size (which is `times` larger)."""
    c, h, w = painting.shape
    size = max(1, round(h * high * times)), max(1, round(w * wide * times))
    small = F.interpolate(painting[None], size=size, mode="bilinear", antialias=True, align_corners=False)[0]
    out = torch.zeros(c, height * times, width * times)
    x, y = round(x * times), round(y * times)
    x0, y0, x1, y1 = max(x, 0), max(y, 0), min(x + size[1], width * times), min(y + size[0], height * times)
    if x1 > x0 and y1 > y0:
        out[:, y0:y1, x0:x1] = small[:, y0 - y:y1 - y, x0 - x:x1 - x]
    return out


def match(sheet, paintings):
    """[(box, number of the painting, scale across, scale down, x, y, error)] for the things of a sheet; x and y count from
    the corner of the box; paintings = [layers]."""
    small = layers(sheet)
    boxes = [outline(p[3]) for p in paintings]
    result = []
    for box, names, number in pieces(small):
        x0, y0, x1, y1 = (max(box[0] - 5, 0), max(box[1] - 5, 0), min(box[2] + 5, small.shape[2]), min(box[3] + 5, small.shape[1]))
        mine = names[y0:y1, x0:x1] == number
        near = ndimage.distance_transform_edt(~mine) <= 5  # with its glow, without its neighbours
        near &= ndimage.distance_transform_edt((names[y0:y1, x0:x1] == 0) | mine) > 3 if ((names[y0:y1, x0:x1] != 0) & ~mine).any() else True
        mask = torch.from_numpy(near).float()
        part = small[:, y0:y1, x0:x1] * mask
        tries = []
        for painting, large in enumerate(boxes):
            if large is None:
                continue
            wide, high = (box[2] - box[0]) / (large[2] - large[0]), (box[3] - box[1]) / (large[3] - large[1])
            if 0.6 < wide / high < 2.6 and max(wide, high) < 0.6:
                tries.append((painting, wide, high))
        def attempt(painting, wide, high, dx, dy):
            large = boxes[painting]
            x, y = (box[0] + box[2]) / 2 - x0 - (large[0] + large[2]) / 2 * wide + dx, (box[1] + box[3]) / 2 - y0 - (large[1] + large[3]) / 2 * high + dy
            made = F.avg_pool2d(place(paintings[painting], wide, high, x, y, x1 - x0, y1 - y0, 2)[None], 2)[0] * mask
            return float((part - made).square().mean().sqrt() / (part.std() + 0.05)), painting, wide, high, x, y
        first = sorted(attempt(*t, 0, 0) for t in tries)[:2]
        fine = [attempt(p, w * a, h * b, dx, dy) for _, p, w, h, _, _ in first for a in (0.97, 1, 1.03) for b in (0.97, 1, 1.03)
                for dx in (-0.5, 0, 0.5) for dy in (-0.5, 0, 0.5)]
        if fine:
            error, painting, wide, high, x, y = min(fine)
            result.append(((x0, y0, x1, y1), near, painting, wide, high, x, y, error))
    return result


def paint(sheet, sharp, paintings):
    """Puts the paintings in the place of the icons in the sharpened sheet (height * 4 x width * 4 x 4 bytes)."""
    count = 0
    for (x0, y0, x1, y1), near, number, wide, high, x, y, error in match(sheet, paintings):
        if error > GOOD:
            continue
        made = place(paintings[number], wide, high, x, y, x1 - x0, y1 - y0, TIMES)
        icon, same = layers(sheet)[:, y0:y1, x0:x1], F.avg_pool2d(made[None], TIMES)[0]
        mask = torch.from_numpy(near).float()
        for c in range(3):  # a few icons are a little lighter or of a slightly different colour
            made[c] *= ((icon[c] * same[c] * mask).sum() / (same[c].square() * mask).sum().clamp(min=1e-3)).clamp(0.8, 1.25)
        # the painting fades into the glow of the icon
        inside = F.pad(mask[None, None], (4,) * 4, mode="replicate")
        share = F.interpolate(F.avg_pool2d(-F.max_pool2d(-inside, 5, 1), 5, 1), scale_factor=TIMES, mode="bilinear", align_corners=False)[0]
        target = sharp[y0 * TIMES:y1 * TIMES, x0 * TIMES:x1 * TIMES]
        mixed = made * share + layers(np.ascontiguousarray(target).view(np.uint32)[..., 0]) * (1 - share)
        colour = torch.where(mixed[3:] > 0.002, mixed[:3] / mixed[3:].clamp(min=0.002), torch.zeros(1)).clamp(0, 1) * 255
        target[...] = torch.cat([colour, mixed[3:] * 128]).round().byte().permute(1, 2, 0).numpy()
        count += 1
    return count
