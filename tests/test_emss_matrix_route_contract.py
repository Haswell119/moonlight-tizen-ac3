#!/usr/bin/env python3
"""Source contract for the EMSS matrix implementation and disabled bypass."""

from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BASELINE = "29e3f23d62ed679a5c75cddb8047060485f7837a"


def baseline(path: str) -> str:
    return subprocess.run(
        ["git", "show", f"{BASELINE}:{path}"],
        cwd=ROOT, check=True, text=True, capture_output=True,
    ).stdout


def function_text(source: str, signature: str, next_signature: str) -> str:
    start = source.find(signature)
    if start < 0:
        raise AssertionError(f"missing function: {signature}")
    end = source.find(next_signature, start)
    if end < 0:
        raise AssertionError(f"missing function boundary after: {signature}")
    return source[start:end]


def require(condition: bool, message: str) -> None:
    if not condition:
        raise AssertionError(message)


def main() -> int:
    mode = (ROOT / "wasm/surround_upmix_mode.hpp").read_text()
    require("#define MOONLIGHT_SURROUND_UPMIX_USE_MATRIX 0" in mode,
            "FFmpeg surround filter must remain the default build mode")
    require("MOONLIGHT_SURROUND_UPMIX_USE_MATRIX" in mode,
            "build-time surround mode selector is missing")

    # Both implementations must remain selectable. The default is FFmpeg;
    # setting the selector to 1 at build time selects the allocation-free matrix.
    for path in ("wasm/dolby_decoder.cpp", "wasm/opus_dolby_transcoder.cpp"):
        source = (ROOT / path).read_text()
        require("#if MOONLIGHT_SURROUND_UPMIX_USE_MATRIX" in source,
                f"{path}: matrix mode is not guarded by the build selector")
        require("ApplySurroundUpmixMatrix(" in source,
                f"{path}: matrix implementation is not connected")
        require("m_UpmixFilter.Process(" in source,
                f"{path}: FFmpeg surround filter alternative is missing")

    matrix = (ROOT / "wasm/surround_upmix_matrix.h").read_text()
    require("surround_upmix_matrix_process" in matrix and
            "surround_matrix_lfe" in matrix,
            "C matrix DSP implementation is missing")
    require("avfilter" not in matrix and "fft" not in matrix.lower() and
            "malloc" not in matrix and "new " not in matrix,
            "matrix DSP must not depend on FFmpeg graph, FFT or allocation")

    candidate_transcoder = function_text(
        (ROOT / "wasm/opus_dolby_transcoder.cpp").read_text(),
        "bool OpusDolbyTranscoder::Transcode(",
        "int OpusDolbyTranscoder::GetOutputFrameSamples(",
    )
    baseline_transcoder = function_text(
        baseline("wasm/opus_dolby_transcoder.cpp"),
        "bool OpusDolbyTranscoder::Transcode(",
        "int OpusDolbyTranscoder::GetOutputFrameSamples(",
    )
    candidate_direct = candidate_transcoder[
        candidate_transcoder.find("AVFrame* fifoFrame = m_DecodedFrame;"):
    ]
    baseline_direct = baseline_transcoder[
        baseline_transcoder.find("AVFrame* fifoFrame = m_DecodedFrame;"):
    ]
    require(candidate_direct == baseline_direct,
            "disabled OpusDolbyTranscoder packet path differs from 29e3f23")

    candidate_decoder = function_text(
        (ROOT / "wasm/dolby_decoder.cpp").read_text(),
        "bool DolbySoftwareDecoder::Decode(",
        "void DolbySoftwareDecoder::Cleanup(",
    )
    baseline_decoder = function_text(
        baseline("wasm/dolby_decoder.cpp"),
        "bool DolbySoftwareDecoder::Decode(",
        "void DolbySoftwareDecoder::Cleanup(",
    )
    candidate_direct = candidate_decoder[
        candidate_decoder.find("const int maximumSamples = swr_get_out_samples"):
    ]
    baseline_direct = baseline_decoder[
        baseline_decoder.find("const int maximumSamples = swr_get_out_samples"):
    ]
    require(candidate_direct == baseline_direct,
            "disabled DolbySoftwareDecoder packet path differs from 29e3f23")

    for path in ("wasm/dolby_decoder.cpp", "wasm/opus_dolby_transcoder.cpp"):
        source = (ROOT / path).read_text()
        require("EnsureMatrixFrame()" in source,
                f"{path}: matrix output frame must be preallocated during initialization")
        require("ApplySurroundUpmixMatrix(" in source,
                f"{path}: EMSS matrix DSP is not connected")
        require("m_MatrixFrame = av_frame_alloc();" in source,
                f"{path}: matrix output frame allocation is missing")

    for path, setter_signature, next_signature in (
        ("wasm/dolby_decoder.cpp",
         "void DolbySoftwareDecoder::SetUpmixEnabled(",
         "bool DolbySoftwareDecoder::InitializeOpus("),
        ("wasm/opus_dolby_transcoder.cpp",
         "void OpusDolbyTranscoder::SetUpmixEnabled(",
         "bool OpusDolbyTranscoder::Initialize("),
    ):
        source = (ROOT / path).read_text()
        setter = function_text(source, setter_signature, next_signature)
        reset_publish = setter.find("m_MatrixResetRequested.store(true")
        enable_publish = setter.find("m_UpmixEnabled.store(enabled")
        require(reset_publish >= 0 and enable_publish > reset_publish,
                f"{path}: UI must publish matrix reset before enabling upmix")
        require("m_MatrixState" not in setter,
                f"{path}: UI thread must not mutate the biquad state")
        require("m_MatrixResetRequested.exchange(false" in source,
                f"{path}: AudioRecv must consume the matrix reset request")

    adapter = (ROOT / "wasm/surround_upmix_matrix_avframe.hpp").read_text()
    require("AV_SAMPLE_FMT_FLTP" in adapter and
            "AV_CH_LAYOUT_5POINT1_BACK" in adapter and
            "AV_CH_LAYOUT_5POINT1" in adapter and
            "AV_CH_LAYOUT_7POINT1" in adapter,
            "matrix adapter does not validate FLTP and all supported layouts")

    print("PASS: matrix mode is selected at build time and uses allocation-free C DSP")
    print("PASS: EMSS disabled transcoder and decoder direct paths match 29e3f23")
    print("PASS: matrix AVFrames are preallocated at session initialization")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, subprocess.CalledProcessError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
