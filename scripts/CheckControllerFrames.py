"""製品 App が保存した PPM を読み取り、上段の移動・下段の独立・材質の変更を検査する。"""

import sys
from pathlib import Path


def read_rows(path):
    signature, dimensions, depth, data = path.read_bytes().split(b"\n", 3)
    width, height = map(int, dimensions.split())
    if signature != b"P6" or depth != b"255" or len(data) != width * height * 3:
        raise ValueError(f"Invalid frame: {path}")
    clear = data[:3]
    rows = [[], []]
    for i in range(width * height):
        pixel = data[3 * i : 3 * i + 3]
        if pixel != clear:
            rows[int(i // width >= height // 2)].append((i % width, i // width, pixel))
    return rows


def check_frames(root):
    baseline = None
    previous = None
    for state in ("idle", "walk", "run", "tint"):
        upper, lower = read_rows(root / f"AnimationController-{state}.ppm")
        if not upper or not lower:
            raise ValueError(f"Missing marker: {state}")
        for points in (upper, lower):
            red = sum(rgb[0] for _, _, rgb in points)
            green = sum(rgb[1] for _, _, rgb in points)
            if (green <= red if state == "tint" else red <= green):
                raise ValueError(f"Unexpected Tint: {state}")
        x = sum(px for px, _, _ in upper) / len(upper)
        print(f"{state} upper centroid x={x:.2f} lower pixels={len(lower)}")
        if state == "tint":
            continue
        if previous is not None and x <= previous:
            raise ValueError(f"No motion: {state}")
        if baseline is not None and lower != baseline:
            raise ValueError(f"Independent marker changed: {state}")
        previous, baseline = x, lower


if __name__ == "__main__":
    if sys.argv[2:] == ["--hud"]:
        # Canvas は中央に配置し、画面の幅 40%、高さ 44% を使用する
        path = Path(sys.argv[1]) / "GameUI-hud.ppm"
        width, height = map(int, path.read_bytes().split(b"\n", 2)[1].split())
        panels = read_rows(path)
        for region in panels:
            pixels = [rgb for x, y, rgb in region if 0.30 * width < x < 0.70 * width and 0.28 * height < y < 0.72 * height]
            if len(pixels) < 100 or len(set(pixels)) < 2:
                raise ValueError("Empty HUD region")
            print(f"HUD non-background pixels={len(pixels)}")
    else:
        check_frames(Path(sys.argv[1]))
