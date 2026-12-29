"""Writes shaders/textures.net, the network that makes the textures sharper (third_party/pcsx2/host/gs_upscaler.cpp).

usage: python tools/make_texture_net.py realesr-general-x4v3.pth realesr-general-wdn-x4v3.pth [part of the second = 0.5]

Both files are in the release v0.2.5.0 of github.com/xinntao/Real-ESRGAN (BSD 3-clause). The first one removes grain,
the second one keeps it; the mix keeps the roughness of stone and cloth. Needs torch.
"""
import os
import struct
import sys

import numpy as np
import torch


def load(path):
    data = torch.load(path, weights_only=True, map_location="cpu")
    return data.get("params", data)


def main():
    first, second = load(sys.argv[1]), load(sys.argv[2])
    part = float(sys.argv[3]) if len(sys.argv) > 3 else 0.5
    net = {k: (first[k] * (1 - part) + second[k] * part).numpy() for k in first}
    convolutions = sorted(int(k.split(".")[1]) for k in net if net[k].ndim == 4)
    out = [struct.pack("<4sI", b"NET1", len(convolutions))]
    for n in convolutions:
        weight, bias = net[f"body.{n}.weight"], net[f"body.{n}.bias"]
        full = np.zeros((64, 64, 3, 3), np.float32)
        full[: weight.shape[0], : weight.shape[1]] = weight
        biases, slopes = np.zeros(64, np.float32), np.ones(64, np.float32)  # slope 1: no PReLU
        biases[: len(bias)] = bias
        if f"body.{n + 1}.weight" in net:
            slopes[:] = net[f"body.{n + 1}.weight"]
        # [slice of outputs][place][input][output in the slice]
        ordered = full.reshape(16, 4, 64, 9).transpose(0, 3, 2, 1)
        out += [a.astype(np.float16).tobytes() for a in (ordered, biases, slopes)]
    target = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "shaders", "textures.net")
    with open(target, "wb") as f:
        f.write(b"".join(out))
    print(len(convolutions), "layers,", os.path.getsize(target), "bytes")


main()
