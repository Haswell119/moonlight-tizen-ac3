#!/usr/bin/env python3
"""Regression contract for the units of the HEVC mastering display SEI."""

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def main() -> int:
    header = (ROOT / "moonlight-common-c/src/Limelight.h").read_text(encoding="utf-8")
    source = (ROOT / "wasm/wasmplayer.cpp").read_text(encoding="utf-8")
    require("uint16_t maxDisplayLuminance; // Nits" in header and
            "uint16_t minDisplayLuminance; // 1/10000th of a nit" in header,
            "the host metadata units changed; review the SEI conversion")
    require("static_cast<uint32_t>(metadata.maxDisplayLuminance) * 10000u" in source,
            "max_display_mastering_luminance must be converted from nits to 0.0001 cd/m2")
    require("AppendBigEndian32(rbsp, metadata.minDisplayLuminance);" in source,
            "min_display_mastering_luminance is already in 0.0001 cd/m2")
    native = (ROOT / "wmp/engine/mlclient/video_esplus.c").read_text(encoding="utf-8")
    require("(uint32_t)metadata->maxDisplayLuminance * 10000u" in native,
            "the native engine must convert the mastering peak too")
    print("PASS: the mastering display SEI uses 0.0001 cd/m2 units")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
