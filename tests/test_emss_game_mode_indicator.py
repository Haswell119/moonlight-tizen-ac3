#!/usr/bin/env python3
"""Regression contract for the EMSS Game Mode statistics indicator."""

from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def main() -> int:
    source = (ROOT / "wasm/main.cpp").read_text()

    selection = """const bool useUltraLowLatency = gameMode && emssVersionInfo.has_ultra_low_latency;
  const EmssLatencyMode selectedLatencyMode = useUltraLowLatency
    ? EmssLatencyMode::kUltraLow
    : EmssLatencyMode::kLow;"""
    require(selection in source,
            "EMSS must select UltraLow only when Game Mode is requested and supported")

    status = """const bool gameModeActive =
    selectedLatencyMode == EmssLatencyMode::kUltraLow;
  PostToJs(std::string("GameModeStatus: ") + (gameModeActive ? "1" : "0"));"""
    require(status in source,
            "the overlay Game Mode indicator must reflect only the effective UltraLow mode")

    print("PASS: EMSS Game Mode indicator is on only for effective UltraLow latency")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except AssertionError as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
