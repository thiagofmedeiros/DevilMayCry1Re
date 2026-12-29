"""The digits of the results and of the orb counter: their glow ends in a straight line at the edge of each digit's
place in the sheet, which shows as a box. Here it fades out before that edge. The game looks for a digit by the pixels
it cut out, so each one becomes a texture of its own."""
import numpy as np

WIDTH, HEIGHT, FADE = 32, 40, 9
ROWS = [(x, y) for y in (0, 40) for x in range(0, 256, 32)] + [(0, 80), (32, 80)]
LOOSE = [(208, 96), (208, 136), (192, 176), (224, 176), (104, 192), (136, 192), (168, 216), (200, 216)]
COUNTER = [(168, 0), (200, 0), (168, 40), (200, 40), (0, 48), (32, 48), (64, 48), (96, 56), (128, 56), (160, 80), (224, 80)]


def places(file, pixels):
    """Where the digits are in this sheet, if it is one of theirs."""
    if pixels.shape != (256, 256):
        return []
    if file.startswith("COCKPIT"):
        red = ((pixels & 0xFF) > 100) & ((pixels >> 8 & 0xFF) < 40)  # behind the digits; the glow is in the transparency
        return COUNTER if all(red[y:y + HEIGHT, x:x + WIDTH].mean() > 0.4 for x, y in COUNTER) else []
    if file != "MSSN_CLR.BND" or (pixels >> 24).min() < 128:
        return []
    return LOOSE if len(np.unique(pixels[128:])) > 1 else ROWS  # the sheet with the words, or digits only


def fade(sharp, times=4):
    """The part of a digit's place, enlarged, without glow at its edges; what is nearly white stays."""
    def ramp(n, size):
        inside = (np.minimum(np.arange(n) + 0.5, size * times - np.arange(n) - 0.5) / times).clip(0, FADE) / FADE
        return inside * inside * (3 - 2 * inside)
    height, width = sharp.shape[:2]
    p = sharp.astype(np.float32)
    window = ramp(height, HEIGHT)[:, None] * ramp(width, WIDTH)
    white = ((p[..., :3].min(2) - 90) / 60).clip(0, 1)
    white *= ((window - 0.05) * 20).clip(0, 1)  # not what comes in from the picture next to it
    window = np.maximum(window, white)[..., None]
    if p[..., 3].min() < p[..., 3].max():
        p[..., 3:] *= window
    else:
        p[..., :3] *= window
    return (p + 0.5).astype(np.uint8)


def cut(file, original, sharp, times=4):
    """The digits of a sheet as the game cuts them out, with and without one more pixel for smoothing."""
    found = places(file, original)
    if found:  # past the right edge there is only background
        original = np.pad(original, ((0, 1), (0, 1)), constant_values=original[-1, -1])
        sharp = np.pad(sharp, ((0, times), (0, times), (0, 0)), "edge")
    for x, y in found:
        for more in (0, 1):
            bottom, right = y + HEIGHT + more, x + WIDTH + more
            yield original[y:bottom, x:right], fade(sharp[y * times:bottom * times, x * times:right * times], times)
