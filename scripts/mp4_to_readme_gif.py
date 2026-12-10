#!/usr/bin/env python3
"""Make a compact looping GIF from docs/room-demo.mp4 for GitHub README."""

from pathlib import Path

import cv2
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "docs" / "room-demo.mp4"
DST = ROOT / "docs" / "room-demo.gif"


def main() -> None:
    cap = cv2.VideoCapture(str(SRC))
    fps = cap.get(cv2.CAP_PROP_FPS) or 30.0
    nframes = int(cap.get(cv2.CAP_PROP_FRAME_COUNT) or 0)
    print(f"fps={fps:.2f} frames={nframes} duration={nframes / fps if fps else 0:.1f}s")

    out_fps = 8
    step = max(1, int(round(fps / out_fps)))
    max_w = 480
    frames = []
    i = 0
    while True:
        ok, frame = cap.read()
        if not ok:
            break
        if i % step == 0:
            frame = cv2.cvtColor(frame, cv2.COLOR_BGR2RGB)
            h, w = frame.shape[:2]
            if w > max_w:
                nh = int(h * max_w / w)
                frame = cv2.resize(frame, (max_w, nh), interpolation=cv2.INTER_AREA)
            frames.append(Image.fromarray(frame))
        i += 1
    cap.release()
    print(f"gif frames={len(frames)}")
    if not frames:
        raise SystemExit("no frames")

    max_frames = out_fps * 8
    if len(frames) > max_frames:
        frames = frames[:max_frames]
        print(f"trimmed to {len(frames)}")

    frames[0].save(
        DST,
        save_all=True,
        append_images=frames[1:],
        duration=int(1000 / out_fps),
        loop=0,
        optimize=True,
    )
    print(f"wrote {DST} size={DST.stat().st_size}")


if __name__ == "__main__":
    main()
