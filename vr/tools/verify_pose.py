#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the guest camera on a stationary Home screen. Requires Pillow.

Run with the headset off your head. This overrides tracking temporarily.
Measures guest image motion only, not tracking quality or stereo disparity.
"""
import argparse
import json
import math
import subprocess
import time
from pathlib import Path

from PIL import Image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", default="adb")
    parser.add_argument("--serial", required=True)
    parser.add_argument("--keyboard-pair", action="store_true",
                        help="Capture sequential +/-32 mm views with Settings search open")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    def adb(*command):
        return subprocess.check_output([args.adb, "-s", args.serial, *command], timeout=15)

    def shell(command):
        return adb("shell", "run-as dev.visiondroid.vr sh -c 'cd cache && " + command + "'")

    status = dict(line.split("=", 1) for line in shell("cat xr-status.txt").decode().splitlines()
                  if "=" in line)
    width, height = map(int, status["swapchain"].split("x"))
    frame_bytes = str(width * height * 4).encode()

    def capture(name):
        shell("rm -f quad.rgba && touch capture-quad")
        for _ in range(32):
            time.sleep(0.2)
            if shell("stat -c %s quad.rgba 2>/dev/null || echo 0").strip() == frame_bytes:
                break
        else:
            raise TimeoutError(f"No new {width}x{height} frame")
        raw = adb("exec-out", "run-as", "dev.visiondroid.vr", "cat", "cache/quad.rgba")
        image = Image.frombytes("RGBA", (width, height), raw)
        image.save(args.output / (name + ".png"))
        box = image.getchannel("A").getbbox()
        if not box:
            raise RuntimeError("Empty guest frame")
        print(name, box, flush=True)
        if args.keyboard_pair:
            alpha = image.getchannel("A")
            split = round(height * 1180 / 1728)
            window = alpha.crop((0, 0, width, split)).getbbox()
            keyboard = alpha.crop((0, split, width, height)).getbbox()
            if not window or not keyboard or box[3] == height:
                raise RuntimeError("Expected a complete Settings window and keyboard")
            return (window[0], window[2], keyboard[0], keyboard[2])
        return box

    if shell("cat preview-panel").strip() != b"Active":
        raise RuntimeError("Wait for Home before testing")
    shell("test ! -e test-head-pose.txt && test ! -e capture-quad")
    identity = [0, 0, 0, 0, 0, 0, 1]
    boxes = {}
    try:
        names = ("origin", "x", "y", "z", "pitch", "yaw", "roll", "reset")
        if args.keyboard_pair:
            names = ("origin", "left", "right", "reset")
        for i, name in enumerate(names, -1):
            pose = identity.copy()
            if args.keyboard_pair:
                pose[0] = {"left": -0.032, "right": 0.032}.get(name, 0)
            elif 0 <= i < 3:
                pose[i] = 0.12
            elif 3 <= i < 6:
                pose[i] = math.sin(math.radians(5))
                pose[6] = math.cos(math.radians(5))
            shell("echo " + " ".join(map(str, pose)) +
                  " > verify-pose.tmp && mv verify-pose.tmp test-head-pose.txt")
            time.sleep(1.6)
            boxes[name] = capture(name)
    finally:
        shell("echo 0 0 0 0 0 0 1 > test-head-pose.txt")
        time.sleep(0.8)
        shell("rm -f test-head-pose.txt verify-pose.tmp capture-quad")
    (args.output / "bounds.json").write_text(json.dumps(boxes, indent=2))
    if args.keyboard_pair:
        disparity = [a - b for a, b in zip(boxes["left"], boxes["right"])]
        print("Window and keyboard center disparities (px):",
              sum(disparity[:2]) / 2, sum(disparity[2:]) / 2)
        if not min(disparity[2:]) > max(disparity[:2]) > 0:
            raise RuntimeError("Expected more parallax on the nearer keyboard")
    for name, box in boxes.items():
        delta = max(abs(a - b) for a, b in zip(box, boxes["reset"]))
        if name == "origin" and delta >= 10:
            raise RuntimeError("Home did not return to its initial position")
        if name not in ("origin", "reset") and delta < 10:
            raise RuntimeError(f"No clear response to {name}")


if __name__ == "__main__":
    main()
