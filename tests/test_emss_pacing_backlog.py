#!/usr/bin/env python3
"""Regression test for the EMSS frame pacer draining a startup backlog."""

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]
MARGIN = 0.0005


def simulate(backlog: int, fps: int, seconds: float, rebase: bool) -> float:
    """Model VidDecSubmitDecodeUnit's pacer; return the last frame's delay in ms."""
    period = 1.0 / fps
    arrivals = [0.0] * backlog + [period * i for i in range(1, int(seconds * fps))]
    now = pts = diff = last_sync = delay = 0.0
    for index, arrival in enumerate(arrivals):
        now = max(now, arrival)
        pending = sum(1 for a in arrivals[index + 1:index + 20] if a <= now)
        if rebase and pending > 1:
            diff = now - pts
        now = max(now, pts + diff - MARGIN)
        if now > last_sync + 1.0:
            last_sync += 1.0
            diff = now - pts
        delay = now - arrival
        pts += period
    return delay * 1000.0


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def main() -> int:
    for fps in (60, 120):
        before = simulate(8, fps, 10, rebase=False)
        after = simulate(8, fps, 10, rebase=True)
        print(f"{fps} FPS, 8 queued frames, after 10 s: {before:.1f} ms -> {after:.1f} ms")
        require(before > 5 * 1000 / fps, "the model must reproduce the standing delay")
        require(after <= 2 * 1000 / fps, "the backlog must drain")

    source = (ROOT / "wasm/wasmplayer.cpp").read_text(encoding="utf-8")
    rebase = source.find("if (LiGetPendingVideoFrames() > kMaxPacedBacklogFrames) {")
    wait = source.find("while (s_pktPts > fromStart - s_ptsDiff + kFrameTimeMargin)")
    require(0 <= rebase < wait, "the pacer must rebase on a backlog before it waits")
    print("PASS: frame pacing no longer preserves a startup backlog")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
