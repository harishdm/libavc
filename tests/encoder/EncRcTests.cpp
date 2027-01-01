/******************************************************************************
 *
 * Copyright (C) 2026 Ittiam Systems Pvt Ltd, Bangalore
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at:
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 ******************************************************************************/

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "EncHelper.h"
#include "EncTestUtils.h"
#include "TestEnums.h"
#include "TestUtils.h"
#include "YuvSource.h"

namespace libavc {
namespace test {
namespace {

constexpr size_t kWidth = 640;
constexpr size_t kHeight = 360;
constexpr size_t kFps = 30;
constexpr size_t kBitrateBps = 1500000;
constexpr size_t kInitialVbvDelayMs = 1500;
constexpr size_t kInitialVbvSizeBits =
    (kBitrateBps * kInitialVbvDelayMs) / 1000;
constexpr size_t kReducedVbvDelayMs = 300;
constexpr size_t kReducedVbvSizeBits =
    (kBitrateBps * kReducedVbvDelayMs) / 1000;
constexpr size_t kFramesBeforeUpdate = 45;
constexpr size_t kFramesAfterUpdate = 60;
constexpr size_t kTotalFrames = kFramesBeforeUpdate + kFramesAfterUpdate;
constexpr size_t kGopInterval = 300;
// Legacy CBR_NLDRC (prior to tight steady-state CBR control in b/597839957)
// uses i4_upr_thr = 7/8 * buffer_size and can slightly overshoot the exact
// 300 ms leaky-bucket ceiling on individual frames. Allow a small 5% margin
// for now while still catching RC-reset blowups.
constexpr double kLegacyCbrVbvMargin = 1.05;

std::string fpsParamName(const ::testing::TestParamInfo<size_t>& info) {
  return std::to_string(info.param) + "Fps";
}

size_t vbvBitsForMs(size_t bitrateBps, size_t delayMs) {
  return static_cast<size_t>((static_cast<uint64_t>(bitrateBps) * delayMs) /
                             1000u);
}

class EncRcVbvTest : public ::testing::Test {};

class EncRcVbvCbrCoresTest : public EncRcVbvTest,
                              public ::testing::WithParamInterface<size_t> {};

// Validates dynamic mid-stream VBV reduction in CBR_NLDRC mode (b/597838975):
//   - Encode 45 frames at 640x360, 30 fps, 1500 kbps with 1500 ms VBV
//   - Issue IVE_CMD_CTL_SET_VBV_PARAMS mid-stream to 300 ms VBV
//   - Encode 60 more frames
// Verifies:
//   (a) No unrequested I/IDR frame is emitted at or after frame 45
//   (b) No RC/EBF reset transient (no frame-size spike or QP collapse)
//   (c) Simulated leaky-bucket fullness converges within the 300 ms limit
//   (d) Encoded bitstream decodes bit-exact against encoder recon MD5s
TEST_P(EncRcVbvCbrCoresTest, MidStreamVbvReductionCbr) {
  const size_t cores = GetParam();
  const std::string baseName = "rc_midstream_vbv_cbr_c" + std::to_string(cores);
  ScopedTempFile outBitstream(baseName, ".h264");
  ScopedTempFile reconMd5(baseName + "_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kTotalFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(kFps * 1000, 1000)
                        .setBitrate(kBitrateBps)
                        .setRcMode(RcMode::cbrNonLowDelay)
                        .setVbvParams(kInitialVbvDelayMs, kInitialVbvSizeBits)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(cores);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr) << "Failed to build EncHelper";
  ASSERT_TRUE(helper->encodeHeader()) << "Failed to encode header";

  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, 0, kFramesBeforeUpdate));

  ASSERT_TRUE(helper->setVbvParams(kReducedVbvDelayMs, kReducedVbvSizeBits))
      << "Mid-stream setVbvParams(300 ms) failed";

  ASSERT_NO_FATAL_FAILURE(
      encodeFrameRange(*helper, kFramesBeforeUpdate, kTotalFrames));

  ASSERT_TRUE(helper->finishEncoding()) << "Failed to finish encoding";

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kTotalFrames);

  // (a) Frame 0 must be IDR, and no unrequested I/IDR frame should appear
  // anywhere in frames [1, kTotalFrames - 1], especially at/after frame 45.
  EXPECT_EQ(frames[0].frameType, FrameType::idr);
  EXPECT_GE(frames[0].avgQp, 1u);
  EXPECT_LE(frames[0].avgQp, 51u);
  for (size_t i = 1; i < kTotalFrames; ++i) {
    EXPECT_NE(frames[i].frameType, FrameType::idr)
        << "Unexpected IDR frame at index " << i;
    EXPECT_NE(frames[i].frameType, FrameType::i)
        << "Unexpected I-frame at index " << i
        << " (likely caused by mid-stream RC re-initialization)";
    EXPECT_EQ(frames[i].frameType, FrameType::p)
        << "Expected P-frame at index " << i;
    EXPECT_GE(frames[i].avgQp, 1u) << "Invalid avgQp at frame " << i;
    EXPECT_LE(frames[i].avgQp, 51u) << "Invalid avgQp at frame " << i;
  }

  // (b) Check smooth transition across frame 45 (no RC reset spike or QP
  // collapse). Compare against pre-update steady-state window [25, 44].
  double preUpdateBytesSum = 0.0;
  constexpr size_t kPreSteadyStart = 25;
  for (size_t i = kPreSteadyStart; i < kFramesBeforeUpdate; ++i) {
    preUpdateBytesSum += static_cast<double>(frames[i].outputBytes);
  }
  const double meanPreUpdateBytes =
      preUpdateBytesSum / static_cast<double>(kFramesBeforeUpdate - kPreSteadyStart);
  const double targetFrameBytes =
      static_cast<double>(kBitrateBps) / (8.0 * static_cast<double>(kFps));
  const int32_t qpBeforeUpdate =
      static_cast<int32_t>(frames[kFramesBeforeUpdate - 1].avgQp);

  // An RC reset emits an intra frame and/or resets QP to init_qp, causing a
  // large bitrate spike or sudden QP drop at frame 45..46.
  EXPECT_LE(static_cast<double>(frames[kFramesBeforeUpdate].outputBytes),
            std::max(meanPreUpdateBytes, targetFrameBytes) * 2.0)
      << "Bitrate spike at VBV update boundary (frame " << kFramesBeforeUpdate
      << "): bytes=" << frames[kFramesBeforeUpdate].outputBytes
      << ", pre-update mean=" << meanPreUpdateBytes;
  EXPECT_GE(static_cast<int32_t>(frames[kFramesBeforeUpdate].avgQp),
            qpBeforeUpdate - 3)
      << "Unexpected QP drop at VBV update boundary (frame "
      << kFramesBeforeUpdate << "): qp=" << frames[kFramesBeforeUpdate].avgQp
      << ", prevQp=" << qpBeforeUpdate;
  EXPECT_GE(static_cast<int32_t>(frames[kFramesBeforeUpdate + 1].avgQp),
            qpBeforeUpdate - 3)
      << "Unexpected QP drop immediately after VBV update (frame "
      << (kFramesBeforeUpdate + 1)
      << "): qp=" << frames[kFramesBeforeUpdate + 1].avgQp
      << ", prevQp=" << qpBeforeUpdate;

  // (c) Simulated leaky bucket must stay within the 1500 ms budget before the
  // update and converge within the 300 ms budget after the update.
  LeakyBucketTrace lb = simulateLeakyBucket(
      frames, static_cast<double>(kBitrateBps), static_cast<double>(kFps));

  double maxPreUpdatePeakBits = 0.0;
  for (size_t i = 0; i < kFramesBeforeUpdate; ++i) {
    maxPreUpdatePeakBits =
        std::max(maxPreUpdatePeakBits, lb.peakFullnessBits[i]);
  }
  EXPECT_LE(maxPreUpdatePeakBits, static_cast<double>(kInitialVbvSizeBits))
      << "Leaky bucket exceeded initial 1500 ms VBV before update";

  // Allow 30 frames (1 s) after frame 45 for any fullness above 300 ms to
  // drain, then verify steady-state fullness stays within the 300 ms limit.
  constexpr size_t kPostConvergenceStart = kFramesBeforeUpdate + 30;
  double maxPostConvergencePeakBits = 0.0;
  double postConvergenceBytesSum = 0.0;
  for (size_t i = kPostConvergenceStart; i < kTotalFrames; ++i) {
    maxPostConvergencePeakBits =
        std::max(maxPostConvergencePeakBits, lb.peakFullnessBits[i]);
    postConvergenceBytesSum += static_cast<double>(frames[i].outputBytes);
  }
  const double reducedVbvLimitBits =
      static_cast<double>(kReducedVbvSizeBits) * kLegacyCbrVbvMargin;
  EXPECT_LE(maxPostConvergencePeakBits, reducedVbvLimitBits)
      << "Leaky bucket failed to converge within reduced 300 ms VBV limit ("
      << reducedVbvLimitBits << " bits incl. legacy-CBR margin); max peak="
      << maxPostConvergencePeakBits << " bits";

  const double postConvergenceBitrateBps =
      (postConvergenceBytesSum * 8.0 * static_cast<double>(kFps)) /
      static_cast<double>(kTotalFrames - kPostConvergenceStart);
  EXPECT_GE(postConvergenceBitrateBps, kBitrateBps * 0.75)
      << "Post-update CBR bitrate collapsed too low: "
      << postConvergenceBitrateBps << " bps";
  EXPECT_LE(postConvergenceBitrateBps, kBitrateBps * 1.25)
      << "Post-update CBR bitrate overshot target: "
      << postConvergenceBitrateBps << " bps";

  // (d) Verify bitstream integrity via decoder + recon MD5 match.
  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(),
                                      cores);
}

INSTANTIATE_TEST_SUITE_P(RateControlVbv, EncRcVbvCbrCoresTest,
                         ::testing::Values(1, 2), coreCountParamName);

// Directly verifies that mid-stream IVE_CMD_CTL_SET_VBV_PARAMS in CBR_NLDRC
// preserves rate-control models and encoder buffer fullness (EBF) rather than
// re-initializing RC (b/597838975):
// Re-applying the same 1500 ms VBV mid-stream at frame 45 must produce the
// exact same frame types, frame sizes, and average QPs as an undisturbed
// encode.
TEST_F(EncRcVbvTest, MidStreamVbvUnchangedPreservesRcState) {
  ScopedTempFile baselineBs("rc_vbv_baseline", ".h264");
  ScopedTempFile baselineMd5("rc_vbv_baseline_md5", ".txt");
  ScopedTempFile dynamicBs("rc_vbv_unchanged", ".h264");
  ScopedTempFile dynamicMd5("rc_vbv_unchanged_md5", ".txt");

  // 1. Undisturbed baseline encode (1 core for deterministic comparison).
  std::vector<EncHelper::FrameInfo> baselineFrames;
  {
    auto encBuilder = EncHelper::Builder()
                          .setYuvSource(YuvSource::createSynthetic(
                              kWidth, kHeight, kTotalFrames))
                          .setOutFilePath(baselineBs.path())
                          .setOutputReconMd5Path(baselineMd5.path())
                          .setFormat(Format::yuv420p)
                          .setResolution(kWidth, kHeight)
                          .setFrameRate(kFps * 1000, 1000)
                          .setBitrate(kBitrateBps)
                          .setRcMode(RcMode::cbrNonLowDelay)
                          .setVbvParams(kInitialVbvDelayMs, kInitialVbvSizeBits)
                          .setGopParameters(kGopInterval, kGopInterval, 0)
                          .setCores(1);
    std::unique_ptr<EncHelper> helper = encBuilder.build();
    ASSERT_NE(helper, nullptr);
    ASSERT_TRUE(helper->encodeFile());
    baselineFrames = helper->encodedFrames();
  }

  // 2. Same encode with a mid-stream setVbvParams(1500 ms) call at frame 45.
  std::vector<EncHelper::FrameInfo> dynamicFrames;
  {
    auto encBuilder = EncHelper::Builder()
                          .setYuvSource(YuvSource::createSynthetic(
                              kWidth, kHeight, kTotalFrames))
                          .setOutFilePath(dynamicBs.path())
                          .setOutputReconMd5Path(dynamicMd5.path())
                          .setFormat(Format::yuv420p)
                          .setResolution(kWidth, kHeight)
                          .setFrameRate(kFps * 1000, 1000)
                          .setBitrate(kBitrateBps)
                          .setRcMode(RcMode::cbrNonLowDelay)
                          .setVbvParams(kInitialVbvDelayMs, kInitialVbvSizeBits)
                          .setGopParameters(kGopInterval, kGopInterval, 0)
                          .setCores(1);
    std::unique_ptr<EncHelper> helper = encBuilder.build();
    ASSERT_NE(helper, nullptr);
    ASSERT_TRUE(helper->encodeHeader());

    ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, 0, kFramesBeforeUpdate));
    ASSERT_TRUE(helper->setVbvParams(kInitialVbvDelayMs, kInitialVbvSizeBits));
    ASSERT_NO_FATAL_FAILURE(
        encodeFrameRange(*helper, kFramesBeforeUpdate, kTotalFrames));
    ASSERT_TRUE(helper->finishEncoding());
    dynamicFrames = helper->encodedFrames();
  }

  ASSERT_EQ(baselineFrames.size(), kTotalFrames);
  ASSERT_EQ(dynamicFrames.size(), kTotalFrames);

  for (size_t i = 0; i < kTotalFrames; ++i) {
    EXPECT_EQ(dynamicFrames[i].frameType, baselineFrames[i].frameType)
        << "Frame type diverged at frame " << i
        << " after no-op mid-stream VBV update";
    EXPECT_EQ(dynamicFrames[i].avgQp, baselineFrames[i].avgQp)
        << "Frame average QP diverged at frame " << i
        << " (RC models or EBF were reset on mid-stream VBV update)";
    EXPECT_EQ(dynamicFrames[i].outputBytes, baselineFrames[i].outputBytes)
        << "Frame byte size diverged at frame " << i
        << " (RC models or EBF were reset on mid-stream VBV update)";
  }

  verifyBitstreamDecodesMatchingRecon(baselineBs.path(), baselineMd5.path(), 1);
  verifyBitstreamDecodesMatchingRecon(dynamicBs.path(), dynamicMd5.path(), 1);
}

// Validates calling IVE_CMD_CTL_SET_VBV_PARAMS before the first picture encode
// (i4_encode_api_call_cnt <= 0) in CBR mode (b/597838975).
TEST_F(EncRcVbvTest, PreFirstFrameVbvConfigCbr) {
  constexpr size_t kNumFrames = 90;
  ScopedTempFile outBitstream("rc_pre_frame0_vbv_cbr", ".h264");
  ScopedTempFile reconMd5("rc_pre_frame0_vbv_cbr_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kNumFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(kFps * 1000, 1000)
                        .setBitrate(kBitrateBps)
                        .setRcMode(RcMode::cbrNonLowDelay)
                        .setVbvParams(kInitialVbvDelayMs, kInitialVbvSizeBits)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(1);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr);
  ASSERT_TRUE(helper->encodeHeader());

  // Override VBV delay to 300 ms before frame 0 is encoded.
  ASSERT_TRUE(helper->setVbvParams(kReducedVbvDelayMs, kReducedVbvSizeBits));

  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, 0, kNumFrames));
  ASSERT_TRUE(helper->finishEncoding());

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kNumFrames);
  EXPECT_EQ(frames[0].frameType, FrameType::idr);
  for (size_t i = 1; i < kNumFrames; ++i) {
    EXPECT_EQ(frames[i].frameType, FrameType::p)
        << "Expected P-frame at index " << i;
  }

  LeakyBucketTrace lb = simulateLeakyBucket(
      frames, static_cast<double>(kBitrateBps), static_cast<double>(kFps));
  double maxSteadyPeakBits = 0.0;
  for (size_t i = 15; i < kNumFrames; ++i) {
    maxSteadyPeakBits = std::max(maxSteadyPeakBits, lb.peakFullnessBits[i]);
  }
  const double reducedVbvLimitBits =
      static_cast<double>(kReducedVbvSizeBits) * kLegacyCbrVbvMargin;
  EXPECT_LE(maxSteadyPeakBits, reducedVbvLimitBits)
      << "Pre-frame-0 300 ms VBV limit was not honored ("
      << reducedVbvLimitBits << " bits incl. legacy-CBR margin); max peak="
      << maxSteadyPeakBits << " bits";

  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(), 1);
}

// Validates that calling IVE_CMD_CTL_SET_VBV_PARAMS before frame 0 and
// mid-stream in VBR_STORAGE mode remains safe (no uninitialized state access,
// crashes, or ASan/UBSan violations) and produces a bit-exact decodable stream
// (b/597838975).
TEST_F(EncRcVbvTest, VbvUpdateInVbrModeRemainsSafe) {
  ScopedTempFile outBitstream("rc_midstream_vbv_vbr", ".h264");
  ScopedTempFile reconMd5("rc_midstream_vbv_vbr_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kTotalFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(kFps * 1000, 1000)
                        .setBitrate(kBitrateBps)
                        .setRcMode(RcMode::storage)
                        .setVbvParams(kInitialVbvDelayMs, kInitialVbvSizeBits)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(1);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr);
  ASSERT_TRUE(helper->encodeHeader());

  // Pre-frame-0 VBV update in VBR_STORAGE mode.
  ASSERT_TRUE(helper->setVbvParams(1000, kBitrateBps));

  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, 0, kFramesBeforeUpdate));

  // Mid-stream VBV update in VBR_STORAGE mode.
  ASSERT_TRUE(helper->setVbvParams(kReducedVbvDelayMs, kReducedVbvSizeBits));

  ASSERT_NO_FATAL_FAILURE(
      encodeFrameRange(*helper, kFramesBeforeUpdate, kTotalFrames));
  ASSERT_TRUE(helper->finishEncoding());

  ASSERT_EQ(helper->encodedFrames().size(), kTotalFrames);
  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(), 1);
}

// (a) Validates static CBR initialization with a 300 ms VBV
// (vbvBufSize = tgt_bitrate * 300 / 1000): verifies steady-state bitrate
// convergence, leaky-bucket compliance within 300 ms, and bit-exact decode.
TEST_F(EncRcVbvTest, CbrVbv300msInit) {
  constexpr size_t kNumFrames = 90;
  constexpr size_t kSteadyStart = 30;
  const size_t vbv300msBits = vbvBitsForMs(kBitrateBps, kReducedVbvDelayMs);

  ScopedTempFile outBitstream("rc_cbr_vbv_300ms_init", ".h264");
  ScopedTempFile reconMd5("rc_cbr_vbv_300ms_init_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kNumFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(kFps * 1000, 1000)
                        .setBitrate(kBitrateBps)
                        .setRcMode(RcMode::cbrNonLowDelay)
                        .setVbvParams(kReducedVbvDelayMs, vbv300msBits)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(1);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr) << "Failed to build EncHelper with 300 ms VBV";
  ASSERT_TRUE(helper->encodeFile()) << "Encoding failed with 300 ms VBV";

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kNumFrames);
  EXPECT_EQ(frames[0].frameType, FrameType::idr);
  for (size_t i = 0; i < kNumFrames; ++i) {
    EXPECT_GT(frames[i].outputBytes, 0u) << "Empty output at frame " << i;
    EXPECT_GE(frames[i].avgQp, 1u) << "Invalid avgQp at frame " << i;
    EXPECT_LE(frames[i].avgQp, 51u) << "Invalid avgQp at frame " << i;
    if (i > 0) {
      EXPECT_EQ(frames[i].frameType, FrameType::p)
          << "Expected P-frame at index " << i;
    }
  }

  double steadyBytesSum = 0.0;
  for (size_t i = kSteadyStart; i < kNumFrames; ++i) {
    steadyBytesSum += static_cast<double>(frames[i].outputBytes);
  }
  const double steadyBitrateBps =
      (steadyBytesSum * 8.0 * static_cast<double>(kFps)) /
      static_cast<double>(kNumFrames - kSteadyStart);
  EXPECT_GE(steadyBitrateBps, kBitrateBps * 0.80)
      << "Steady-state 300 ms VBV CBR bitrate undershot: " << steadyBitrateBps
      << " bps";
  EXPECT_LE(steadyBitrateBps, kBitrateBps * 1.20)
      << "Steady-state 300 ms VBV CBR bitrate overshot: " << steadyBitrateBps
      << " bps";

  LeakyBucketTrace lb = simulateLeakyBucket(
      frames, static_cast<double>(kBitrateBps), static_cast<double>(kFps));
  double maxSteadyPeakBits = 0.0;
  for (size_t i = 15; i < kNumFrames; ++i) {
    maxSteadyPeakBits = std::max(maxSteadyPeakBits, lb.peakFullnessBits[i]);
  }
  const double reducedVbvLimitBits =
      static_cast<double>(vbv300msBits) * kLegacyCbrVbvMargin;
  EXPECT_LE(maxSteadyPeakBits, reducedVbvLimitBits)
      << "300 ms VBV leaky-bucket limit exceeded (" << reducedVbvLimitBits
      << " bits incl. legacy-CBR margin); max peak=" << maxSteadyPeakBits
      << " bits";

  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(), 1);
}

class EncRcVbvSubFrameTest : public EncRcVbvTest,
                             public ::testing::WithParamInterface<size_t> {};

// (b) Validates CBR with a sub-frame 30 ms VBV at 15 fps (66.7 ms/frame) and
// 30 fps (33.3 ms/frame), verifying clean encoding with zero divide-by-zero
// or inverted CLIP() crashes/UB and bit-exact decode.
TEST_P(EncRcVbvSubFrameTest, CbrSubFrame30msVbv) {
  constexpr size_t kNumFrames = 45;
  constexpr size_t kSubFrameDelayMs = 30;
  const size_t fps = GetParam();
  const size_t vbv30msBits = vbvBitsForMs(kBitrateBps, kSubFrameDelayMs);

  const std::string baseName =
      "rc_cbr_vbv_30ms_" + std::to_string(fps) + "fps";
  ScopedTempFile outBitstream(baseName, ".h264");
  ScopedTempFile reconMd5(baseName + "_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kNumFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(fps * 1000, 1000)
                        .setBitrate(kBitrateBps)
                        .setRcMode(RcMode::cbrNonLowDelay)
                        .setVbvParams(kSubFrameDelayMs, vbv30msBits)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(1);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr) << "Failed to build EncHelper at " << fps
                             << " fps with 30 ms VBV";
  ASSERT_TRUE(helper->encodeFile())
      << "Encoding failed at " << fps << " fps with sub-frame 30 ms VBV";

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kNumFrames);
  EXPECT_EQ(frames[0].frameType, FrameType::idr);
  for (size_t i = 0; i < kNumFrames; ++i) {
    EXPECT_GT(frames[i].outputBytes, 0u) << "Empty output at frame " << i;
    EXPECT_GE(frames[i].avgQp, 1u) << "Invalid avgQp at frame " << i;
    EXPECT_LE(frames[i].avgQp, 51u) << "Invalid avgQp at frame " << i;
    if (i > 0) {
      EXPECT_EQ(frames[i].frameType, FrameType::p)
          << "Expected P-frame at index " << i;
    }
  }

  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(), 1);
}

INSTANTIATE_TEST_SUITE_P(RateControlVbvEdge, EncRcVbvSubFrameTest,
                         ::testing::Values(15, 30), fpsParamName);

class EncRcVbvLargeTest : public EncRcVbvTest,
                          public ::testing::WithParamInterface<size_t> {};

// (c) Validates CBR with a large 20,000 ms VBV at 30 fps and 60 fps plus a
// mid-stream dynamic bitrate step up whose bitrate * 20,000 ms product exceeds
// both UINT32_MAX (intermediate) and Level 4.1 MaxCPB (75 Mb), verifying zero
// UWORD32 overflow, clamping to level MaxCPB, bitrate step up, and bit-exact
// decode.
TEST_P(EncRcVbvLargeTest, CbrLarge20000msVbvAndBitrateStepUp) {
  constexpr size_t kInitBitrateBps = 1000000;
  constexpr size_t kStepUpBitrateBps = 4000000;
  constexpr size_t kLargeVbvDelayMs = 20000;
  constexpr size_t kSeg1Frames = 30;
  constexpr size_t kSeg2Frames = 45;
  constexpr size_t kTotalFrames = kSeg1Frames + kSeg2Frames;

  const size_t fps = GetParam();
  const size_t initVbvBits = vbvBitsForMs(kInitBitrateBps, kLargeVbvDelayMs);
  const size_t stepUpVbvBits =
      vbvBitsForMs(kStepUpBitrateBps, kLargeVbvDelayMs);

  const std::string baseName =
      "rc_cbr_vbv_20s_" + std::to_string(fps) + "fps";
  ScopedTempFile outBitstream(baseName, ".h264");
  ScopedTempFile reconMd5(baseName + "_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kTotalFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(fps * 1000, 1000)
                        .setBitrate(kInitBitrateBps)
                        .setRcMode(RcMode::cbrNonLowDelay)
                        .setVbvParams(kLargeVbvDelayMs, initVbvBits)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(1);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr) << "Failed to build EncHelper at " << fps
                             << " fps with 20,000 ms VBV";
  ASSERT_TRUE(helper->encodeHeader()) << "Failed to encode header";

  // Segment 1: 30 frames at 1 Mbps with 20,000 ms VBV.
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, 0, kSeg1Frames));

  // Segment 2: step up bitrate to 4 Mbps (4M * 20,000 = 80e9 > UINT32_MAX,
  // and 80 Mb > Level 4.1 MaxCPB 75 Mb) and re-apply 20,000 ms VBV to also
  // exercise irc_change_buffer_delay() at 20,000 ms.
  ASSERT_TRUE(helper->setBitrate(kStepUpBitrateBps))
      << "Mid-stream setBitrate(4 Mbps) failed";
  ASSERT_TRUE(helper->setVbvParams(kLargeVbvDelayMs, stepUpVbvBits))
      << "Mid-stream setVbvParams(20,000 ms) failed";
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, kSeg1Frames, kTotalFrames));
  ASSERT_TRUE(helper->finishEncoding()) << "Failed to finish encoding";

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kTotalFrames);
  EXPECT_EQ(frames[0].frameType, FrameType::idr);
  for (size_t i = 0; i < kTotalFrames; ++i) {
    EXPECT_GT(frames[i].outputBytes, 0u) << "Empty output at frame " << i;
    EXPECT_GE(frames[i].avgQp, 1u) << "Invalid avgQp at frame " << i;
    EXPECT_LE(frames[i].avgQp, 51u) << "Invalid avgQp at frame " << i;
    if (i > 0) {
      EXPECT_EQ(frames[i].frameType, FrameType::p)
          << "Unexpected non-P frame on bitrate step up at index " << i;
    }
  }

  auto avgBitrateBps = [&](size_t startIdx, size_t endIdx) -> double {
    double sumBits = 0.0;
    for (size_t i = startIdx; i < endIdx; ++i) {
      sumBits += static_cast<double>(frames[i].outputBytes) * 8.0;
    }
    return (sumBits * static_cast<double>(fps)) /
           static_cast<double>(endIdx - startIdx);
  };

  const double seg1Bitrate = avgBitrateBps(10, kSeg1Frames);
  const double seg2Bitrate = avgBitrateBps(kSeg1Frames + 15, kTotalFrames);
  EXPECT_GT(seg2Bitrate, seg1Bitrate * 1.30)
      << "Bitrate failed to step up at " << fps
      << " fps with 20,000 ms VBV (seg1=" << seg1Bitrate
      << " bps, seg2=" << seg2Bitrate << " bps)";

  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(), 1);
}

INSTANTIATE_TEST_SUITE_P(RateControlVbvEdge, EncRcVbvLargeTest,
                         ::testing::Values(30, 60), fpsParamName);

// (d) Validates CBR with vbvBufSize = 0 preserves default level-CPB VBV
// behavior and encodes/decodes cleanly.
TEST_F(EncRcVbvTest, CbrZeroVbvBufSizeUsesDefault) {
  constexpr size_t kNumFrames = 60;
  constexpr size_t kSteadyStart = 20;
  constexpr size_t kDefaultDelayMs = 1000;

  ScopedTempFile outBitstream("rc_cbr_vbv_zero", ".h264");
  ScopedTempFile reconMd5("rc_cbr_vbv_zero_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kNumFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(kFps * 1000, 1000)
                        .setBitrate(kBitrateBps)
                        .setRcMode(RcMode::cbrNonLowDelay)
                        .setVbvParams(kDefaultDelayMs, 0)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(1);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr) << "Failed to build EncHelper with vbvBufSize=0";
  ASSERT_TRUE(helper->encodeFile()) << "Encoding failed with vbvBufSize=0";

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kNumFrames);
  EXPECT_EQ(frames[0].frameType, FrameType::idr);
  for (size_t i = 0; i < kNumFrames; ++i) {
    EXPECT_GT(frames[i].outputBytes, 0u) << "Empty output at frame " << i;
    EXPECT_GE(frames[i].avgQp, 1u) << "Invalid avgQp at frame " << i;
    EXPECT_LE(frames[i].avgQp, 51u) << "Invalid avgQp at frame " << i;
    if (i > 0) {
      EXPECT_EQ(frames[i].frameType, FrameType::p)
          << "Expected P-frame at index " << i;
    }
  }

  double steadyBytesSum = 0.0;
  for (size_t i = kSteadyStart; i < kNumFrames; ++i) {
    steadyBytesSum += static_cast<double>(frames[i].outputBytes);
  }
  const double steadyBitrateBps =
      (steadyBytesSum * 8.0 * static_cast<double>(kFps)) /
      static_cast<double>(kNumFrames - kSteadyStart);
  EXPECT_GE(steadyBitrateBps, kBitrateBps * 0.80);
  EXPECT_LE(steadyBitrateBps, kBitrateBps * 1.20);

  LeakyBucketTrace lb = simulateLeakyBucket(
      frames, static_cast<double>(kBitrateBps), static_cast<double>(kFps));
  double maxPeakBits = 0.0;
  for (size_t i = 0; i < kNumFrames; ++i) {
    maxPeakBits = std::max(maxPeakBits, lb.peakFullnessBits[i]);
  }
  const double defaultVbvBits =
      static_cast<double>(kBitrateBps) * kLegacyCbrVbvMargin;
  EXPECT_LE(maxPeakBits, defaultVbvBits)
      << "Default 1000 ms VBV budget exceeded; max peak=" << maxPeakBits
      << " bits";

  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(), 1);
}

// Fixture for dynamic framerate (SET_FRAMERATE) and mid-stream QP bounds
// (SET_QP) rate-control tests (b/597839152).
class EncRcDynamicParamsTest : public ::testing::Test {
 protected:
  static constexpr size_t kDynFpsSeg1Frames = 60;
  static constexpr size_t kDynFpsSeg2Frames = 45;
  static constexpr size_t kDynFpsSeg3Frames = 90;
  static constexpr size_t kDynFpsTotalFrames =
      kDynFpsSeg1Frames + kDynFpsSeg2Frames + kDynFpsSeg3Frames;
};

class EncRcDynamicFpsCoresTest : public EncRcDynamicParamsTest,
                                 public ::testing::WithParamInterface<size_t> {
};

// Validates dynamic mid-stream framerate steps in CBR_NLDRC mode (b/597839152):
//   - 60 frames at 30 fps (1000 kbps -> ~33.3 kbits/frame)
//   - IVE_CMD_CTL_SET_FRAMERATE to 15 fps for 45 frames (~66.7 kbits/frame)
//   - IVE_CMD_CTL_SET_FRAMERATE back to 30 fps for 90 frames (~33.3 kbits/frame)
// Verifies average frame bits adapt cleanly (~2x at 15 fps, back to ~1x at
// 30 fps), average bitrate stays within +/-10% of 1000 kbps, zero unrequested
// I/IDR frames are emitted, and decoded output matches encoder recon MD5s.
TEST_P(EncRcDynamicFpsCoresTest, DynamicFramerateStepCbr) {
  constexpr size_t kTargetBitrateBps = 1000000;
  constexpr size_t kFpsHigh = 30;
  constexpr size_t kFpsLow = 15;
  constexpr size_t kVbvDelayMs = 1000;
  constexpr size_t kVbvSizeBits = (kTargetBitrateBps * kVbvDelayMs) / 1000;

  const size_t cores = GetParam();
  const std::string baseName = "rc_dyn_fps_cbr_c" + std::to_string(cores);
  ScopedTempFile outBitstream(baseName, ".h264");
  ScopedTempFile reconMd5(baseName + "_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kDynFpsTotalFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(kFpsHigh * 1000, 1000)
                        .setBitrate(kTargetBitrateBps)
                        .setRcMode(RcMode::cbrNonLowDelay)
                        .setVbvParams(kVbvDelayMs, kVbvSizeBits)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(cores);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr) << "Failed to build EncHelper";
  ASSERT_TRUE(helper->encodeHeader()) << "Failed to encode header";

  // Segment 1: 60 frames at 30 fps.
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, 0, kDynFpsSeg1Frames));

  // Segment 2: switch to 15 fps for 45 frames.
  ASSERT_TRUE(helper->setFrameRate(kFpsLow, kFpsLow))
      << "Mid-stream setFrameRate(15, 15) failed";
  const size_t seg2End = kDynFpsSeg1Frames + kDynFpsSeg2Frames;
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, kDynFpsSeg1Frames, seg2End));

  // Segment 3: switch back to 30 fps for 90 frames.
  ASSERT_TRUE(helper->setFrameRate(kFpsHigh, kFpsHigh))
      << "Mid-stream setFrameRate(30, 30) failed";
  ASSERT_NO_FATAL_FAILURE(
      encodeFrameRange(*helper, seg2End, kDynFpsTotalFrames));

  ASSERT_TRUE(helper->finishEncoding()) << "Failed to finish encoding";

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kDynFpsTotalFrames);

  // Zero unrequested I/IDR frames across the entire sequence.
  EXPECT_EQ(frames[0].frameType, FrameType::idr);
  for (size_t i = 1; i < kDynFpsTotalFrames; ++i) {
    EXPECT_NE(frames[i].frameType, FrameType::idr)
        << "Unexpected IDR frame at index " << i;
    EXPECT_NE(frames[i].frameType, FrameType::i)
        << "Unexpected I-frame at index " << i;
    EXPECT_EQ(frames[i].frameType, FrameType::p)
        << "Expected P-frame at index " << i;
  }

  auto avgBitsPerFrame = [&](size_t startIdx, size_t endIdx) -> double {
    double sumBits = 0.0;
    for (size_t i = startIdx; i < endIdx; ++i) {
      sumBits += static_cast<double>(frames[i].outputBytes) * 8.0;
    }
    return sumBits / static_cast<double>(endIdx - startIdx);
  };

  // Segment 1 steady-state (frames 30..59 at 30 fps).
  const double seg1BitsPerFrame = avgBitsPerFrame(30, kDynFpsSeg1Frames);
  const double seg1BitrateBps = seg1BitsPerFrame * static_cast<double>(kFpsHigh);
  EXPECT_GE(seg1BitrateBps, kTargetBitrateBps * 0.90)
      << "Segment 1 (30 fps) bitrate undershot target: " << seg1BitrateBps
      << " bps";
  EXPECT_LE(seg1BitrateBps, kTargetBitrateBps * 1.10)
      << "Segment 1 (30 fps) bitrate overshot target: " << seg1BitrateBps
      << " bps";

  // Segment 2 (frames 60..104 at 15 fps): full segment and early adaptation
  // window (frames 65..89) to catch stale pulldown framerate averaging.
  const double seg2BitsPerFrame = avgBitsPerFrame(kDynFpsSeg1Frames, seg2End);
  const double seg2BitrateBps = seg2BitsPerFrame * static_cast<double>(kFpsLow);
  EXPECT_GE(seg2BitrateBps, kTargetBitrateBps * 0.90)
      << "Segment 2 (15 fps) bitrate undershot target: " << seg2BitrateBps
      << " bps (avg bits/frame=" << seg2BitsPerFrame << ")";
  EXPECT_LE(seg2BitrateBps, kTargetBitrateBps * 1.10)
      << "Segment 2 (15 fps) bitrate overshot target: " << seg2BitrateBps
      << " bps (avg bits/frame=" << seg2BitsPerFrame << ")";

  const double seg2EarlyBitrateBps =
      avgBitsPerFrame(kDynFpsSeg1Frames + 5, kDynFpsSeg1Frames + 30) *
      static_cast<double>(kFpsLow);
  EXPECT_GE(seg2EarlyBitrateBps, kTargetBitrateBps * 0.85)
      << "Segment 2 early window (frames 65..89) failed to adapt to 15 fps: "
      << seg2EarlyBitrateBps << " bps";
  EXPECT_LE(seg2EarlyBitrateBps, kTargetBitrateBps * 1.15)
      << "Segment 2 early window (frames 65..89) overshot at 15 fps: "
      << seg2EarlyBitrateBps << " bps";

  const double ratioSeg2ToSeg1 = seg2BitsPerFrame / seg1BitsPerFrame;
  EXPECT_GE(ratioSeg2ToSeg1, 1.75)
      << "15 fps frame bits did not roughly double vs 30 fps (ratio="
      << ratioSeg2ToSeg1 << ", 15fps=" << seg2BitsPerFrame
      << ", 30fps=" << seg1BitsPerFrame << ")";
  EXPECT_LE(ratioSeg2ToSeg1, 2.25)
      << "15 fps frame bits exceeded expected ~2x ratio vs 30 fps (ratio="
      << ratioSeg2ToSeg1 << ", 15fps=" << seg2BitsPerFrame
      << ", 30fps=" << seg1BitsPerFrame << ")";

  // Segment 3 (frames 105..194 back at 30 fps): full segment and early
  // adaptation window (frames 110..139).
  const double seg3BitsPerFrame = avgBitsPerFrame(seg2End, kDynFpsTotalFrames);
  const double seg3BitrateBps = seg3BitsPerFrame * static_cast<double>(kFpsHigh);
  EXPECT_GE(seg3BitrateBps, kTargetBitrateBps * 0.90)
      << "Segment 3 (30 fps) bitrate undershot target: " << seg3BitrateBps
      << " bps (avg bits/frame=" << seg3BitsPerFrame << ")";
  EXPECT_LE(seg3BitrateBps, kTargetBitrateBps * 1.10)
      << "Segment 3 (30 fps) bitrate overshot target: " << seg3BitrateBps
      << " bps (avg bits/frame=" << seg3BitsPerFrame << ")";

  const double seg3EarlyBitrateBps =
      avgBitsPerFrame(seg2End + 5, seg2End + 35) * static_cast<double>(kFpsHigh);
  EXPECT_GE(seg3EarlyBitrateBps, kTargetBitrateBps * 0.85)
      << "Segment 3 early window (frames 110..139) undershot after returning "
         "to 30 fps: "
      << seg3EarlyBitrateBps << " bps";
  EXPECT_LE(seg3EarlyBitrateBps, kTargetBitrateBps * 1.15)
      << "Segment 3 early window (frames 110..139) failed to adapt back to "
         "30 fps: "
      << seg3EarlyBitrateBps << " bps";

  const double ratioSeg2ToSeg3 = seg2BitsPerFrame / seg3BitsPerFrame;
  EXPECT_GE(ratioSeg2ToSeg3, 1.75)
      << "30 fps Segment 3 frame bits did not halve vs 15 fps Segment 2 "
         "(ratio="
      << ratioSeg2ToSeg3 << ")";
  EXPECT_LE(ratioSeg2ToSeg3, 2.25)
      << "30 fps Segment 3 frame bits diverged from ~0.5x of 15 fps Segment 2 "
         "(ratio="
      << ratioSeg2ToSeg3 << ")";

  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(),
                                      cores);
}

INSTANTIATE_TEST_SUITE_P(RateControlDynamic, EncRcDynamicFpsCoresTest,
                         ::testing::Values(1, 2), coreCountParamName);

// Validates mid-stream QP bounds enforcement and state preservation in
// CBR_NLDRC mode (b/597839152):
//   - Encode 30 steady-state frames at 1500 kbps / 30 fps (QP settles ~30..33)
//   - Frame 30: narrow bounds upward to [36, 40] -> enters within <= 2 frames
//   - Frame 50: widen bounds to [10, 51] (init_qp=25) -> QP must not collapse
//               to 25 (au1_prev_frm_qp must not be clobbered)
//   - Frame 70: narrow bounds downward to [20, 24] -> enters within <= 2 frames
//   - Frame 90: widen bounds to [10, 51] (init_qp=42) -> QP must not jump up
//               to 42 (au1_prev_frm_qp must not be clobbered)
TEST_F(EncRcDynamicParamsTest, MidStreamQpBoundsCbr) {
  constexpr size_t kPhase1End = 30;
  constexpr size_t kPhase2End = 50;
  constexpr size_t kPhase3End = 70;
  constexpr size_t kPhase4End = 90;
  constexpr size_t kPhase5End = 105;
  constexpr size_t kMaxLatencyFrames = 2;

  ScopedTempFile outBitstream("rc_midstream_qp_bounds_cbr", ".h264");
  ScopedTempFile reconMd5("rc_midstream_qp_bounds_cbr_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kPhase5End))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(kFps * 1000, 1000)
                        .setBitrate(kBitrateBps)
                        .setRcMode(RcMode::cbrNonLowDelay)
                        .setVbvParams(kInitialVbvDelayMs, kInitialVbvSizeBits)
                        .setFrameQp(26)
                        .setQpRange(4, 51)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(1);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr) << "Failed to build EncHelper";
  ASSERT_TRUE(helper->encodeHeader()) << "Failed to encode header";

  // Phase 1: steady state with wide bounds [4, 51].
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, 0, kPhase1End));

  // Phase 2: narrow QP bounds upward to [36, 40].
  ASSERT_TRUE(helper->setQp(36, 36, 40))
      << "Mid-stream setQp(36, 36, 40) failed";
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, kPhase1End, kPhase2End));

  // Phase 3: widen QP bounds to [10, 51] while passing init_qp = 25.
  ASSERT_TRUE(helper->setQp(25, 10, 51))
      << "Mid-stream setQp(25, 10, 51) failed";
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, kPhase2End, kPhase3End));

  // Phase 4: narrow QP bounds downward to [20, 24].
  ASSERT_TRUE(helper->setQp(24, 20, 24))
      << "Mid-stream setQp(24, 20, 24) failed";
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, kPhase3End, kPhase4End));

  // Phase 5: widen QP bounds to [10, 51] while passing init_qp = 42.
  ASSERT_TRUE(helper->setQp(42, 10, 51))
      << "Mid-stream setQp(42, 10, 51) failed";
  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, kPhase4End, kPhase5End));

  ASSERT_TRUE(helper->finishEncoding()) << "Failed to finish encoding";

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kPhase5End);

  // No unrequested I/IDR frames.
  EXPECT_EQ(frames[0].frameType, FrameType::idr);
  for (size_t i = 1; i < kPhase5End; ++i) {
    EXPECT_EQ(frames[i].frameType, FrameType::p)
        << "Expected P-frame at index " << i;
  }

  // Phase 2 check: QP must enter [36, 40] within <= 2 frames and remain inside.
  for (size_t i = kPhase1End + kMaxLatencyFrames; i < kPhase2End; ++i) {
    EXPECT_GE(frames[i].avgQp, 36u)
        << "QP failed to reach lower bound 36 within <= 2 frames at frame "
        << i;
    EXPECT_LE(frames[i].avgQp, 40u)
        << "QP exceeded upper bound 40 at frame " << i;
  }

  // Phase 3 check: widening to [10, 51] with init_qp=25 must NOT clobber
  // au1_prev_frm_qp down to 25.
  const int32_t qpBeforeWidenLow =
      static_cast<int32_t>(frames[kPhase2End - 1].avgQp);
  EXPECT_GE(static_cast<int32_t>(frames[kPhase2End].avgQp),
            qpBeforeWidenLow - 4)
      << "Widening QP bounds with init_qp=25 clobbered converged QP at frame "
      << kPhase2End << ": qp=" << frames[kPhase2End].avgQp
      << ", prevQp=" << qpBeforeWidenLow;
  EXPECT_GT(frames[kPhase2End].avgQp, 28u)
      << "QP collapsed toward init_qp=25 at frame " << kPhase2End
      << ": qp=" << frames[kPhase2End].avgQp;

  // Phase 4 check: QP must enter [20, 24] within <= 2 frames and remain inside.
  for (size_t i = kPhase3End + kMaxLatencyFrames; i < kPhase4End; ++i) {
    EXPECT_GE(frames[i].avgQp, 20u)
        << "QP fell below lower bound 20 at frame " << i;
    EXPECT_LE(frames[i].avgQp, 24u)
        << "QP failed to reach upper bound 24 within <= 2 frames at frame "
        << i;
  }

  // Phase 5 check: widening to [10, 51] with init_qp=42 must NOT clobber
  // au1_prev_frm_qp up to 42.
  const int32_t qpBeforeWidenHigh =
      static_cast<int32_t>(frames[kPhase4End - 1].avgQp);
  EXPECT_LE(static_cast<int32_t>(frames[kPhase4End].avgQp),
            qpBeforeWidenHigh + 4)
      << "Widening QP bounds with init_qp=42 clobbered converged QP at frame "
      << kPhase4End << ": qp=" << frames[kPhase4End].avgQp
      << ", prevQp=" << qpBeforeWidenHigh;
  EXPECT_LT(frames[kPhase4End].avgQp, 34u)
      << "QP jumped toward init_qp=42 at frame " << kPhase4End
      << ": qp=" << frames[kPhase4End].avgQp;

  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(), 1);
}

// Validates that mid-stream IVE_CMD_CTL_SET_QP continues to immediately update
// coded QP in CONST_QP (RcMode::none) mode (b/597839152), and that u4_avg_qp
// reports exact QP on coded frames and 0 when output_present == 0 (b/597839876).
TEST_F(EncRcDynamicParamsTest, MidStreamQpChangeConstQp) {
  constexpr size_t kFramesBefore = 15;
  constexpr size_t kTotalConstQpFrames = 30;
  constexpr uint32_t kInitialQp = 26;
  constexpr uint32_t kUpdatedQp = 36;

  ScopedTempFile outBitstream("rc_midstream_qp_constqp", ".h264");
  ScopedTempFile reconMd5("rc_midstream_qp_constqp_md5", ".txt");

  auto encBuilder = EncHelper::Builder()
                        .setYuvSource(YuvSource::createSynthetic(
                            kWidth, kHeight, kTotalConstQpFrames))
                        .setOutFilePath(outBitstream.path())
                        .setOutputReconMd5Path(reconMd5.path())
                        .setFormat(Format::yuv420p)
                        .setResolution(kWidth, kHeight)
                        .setFrameRate(kFps * 1000, 1000)
                        .setRcMode(RcMode::none)
                        .setFrameQp(kInitialQp)
                        .setQpRange(4, 51)
                        .setGopParameters(kGopInterval, kGopInterval, 0)
                        .setCores(1);

  std::unique_ptr<EncHelper> helper = encBuilder.build();
  ASSERT_NE(helper, nullptr);
  ASSERT_TRUE(helper->encodeHeader());

  ASSERT_NO_FATAL_FAILURE(encodeFrameRange(*helper, 0, kFramesBefore));

  ASSERT_TRUE(helper->setQp(kUpdatedQp, 4, 51));

  ASSERT_NO_FATAL_FAILURE(
      encodeFrameRange(*helper, kFramesBefore, kTotalConstQpFrames));

  // Verify u4_avg_qp == 0 when output_present == 0 during flush.
  EncHelper::FrameInfo flushInfo;
  ASSERT_TRUE(helper->encodeFrame(flushInfo, /*noInput=*/true));
  EXPECT_FALSE(flushInfo.outputPresent);
  EXPECT_EQ(flushInfo.avgQp, 0u);

  ASSERT_TRUE(helper->finishEncoding());

  const auto& frames = helper->encodedFrames();
  ASSERT_EQ(frames.size(), kTotalConstQpFrames);

  for (size_t i = 0; i < kFramesBefore; ++i) {
    EXPECT_EQ(frames[i].avgQp, kInitialQp)
        << "Expected constant QP " << kInitialQp << " at frame " << i;
  }
  for (size_t i = kFramesBefore; i < kTotalConstQpFrames; ++i) {
    EXPECT_EQ(frames[i].avgQp, kUpdatedQp)
        << "Expected updated constant QP " << kUpdatedQp << " at frame " << i;
  }

  verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(), 1);
}

struct InitVbvTestCase {
  size_t width;
  size_t height;
  size_t fps;
  size_t bitrateBps;
};

std::string initVbvParamName(
    const ::testing::TestParamInfo<InitVbvTestCase>& info) {
  return std::to_string(info.param.width) + "x" +
         std::to_string(info.param.height) + "_" +
         std::to_string(info.param.fps) + "Fps";
}

class EncRcCbrInitVbvTest
    : public EncRcVbvTest,
      public ::testing::WithParamInterface<InitVbvTestCase> {};

// Validates CBR (CBR_NLDRC) on complex 640x360 and 1280x720 clips (150 frames)
// at 15 fps and 30 fps across (B, D) = (300, 150), (500, 100), and (500, 500)
// ms, setting u4_vbv_buffer_delay = B, u4_vbv_buf_size = B * R / 1000, and
// u4_init_vbv_fullness = (B - D) * R / 1000.
// Verifies with the B0-seeded leaky bucket:
//   (a) frame_bits[0] <= D * R / 1000 and max(b[n]) * 1000 / R <= B across all
//       frames
//   (b) Frame-0 bits for (500, 100) are strictly smaller than for (500, 500)
//       with strictly higher Frame-0 QP
//   (c) steady-state (n >= fps) max(b[n]) * 1000 / R <= max(300, 2000 / fps) ms
//   (d) steady-state (n >= fps) mean(b[n]) * 1000 / R <= max(150, 1500 / fps) ms
TEST_P(EncRcCbrInitVbvTest, CbrInitVbvFullnessAndSteadyState) {
  constexpr size_t kNumFrames = 150;
  struct BdConfig {
    size_t bMs;
    size_t dMs;
  };
  constexpr BdConfig kConfigs[] = {
      {300, 150},
      {500, 100},
      {500, 500},
  };

  const InitVbvTestCase tc = GetParam();
  const size_t steadyStart = tc.fps;
  const double maxSteadyCeilingMs =
      std::max(300.0, 2000.0 / static_cast<double>(tc.fps));
  const double meanSteadyCeilingMs =
      std::max(150.0, 1500.0 / static_cast<double>(tc.fps));

  struct RunSummary {
    size_t frame0Bits = 0;
    uint32_t frame0Qp = 0;
  };
  RunSummary summary500_100;
  RunSummary summary500_500;

  for (const BdConfig& cfg : kConfigs) {
    const size_t vbvSizeBits = vbvBitsForMs(tc.bitrateBps, cfg.bMs);
    const size_t initFullnessBits =
        vbvBitsForMs(tc.bitrateBps, cfg.bMs - cfg.dMs);
    const size_t frame0BudgetBits = vbvBitsForMs(tc.bitrateBps, cfg.dMs);

    const std::string tag = "avc_rc_cbr_initvbv_" + std::to_string(tc.width) +
                            "x" + std::to_string(tc.height) + "_" +
                            std::to_string(tc.fps) + "fps_B" +
                            std::to_string(cfg.bMs) + "_D" +
                            std::to_string(cfg.dMs);
    ScopedTempFile outBitstream(tag, ".h264");
    ScopedTempFile reconMd5(tag + "_md5", ".txt");

    auto encBuilder = EncHelper::Builder()
                          .setYuvSource(YuvSource::createSynthetic(
                              tc.width, tc.height, kNumFrames))
                          .setOutFilePath(outBitstream.path())
                          .setOutputReconMd5Path(reconMd5.path())
                          .setFormat(Format::yuv420p)
                          .setResolution(tc.width, tc.height)
                          .setFrameRate(tc.fps * 1000, 1000)
                          .setBitrate(tc.bitrateBps)
                          .setRcMode(RcMode::cbrNonLowDelay)
                          .setVbvParams(cfg.bMs, vbvSizeBits, initFullnessBits)
                          .setGopParameters(kGopInterval, kGopInterval, 0)
                          .setCores(1);

    std::unique_ptr<EncHelper> helper = encBuilder.build();
    ASSERT_NE(helper, nullptr) << "Failed to build EncHelper for " << tag;
    ASSERT_TRUE(helper->encodeFile()) << "Encoding failed for " << tag;

    const auto& frames = helper->encodedFrames();
    ASSERT_EQ(frames.size(), kNumFrames) << "Unexpected frame count for " << tag;
    EXPECT_EQ(frames[0].frameType, FrameType::idr)
        << "Frame 0 must be IDR for " << tag;
    for (size_t i = 0; i < kNumFrames; ++i) {
      EXPECT_GT(frames[i].outputBytes, 0u)
          << "Empty output at frame " << i << " for " << tag;
      EXPECT_GE(frames[i].avgQp, 1u)
          << "Invalid avgQp at frame " << i << " for " << tag;
      EXPECT_LE(frames[i].avgQp, 51u)
          << "Invalid avgQp at frame " << i << " for " << tag;
      if (i > 0) {
        EXPECT_EQ(frames[i].frameType, FrameType::p)
            << "Expected P-frame at index " << i << " for " << tag;
      }
    }

    const size_t frame0Bits = frames[0].outputBytes * 8;
    const uint32_t frame0Qp = frames[0].avgQp;

    if (cfg.bMs == 500 && cfg.dMs == 100) {
      summary500_100 = {frame0Bits, frame0Qp};
    } else if (cfg.bMs == 500 && cfg.dMs == 500) {
      summary500_500 = {frame0Bits, frame0Qp};
    }

    LeakyBucketTrace lb = simulateLeakyBucket(
        frames, static_cast<double>(tc.bitrateBps), static_cast<double>(tc.fps),
        static_cast<double>(initFullnessBits));

    double maxAllBits = 0.0;
    size_t maxAllIdx = 0;
    for (size_t i = 0; i < kNumFrames; ++i) {
      if (lb.peakFullnessBits[i] > maxAllBits) {
        maxAllBits = lb.peakFullnessBits[i];
        maxAllIdx = i;
      }
    }
    double maxSteadyBits = 0.0;
    size_t maxSteadyIdx = steadyStart;
    double sumSteadyBits = 0.0;
    for (size_t i = steadyStart; i < kNumFrames; ++i) {
      if (lb.peakFullnessBits[i] > maxSteadyBits) {
        maxSteadyBits = lb.peakFullnessBits[i];
        maxSteadyIdx = i;
      }
      sumSteadyBits += lb.peakFullnessBits[i];
    }
    const double meanSteadyBits =
        sumSteadyBits / static_cast<double>(kNumFrames - steadyStart);

    const double maxAllMs =
        (maxAllBits * 1000.0) / static_cast<double>(tc.bitrateBps);
    const double maxSteadyMs =
        (maxSteadyBits * 1000.0) / static_cast<double>(tc.bitrateBps);
    const double meanSteadyMs =
        (meanSteadyBits * 1000.0) / static_cast<double>(tc.bitrateBps);

    // (a) Frame-0 bits must fit within D * R / 1000, and seeded bucket must
    // never overflow B across the full clip.
    EXPECT_LE(frame0Bits, frame0BudgetBits)
        << tag << ": frame_bits[0]=" << frame0Bits
        << " exceeded D*R/1000=" << frame0BudgetBits
        << " (frame0Qp=" << frame0Qp << ")";
    EXPECT_LE(maxAllMs, static_cast<double>(cfg.bMs))
        << tag << ": max(b[n])=" << maxAllMs << " ms at frame " << maxAllIdx
        << " (qp=" << frames[maxAllIdx].avgQp << ") exceeded B=" << cfg.bMs
        << " ms";

    // (c) Steady-state max fullness bound.
    EXPECT_LE(maxSteadyMs, maxSteadyCeilingMs)
        << tag << ": steady-state max(b[n])=" << maxSteadyMs << " ms at frame "
        << maxSteadyIdx << " (qp=" << frames[maxSteadyIdx].avgQp
        << ", f0Bits=" << frame0Bits << ", f0Qp=" << frame0Qp
        << ", f1Bits=" << (frames[1].outputBytes * 8)
        << ", f1Qp=" << frames[1].avgQp << ") exceeded " << maxSteadyCeilingMs
        << " ms";

    // (d) Steady-state mean fullness bound.
    EXPECT_LE(meanSteadyMs, meanSteadyCeilingMs)
        << tag << ": steady-state mean(b[n])=" << meanSteadyMs
        << " ms (maxSteady=" << maxSteadyMs << " ms at frame " << maxSteadyIdx
        << ", b[steadyStart]="
        << ((lb.peakFullnessBits[steadyStart] * 1000.0) /
            static_cast<double>(tc.bitrateBps))
        << " ms, b[last]="
        << ((lb.peakFullnessBits[kNumFrames - 1] * 1000.0) /
            static_cast<double>(tc.bitrateBps))
        << " ms, f0Bits=" << frame0Bits << ", f0Qp=" << frame0Qp
        << ", qp[last]=" << frames[kNumFrames - 1].avgQp << ") exceeded "
        << meanSteadyCeilingMs << " ms";

    verifyBitstreamDecodesMatchingRecon(outBitstream.path(), reconMd5.path(),
                                        1);
  }

  // (b) Frame-0 bits for (500, 100) must be strictly smaller than for
  // (500, 500), with strictly higher Frame-0 QP.
  EXPECT_LT(summary500_100.frame0Bits, summary500_500.frame0Bits)
      << tc.width << "x" << tc.height << "@" << tc.fps
      << "fps: expected Frame-0 bits for (500,100) ("
      << summary500_100.frame0Bits << ") < (500,500) ("
      << summary500_500.frame0Bits << ")";
  EXPECT_GT(summary500_100.frame0Qp, summary500_500.frame0Qp)
      << tc.width << "x" << tc.height << "@" << tc.fps
      << "fps: expected Frame-0 QP for (500,100) (" << summary500_100.frame0Qp
      << ") > (500,500) (" << summary500_500.frame0Qp << ")";
}

INSTANTIATE_TEST_SUITE_P(
    RateControlCbrInitVbv, EncRcCbrInitVbvTest,
    ::testing::Values(InitVbvTestCase{640, 360, 15, 1000000},
                      InitVbvTestCase{640, 360, 30, 1000000},
                      InitVbvTestCase{1280, 720, 15, 2500000},
                      InitVbvTestCase{1280, 720, 30, 2500000}),
    initVbvParamName);

}  // namespace
}  // namespace test
}  // namespace libavc
