#!/usr/bin/env python3
"""Source-contract test: each audio packet must use one upmix-state snapshot."""

from pathlib import Path
import re
import sys


ROOT = Path(__file__).resolve().parents[1]


def function_body(source: str, signature: str) -> str:
    start = source.find(signature)
    if start < 0:
        raise AssertionError(f"function not found: {signature}")
    opening = source.find("{", start)
    if opening < 0:
        raise AssertionError(f"function body not found: {signature}")

    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1:index]
    raise AssertionError(f"unterminated function: {signature}")


def check_snapshot(path: str, signature: str) -> None:
    source = (ROOT / path).read_text(encoding="utf-8")
    body = function_body(source, signature)

    load = "m_UpmixEnabled.load(std::memory_order_acquire)"
    if body.count(load) != 1:
        raise AssertionError(
            f"{path}: expected exactly one acquire-load in {signature}, "
            f"found {body.count(load)}"
        )

    snapshot = "const bool upmixEnabled = " + load + ";"
    if body.count(snapshot) != 1:
        raise AssertionError(
            f"{path}: the acquire-load must initialize the packet-local snapshot"
        )

    first_frame_loop = re.search(r"\b(?:while|for)\s*\(", body)
    if first_frame_loop is None:
        raise AssertionError(f"{path}: frame-processing loop not found")
    if body.find(snapshot) > first_frame_loop.start():
        raise AssertionError(
            f"{path}: upmix state is not captured before frame processing begins"
        )

    if "if (upmixEnabled)" not in body:
        raise AssertionError(
            f"{path}: frame processing does not use the packet-local snapshot"
        )


def main() -> int:
    check_snapshot(
        "wmp/engine/mlclient/opus_eac3_transcoder.cpp",
        "bool OpusDolbyTranscoder::Transcode(",
    )
    check_snapshot(
        "wmp/engine/mlclient/dolby_pcm_decoder.cpp",
        "bool Decode(",
    )
    print("PASS: one upmix-state snapshot per Transcode/Decode packet")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as error:
        print(f"FAIL: {error}", file=sys.stderr)
        sys.exit(1)
