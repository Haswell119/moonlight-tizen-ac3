#pragma once

// One shared numeric table for production code and native regression tests.
// Filter stages occupy 100-199; transcoder stages occupy 200-299.
// The legacy Transcode harness return-stage field (notably 13 = bypass commit)
// is a separate namespace and is intentionally unchanged.
namespace SurroundUpmixStages {
enum Filter : int {
  FilterInputValidation = 100,
  FilterInputLayoutDescribe = 101,
  FilterOutputLayoutCreate = 102,
  FilterOutputLayoutDescribe = 103,
  FilterGraphAllocate = 104,
  FilterLookup = 105,
  FilterSourceCreate = 106,
  FilterPanCreate = 107,
  FilterSurroundCreate = 108,
  FilterSinkAllocate = 109,
  FilterSinkOptions = 110,
  FilterSinkInitialize = 111,
  FilterLinkSourcePan = 112,
  FilterLinkPanSurround = 113,
  FilterLinkSurroundSink = 114,
  FilterGraphConfig = 115,
  FilterTestInitialization = 116,
  FilterSinkFrameAllocate = 117,
  FilterSilenceFrameAllocate = 118,
  FilterSilenceLayoutCopy = 119,
  FilterSilenceBufferAllocate = 120,
  FilterSilenceInitialize = 121,
  FilterInputLayoutCopy = 122,
  FilterProcessInput = 123,
  FilterProcessFormat = 124,
  FilterProcessSourceSend = 125,
  FilterFlushSilenceFrame = 126,
  FilterFlushSourceSend = 127,
  FilterDrainFrame = 128,
  FilterDrainSinkRead = 129,
  FilterDrainCallback = 130,
  FilterDrainOutputRejected = 131,
  FilterSurroundAllocate = 132,
  FilterSurroundSetInputLayout = 133,
  FilterSurroundSetOutputLayout = 134,
  FilterSurroundSetLfe = 135,
  FilterSurroundSetWindowSize = 136,
  FilterSurroundSetOverlap = 137,
  FilterSurroundInitialize = 138
};

enum Transcoder : int {
  TranscoderStagingAllocate = 200,
  TranscoderBypassShadow = 201,
  TranscoderPacketInput = 202,
  TranscoderDecoderSend = 203,
  TranscoderDecoderReceive = 204,
  TranscoderDecodedFrameValidation = 205,
  TranscoderDecodedLayout = 206,
  TranscoderBypassAppend = 207,
  TranscoderUpmixPacketLimit = 208,
  TranscoderUpmixProcess = 209,
  TranscoderUpmixFlush = 210,
  TranscoderUpmixCommit = 211,
  TranscoderBypassCommit = 212,
  TranscoderEncoderLayout = 213,
  TranscoderEncoderFrameBuffer = 214,
  TranscoderFifoRead = 215,
  TranscoderEncoderSend = 216,
  TranscoderEncoderDrain = 217,
  TranscoderExceptionBypass = 218,
  TranscoderExceptionTerminal = 219
};

constexpr int NoAvError = 0;
} // namespace SurroundUpmixStages
