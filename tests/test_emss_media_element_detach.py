#!/usr/bin/env python3
"""Regression contract for releasing the EMSS media element between sessions."""

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def main() -> int:
    source = (ROOT / "wasm/main.cpp").read_text(encoding="utf-8")
    start = source.index("void MoonlightInstance::CloseMediaSource()")
    body = source[start:source.index("void* MoonlightInstance::InputThreadFunc", start)]
    teardown = body[body.index("m_SourceClosedCV.wait("):]

    require("m_MediaElement.SetSrc(nullptr)" not in source,
            'SetSrc(nullptr) loads the URL "null"; detach the element explicitly')
    steps = ["m_SourceAttached.store(false", "removeAttribute('src')",
             "element.load()", "m_Source.reset()"]
    positions = [teardown.find(step) for step in steps]
    require(-1 not in positions and positions == sorted(positions),
            f"teardown must run in this order: {steps}")

    print("PASS: the EMSS media element is detached before its source is destroyed")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
