/**
 * @file tests/unit/test_video.cpp
 * @brief Test src/video.*.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

// ffmpeg includes
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

// local includes
#include <src/config.h>
#include <src/video.h>

#ifdef _WIN32
  // platform includes
  #include <dxgi.h>
  #include <winerror.h>

namespace platf::dxgi {
  bool accept_duplication_test_status(HRESULT status, bool enumeration_only);
}  // namespace platf::dxgi
#endif

using namespace std::literals;

struct EncoderTest: PlatformTestSuite, testing::WithParamInterface<video::encoder_t *> {
  void SetUp() override {
    BaseTest::SetUp();
    auto &encoder = *GetParam();
    if (!video::validate_encoder(encoder, false)) {
      // Encoder failed validation,
      // if it's software - fail, otherwise skip
      if (encoder.name == "software") {
        FAIL() << "Software encoder not available";
      } else {
        GTEST_SKIP() << "Encoder not available";
      }
    }
  }
};

INSTANTIATE_TEST_SUITE_P(
  EncoderVariants,
  EncoderTest,
  testing::Values(
#if !defined(__APPLE__)
    &video::nvenc,
#endif
#ifdef _WIN32
    &video::amdvce,
    &video::quicksync,
#endif
#if defined(__linux__) || defined(__FreeBSD__)
    &video::vaapi,
#endif
#ifdef __APPLE__
    &video::videotoolbox,
#endif
    &video::software
  ),
  [](const auto &info) {
    return std::string(info.param->name);
  }
);

#if !defined(_WIN32) && !defined(__APPLE__)
TEST(NvencAvcodecOptionsTest, UsesVersionStablePresetAndSpatialAqNames) {
  const std::array codecs {
    &video::nvenc.av1,
    &video::nvenc.hevc,
    &video::nvenc.h264,
  };

  for (const auto *codec : codecs) {
    const auto preset = std::ranges::find(codec->common_options, "preset"sv, &video::encoder_t::option_t::name);
    ASSERT_NE(codec->common_options.end(), preset);
    ASSERT_TRUE(std::holds_alternative<std::string *>(preset->value));
    EXPECT_EQ(&config::video.nv_legacy.preset, std::get<std::string *>(preset->value));

    const auto spatial_aq = std::ranges::find(codec->common_options, "spatial-aq"sv, &video::encoder_t::option_t::name);
    ASSERT_NE(codec->common_options.end(), spatial_aq);
    ASSERT_TRUE(std::holds_alternative<int *>(spatial_aq->value));
    EXPECT_EQ(&config::video.nv_legacy.spatial_aq, std::get<int *>(spatial_aq->value));

    EXPECT_EQ(
      codec->common_options.end(),
      std::ranges::find(codec->common_options, "aq"sv, &video::encoder_t::option_t::name)
    );
  }
}
#endif

TEST_P(EncoderTest, ValidateEncoder) {
  // todo:: test something besides fixture setup
}

/**
 * @brief Parameterized coverage for effective H.264 profile selection.
 */
struct H264ProfileTest: testing::TestWithParam<std::tuple<std::string_view, video::amf::coder_e, int, int>> {};

TEST_P(H264ProfileTest, SelectProfile) {
  const auto &[encoder_name, coder, chroma_sampling_type, expected_profile] = GetParam();
  video::config_t config {};
  config.chromaSamplingType = chroma_sampling_type;

  EXPECT_EQ(expected_profile, video::select_h264_profile(encoder_name, config, std::to_underlying(coder)));
}

INSTANTIATE_TEST_SUITE_P(
  H264ProfileTests,
  H264ProfileTest,
  testing::Values(
    std::make_tuple("h264_amf"sv, video::amf::coder_e::auto_, 0, AV_PROFILE_H264_HIGH),
    std::make_tuple("h264_amf"sv, video::amf::coder_e::cabac, 0, AV_PROFILE_H264_HIGH),
    std::make_tuple("h264_amf"sv, video::amf::coder_e::cavlc, 0, AV_PROFILE_H264_CONSTRAINED_BASELINE),
    std::make_tuple("h264_amf"sv, video::amf::coder_e::cavlc, 1, AV_PROFILE_H264_HIGH_444_PREDICTIVE),
    std::make_tuple("h264_nvenc"sv, video::amf::coder_e::cavlc, 0, AV_PROFILE_H264_HIGH)
  )
);

/**
 * @brief Parameterized coverage for resolving requested dynamic range against encoder capabilities.
 */
struct DynamicRangeTest: testing::TestWithParam<std::tuple<int, int, int, bool, bool, int>> {};

TEST_P(DynamicRangeTest, Resolve) {
  const auto &[video_format, chroma_sampling_type, requested_dynamic_range, supports_hdr, supports_hdr_yuv444, expected_dynamic_range] = GetParam();

  video::encoder_t encoder {
    "test"sv,
    {},
    {},
    {},
    {},
    0,
  };
  encoder.h264.name = "h264_test";
  encoder.hevc.name = "hevc_test";
  encoder.av1.name = "av1_test";

  video::config_t config {};
  config.videoFormat = video_format;
  config.dynamicRange = requested_dynamic_range;
  config.chromaSamplingType = chroma_sampling_type;

  auto *codec = &encoder.h264;
  if (video_format == 1) {
    codec = &encoder.hevc;
  } else if (video_format == 2) {
    codec = &encoder.av1;
  }
  (*codec)[video::encoder_t::DYNAMIC_RANGE] = supports_hdr;
  (*codec)[video::encoder_t::DYNAMIC_RANGE_YUV444] = supports_hdr_yuv444;

  const auto effective_config = video::resolve_dynamic_range(encoder, config);

  EXPECT_EQ(expected_dynamic_range, effective_config.dynamicRange);
  EXPECT_EQ(requested_dynamic_range, config.dynamicRange);
  EXPECT_EQ(video_format, effective_config.videoFormat);
  EXPECT_EQ(chroma_sampling_type, effective_config.chromaSamplingType);
}

INSTANTIATE_TEST_SUITE_P(
  DynamicRangeTests,
  DynamicRangeTest,
  testing::Values(
    std::make_tuple(0, 0, 1, false, true, 0),
    std::make_tuple(1, 0, 1, false, true, 0),
    std::make_tuple(1, 0, 1, true, false, 1),
    std::make_tuple(2, 1, 1, true, false, 0),
    std::make_tuple(2, 1, 1, false, true, 1),
    std::make_tuple(1, 0, 0, false, false, 0)
  )
);

#ifdef _WIN32
TEST(AmfH264OptionsTest, CoderUsesConfiguredValue) {
  const auto coder_option = std::ranges::find(video::amdvce.h264.common_options, "coder"sv, &video::encoder_t::option_t::name);

  ASSERT_NE(video::amdvce.h264.common_options.end(), coder_option);
  ASSERT_TRUE(std::holds_alternative<int *>(coder_option->value));
  EXPECT_EQ(&config::video.amd.amd_coder, std::get<int *>(coder_option->value));
}

/**
 * @brief Parameterized coverage for the AMF maximum access-unit-size option mappings.
 */
struct AmfMaxAuSizeOptionsTest: testing::TestWithParam<std::tuple<const video::encoder_t::codec_t *, bool>> {};

TEST_P(AmfMaxAuSizeOptionsTest, UsesConfiguredValueForSupportedCodecsOnly) {
  const auto &[codec, supported] = GetParam();
  const auto option = std::ranges::find(codec->common_options, "max_au_size"sv, &video::encoder_t::option_t::name);

  if (!supported) {
    EXPECT_EQ(codec->common_options.end(), option);
    return;
  }

  ASSERT_NE(codec->common_options.end(), option);
  ASSERT_TRUE(std::holds_alternative<std::optional<int> *>(option->value));
  EXPECT_EQ(&config::video.amd.amd_max_au_size, std::get<std::optional<int> *>(option->value));
}

INSTANTIATE_TEST_SUITE_P(
  AmfCodecOptions,
  AmfMaxAuSizeOptionsTest,
  testing::Values(
    std::make_tuple(&video::amdvce.h264, true),
    std::make_tuple(&video::amdvce.hevc, true),
    std::make_tuple(&video::amdvce.av1, false)
  )
);
#endif

using AmfMaxAuSizeConfigParam = std::tuple<std::string_view, std::optional<int>>;

/**
 * @brief Parameterized coverage for parsing and validating the AMF maximum access-unit size.
 */
struct AmfMaxAuSizeConfigTest: BaseTest, testing::WithParamInterface<AmfMaxAuSizeConfigParam> {
  void SetUp() override {
    BaseTest::SetUp();
    config::video.amd.amd_max_au_size.reset();
    config::stream.file_apps = SUNSHINE_SOURCE_DIR "/tests/unit/test_video.cpp";
  }

  void TearDown() override {
    config::video = original_video;
    config::audio = original_audio;
    config::stream = original_stream;
    config::nvhttp = original_nvhttp;
    config::input = original_input;
    config::sunshine = original_sunshine;
    config::modified_config_settings = original_modified_config_settings;
    BaseTest::TearDown();
  }

  config::video_t original_video {config::video};  ///< Video configuration restored after each parameterized test.
  config::audio_t original_audio {config::audio};  ///< Audio configuration restored after each parameterized test.
  config::stream_t original_stream {config::stream};  ///< Stream configuration restored after each parameterized test.
  config::nvhttp_t original_nvhttp {config::nvhttp};  ///< HTTP configuration restored after each parameterized test.
  config::input_t original_input {config::input};  ///< Input configuration restored after each parameterized test.
  config::sunshine_t original_sunshine {config::sunshine};  ///< Core configuration restored after each parameterized test.
  decltype(config::modified_config_settings) original_modified_config_settings {config::modified_config_settings};  ///< Modified settings restored after each parameterized test.
};

TEST_P(AmfMaxAuSizeConfigTest, AcceptsOnlyFfmpegSupportedRange) {
  const auto &[setting, expected] = GetParam();
  config::apply_config_for_test(setting);

  EXPECT_EQ(expected, config::video.amd.amd_max_au_size);
}

INSTANTIATE_TEST_SUITE_P(
  AmfMaxAuSizeValues,
  AmfMaxAuSizeConfigTest,
  testing::Values(
    AmfMaxAuSizeConfigParam {""sv, std::nullopt},
    AmfMaxAuSizeConfigParam {"amd_max_au_size = -2\n"sv, std::nullopt},
    AmfMaxAuSizeConfigParam {"amd_max_au_size = -1\n"sv, -1},
    AmfMaxAuSizeConfigParam {"amd_max_au_size = 0\n"sv, 0},
    AmfMaxAuSizeConfigParam {"amd_max_au_size = 800000\n"sv, 800000},
    AmfMaxAuSizeConfigParam {"amd_max_au_size = 2147483647\n"sv, std::numeric_limits<int>::max()}
  )
);

struct FramerateX100Test: BaseTest, testing::WithParamInterface<std::tuple<std::int32_t, AVRational>> {};

TEST_P(FramerateX100Test, Run) {
  const auto &[x100, expected] = GetParam();
  auto res = video::framerateX100_to_rational(x100);
  ASSERT_EQ(0, av_cmp_q(res, expected)) << "expected "
                                        << expected.num << "/" << expected.den
                                        << ", got "
                                        << res.num << "/" << res.den;
}

INSTANTIATE_TEST_SUITE_P(
  FramerateX100Tests,
  FramerateX100Test,
  testing::Values(
    std::make_tuple(2397, AVRational {24000, 1001}),
    std::make_tuple(2398, AVRational {24000, 1001}),
    std::make_tuple(2500, AVRational {25, 1}),
    std::make_tuple(2997, AVRational {30000, 1001}),
    std::make_tuple(3000, AVRational {30, 1}),
    std::make_tuple(5994, AVRational {60000, 1001}),
    std::make_tuple(6000, AVRational {60, 1}),
    std::make_tuple(11988, AVRational {120000, 1001}),
    std::make_tuple(23976, AVRational {240000, 1001}),  // future NTSC 240hz?
    std::make_tuple(9498, AVRational {4749, 50})  // from my LG 27GN950
  )
);

struct FramerateToRationalTest: testing::TestWithParam<std::tuple<int, int, AVRational>> {};

TEST_P(FramerateToRationalTest, Run) {
  const auto &[framerate, framerateX100, expected] = GetParam();
  video::config_t config {};
  config.framerate = framerate;
  config.framerateX100 = framerateX100;
  auto res = video::framerate_to_rational(config);
  ASSERT_EQ(0, av_cmp_q(res, expected)) << "expected "
                                        << expected.num << "/" << expected.den
                                        << ", got "
                                        << res.num << "/" << res.den;
}

INSTANTIATE_TEST_SUITE_P(
  FramerateToRationalTests,
  FramerateToRationalTest,
  testing::Values(
    std::make_tuple(60, 0, AVRational {60, 1}),  // no X100 value, fall back to integer framerate
    std::make_tuple(60, 5994, AVRational {60000, 1001}),
    std::make_tuple(120, 11988, AVRational {120000, 1001}),
    std::make_tuple(24, 2398, AVRational {24000, 1001})
  )
);

struct CaptureFrameIntervalTest: testing::TestWithParam<std::tuple<int, int, std::chrono::nanoseconds>> {};

TEST_P(CaptureFrameIntervalTest, Run) {
  const auto &[framerate, framerateX100, expected] = GetParam();
  video::config_t config {};
  config.framerate = framerate;
  config.framerateX100 = framerateX100;
  ASSERT_EQ(expected, video::capture_frame_interval(config));
}

INSTANTIATE_TEST_SUITE_P(
  CaptureFrameIntervalTests,
  CaptureFrameIntervalTest,
  testing::Values(
    std::make_tuple(60, 0, std::chrono::nanoseconds {16666666}),
    std::make_tuple(60, 5994, std::chrono::nanoseconds {16683333}),  // 1e9 * 1001 / 60000
    std::make_tuple(120, 11988, std::chrono::nanoseconds {8341666})  // 1e9 * 1001 / 120000
  )
);

/**
 * @brief Software encoder converts BGR0 and NV12 frames, including padded strides and
 *        backends that don't report the pixel pitch.
 */
TEST(SoftwareEncoderConversion, Bgr0AndNv12) {
  constexpr int w = 320;
  constexpr int h = 240;

  AVFrame *frame = av_frame_alloc();
  ASSERT_NE(frame, nullptr);
  frame->width = w;
  frame->height = h;
  frame->format = AV_PIX_FMT_YUV420P;

  video::avcodec_software_encode_device_t device;
  ASSERT_EQ(device.init(w, h, frame, AV_PIX_FMT_YUV420P, false), 0);
  // set_frame() takes ownership of the frame; the device frees it on destruction.
  ASSERT_EQ(device.set_frame(frame, nullptr), 0);

  // BGR0 frame (4 bytes per pixel) -- the classic KMS/DMABUF capture layout.
  std::vector<uint8_t> bgr0_buffer(static_cast<size_t>(w) * h * 4);
  platf::img_t bgr0_img {};
  bgr0_img.data = bgr0_buffer.data();
  bgr0_img.width = w;
  bgr0_img.height = h;
  bgr0_img.row_pitch = w * 4;
  bgr0_img.pixel_pitch = 4;
  EXPECT_EQ(device.convert(bgr0_img), 0);

  // NV12 frame (1 byte per pixel row pitch, Y plane + interleaved UV) -- the
  // layout delivered by PipeWire-based captures (KWin screencast / portal).
  std::vector<uint8_t> nv12_buffer(static_cast<size_t>(w) * h + static_cast<size_t>(w) * h / 2);
  platf::img_t nv12_img {};
  nv12_img.data = nv12_buffer.data();
  nv12_img.width = w;
  nv12_img.height = h;
  nv12_img.row_pitch = w;
  nv12_img.pixel_pitch = 1;
  EXPECT_EQ(device.convert(nv12_img), 0);

  // Padded-stride NV12 (alignment padding) -- the case the old row_pitch ==
  // width heuristic misdetected as BGR0, causing out-of-bounds reads.
  constexpr int padded_stride = w + 32;
  std::vector<uint8_t> padded_nv12_buffer(static_cast<size_t>(padded_stride) * h + static_cast<size_t>(padded_stride) * h / 2);
  platf::img_t padded_nv12_img {};
  padded_nv12_img.data = padded_nv12_buffer.data();
  padded_nv12_img.width = w;
  padded_nv12_img.height = h;
  padded_nv12_img.row_pitch = padded_stride;
  padded_nv12_img.pixel_pitch = 1;
  EXPECT_EQ(device.convert(padded_nv12_img), 0);

  // Capture backends that don't report pixel_pitch fall back to deriving it
  // from the row pitch (1 byte per pixel = NV12, 4 = BGR0).
  platf::img_t fallback_bgr0_img {};
  fallback_bgr0_img.data = bgr0_buffer.data();
  fallback_bgr0_img.width = w;
  fallback_bgr0_img.height = h;
  fallback_bgr0_img.row_pitch = w * 4;
  EXPECT_EQ(device.convert(fallback_bgr0_img), 0);

  platf::img_t fallback_nv12_img {};
  fallback_nv12_img.data = nv12_buffer.data();
  fallback_nv12_img.width = w;
  fallback_nv12_img.height = h;
  fallback_nv12_img.row_pitch = w;
  EXPECT_EQ(device.convert(fallback_nv12_img), 0);
}

TEST(VideoRefreshDisplaysTest, FollowsConfiguredDisplayAcrossGdiRenameAndReuse) {
  std::vector<std::string> displays;
  int index = -1;
  bool following = false;
  bool waiting = false;

  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY3)", R"(\\.\DISPLAY10)"};
    },
    []() {
      return std::string {R"(\\.\DISPLAY10)"};
    }
  ));
  EXPECT_EQ(index, 1);
  EXPECT_TRUE(following);
  EXPECT_FALSE(waiting);

  // Even when another display inherits the old GDI name, follow the remapped output_name.
  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY3)", R"(\\.\DISPLAY10)", R"(\\.\DISPLAY13)"};
    },
    []() {
      return std::string {R"(\\.\DISPLAY13)"};
    }
  ));
  EXPECT_EQ(index, 2);
  EXPECT_EQ(displays[index], R"(\\.\DISPLAY13)");
  EXPECT_TRUE(following);
  EXPECT_FALSE(waiting);
}

TEST(VideoRefreshDisplaysTest, WaitsWithoutIndexZeroFallbackWhenConfiguredDisplayUnavailable) {
  std::vector<std::string> displays;
  int index = -1;
  bool following = false;
  bool waiting = false;

  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY3)", R"(\\.\DISPLAY10)"};
    },
    []() {
      return std::string {R"(\\.\DISPLAY10)"};
    }
  ));
  EXPECT_EQ(index, 1);
  EXPECT_TRUE(following);

  // Target disappears while other displays stay active: wait rather than jumping to index 0.
  EXPECT_FALSE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY3)", R"(\\.\DISPLAY2)"};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, -1);
  EXPECT_TRUE(following);
  EXPECT_TRUE(waiting);

  // Transient total enumeration loss while waiting stays in wait state safely.
  EXPECT_FALSE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, -1);
  EXPECT_TRUE(following);
  EXPECT_TRUE(waiting);

  // Target returns under a new GDI name: resume on it automatically.
  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY3)", R"(\\.\DISPLAY2)", R"(\\.\DISPLAY13)"};
    },
    []() {
      return std::string {R"(\\.\DISPLAY13)"};
    }
  ));
  EXPECT_EQ(index, 2);
  EXPECT_EQ(displays[index], R"(\\.\DISPLAY13)");
  EXPECT_TRUE(following);
  EXPECT_FALSE(waiting);
}

TEST(VideoRefreshDisplaysTest, PreservesStockFallbackWhenOutputNameUnconfiguredOrLegacy) {
  std::vector<std::string> displays;
  int index = -1;
  bool following = false;
  bool waiting = false;

  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "0",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY3)", R"(\\.\DISPLAY2)"};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, 0);
  EXPECT_FALSE(following);

  // While the active display stays enumerated (even if its index shifts or it transiently
  // returns E_ACCESSDENIED during enumeration), stay on it instead of jumping to index 0.
  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "0",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY2)", R"(\\.\DISPLAY3)"};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, 1);
  EXPECT_EQ(displays[index], R"(\\.\DISPLAY3)");
  EXPECT_FALSE(following);
  EXPECT_FALSE(waiting);

  // Previous display disappears: stock index-0 fallback applies unchanged.
  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "0",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY2)"};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, 0);
  EXPECT_EQ(displays[index], R"(\\.\DISPLAY2)");
  EXPECT_FALSE(following);
  EXPECT_FALSE(waiting);
}

TEST(VideoRefreshDisplaysTest, StaysOnManuallySwitchedDisplayDuringReinit) {
  std::vector<std::string> displays {R"(\\.\DISPLAY3)", R"(\\.\DISPLAY10)"};
  int index = 0;  // User explicitly switched away from configured DISPLAY10 to DISPLAY3.
  bool following = false;
  bool waiting = false;

  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY3)", R"(\\.\DISPLAY10)"};
    },
    []() {
      return std::string {R"(\\.\DISPLAY10)"};
    }
  ));
  EXPECT_EQ(index, 0);
  EXPECT_EQ(displays[index], R"(\\.\DISPLAY3)");
  EXPECT_FALSE(following);
}

TEST(VideoLiveRetargetTest, RetargetSwitchesBetweenExplicitDisplaysAndWaitsWhenAbsent) {
  std::vector<std::string> displays {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY10)"};
  int index = 0;
  bool following = true;
  bool waiting = false;

  // Switch from physical DISPLAY1 to virtual {vdd-guid} which is not yet attached.
  video::apply_retarget_state("{vdd-guid}", index, following, waiting);
  EXPECT_EQ(index, -1);
  EXPECT_TRUE(following);
  EXPECT_FALSE(waiting);

  EXPECT_FALSE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY1)"};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, -1);
  EXPECT_TRUE(following);
  EXPECT_TRUE(waiting);

  // Once {vdd-guid} attaches, capture resolves onto it without index-0 fallback.
  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY10)"};
    },
    []() {
      return std::string {R"(\\.\DISPLAY10)"};
    }
  ));
  EXPECT_EQ(index, 1);
  EXPECT_EQ(displays[index], R"(\\.\DISPLAY10)");
  EXPECT_TRUE(following);
  EXPECT_FALSE(waiting);
}

TEST(VideoLiveRetargetTest, RetargetHandlesFallbackZeroAndExplicitTransitions) {
  std::vector<std::string> displays {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY10)"};
  int index = 0;
  bool following = false;  // Started on "0" fallback or after manual hotkey switch.
  bool waiting = false;

  // Retargeting from "0" -> explicit {vdd-guid} must re-enable configured following.
  video::apply_retarget_state("{vdd-guid}", index, following, waiting);
  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "{vdd-guid}",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY10)"};
    },
    []() {
      return std::string {R"(\\.\DISPLAY10)"};
    }
  ));
  EXPECT_EQ(index, 1);
  EXPECT_TRUE(following);

  // Retargeting from {vdd-guid} -> "0" switches cleanly back to unconfigured primary index 0.
  video::apply_retarget_state("0", index, following, waiting);
  EXPECT_FALSE(following);
  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "0",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY10)"};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, 0);
  EXPECT_EQ(displays[index], R"(\\.\DISPLAY1)");
  EXPECT_FALSE(following);
}

TEST(VideoLiveRetargetTest, SetDisplayTargetUpdatesGenerationAndAdapterSemantics) {
  const auto saved = video::current_display_target();
  const auto base_gen = video::display_target_generation();

  const auto first = video::set_display_target("{phys-guid}", "NVIDIA GeForce RTX 5090");
  EXPECT_EQ(first.generation, base_gen + 1);
  EXPECT_EQ(first.output_name, "{phys-guid}");
  EXPECT_EQ(first.adapter_name, "NVIDIA GeForce RTX 5090");

  // Omitting adapter_name preserves the existing adapter filter.
  const auto second = video::set_display_target("{vdd-guid}");
  EXPECT_EQ(second.generation, base_gen + 2);
  EXPECT_EQ(second.output_name, "{vdd-guid}");
  EXPECT_EQ(second.adapter_name, "NVIDIA GeForce RTX 5090");

  // Passing an empty adapter_name explicitly clears the adapter filter.
  const auto third = video::set_display_target("{vdd-guid-2}", std::string_view {});
  EXPECT_EQ(third.generation, base_gen + 3);
  EXPECT_EQ(third.output_name, "{vdd-guid-2}");
  EXPECT_TRUE(third.adapter_name.empty());
  EXPECT_EQ(video::display_target_generation(), base_gen + 3);

  // Restore prior global config state so subsequent tests see the original config.
  (void) video::set_display_target(saved.output_name, std::string_view {saved.adapter_name});
}

TEST(VideoLiveRetargetTest, RetargetToZeroWaitsOnTransientEmptyEnumeration) {
  std::vector<std::string> displays {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY10)"};
  int index = 1;
  bool following = true;
  bool waiting = false;

  // Retarget from an explicit virtual display back to unconfigured primary ("0") sets index = -1.
  video::apply_retarget_state("0", index, following, waiting);
  EXPECT_EQ(index, -1);
  EXPECT_FALSE(following);

  // If enum_displays() transiently returns empty during a mode/desktop transition, refresh must
  // return false so callers retry instead of indexing displays[-1].
  EXPECT_FALSE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "0",
    []() {
      return std::vector<std::string> {};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, -1);
  EXPECT_FALSE(following);

  // Once displays reappear, initial selection resolves cleanly to index 0.
  ASSERT_TRUE(video::refresh_displays_with_callbacks(
    displays,
    index,
    following,
    waiting,
    "0",
    []() {
      return std::vector<std::string> {R"(\\.\DISPLAY1)", R"(\\.\DISPLAY10)"};
    },
    []() {
      return std::string {};
    }
  ));
  EXPECT_EQ(index, 0);
  EXPECT_EQ(displays[index], R"(\\.\DISPLAY1)");
  EXPECT_FALSE(following);
}

TEST(VideoLiveRetargetTest, CrossAdapterCandidatePlanPrefersSameAdapterFastPath) {
  constexpr uint64_t kNvidiaLuid = 0x19C27;
  constexpr uint64_t kAmdLuid = 0x1B3A7;
  const std::vector<std::string_view> eligible {"nvenc", "quicksync", "amdvce", "mediafoundation"};
  const std::vector<uint64_t> adapters {kNvidiaLuid, kAmdLuid};

  const auto plan = video::plan_encoder_candidates(
    eligible,
    "nvenc",
    kNvidiaLuid,
    kNvidiaLuid,
    adapters,
    ""
  );
  ASSERT_GE(plan.size(), 4u);
  EXPECT_EQ(plan[0], (video::encoder_candidate_t {"nvenc", kNvidiaLuid, false}));
  EXPECT_EQ(plan[1], (video::encoder_candidate_t {"quicksync", kNvidiaLuid, false}));
  EXPECT_EQ(plan[2], (video::encoder_candidate_t {"amdvce", kNvidiaLuid, false}));
  EXPECT_EQ(plan[3], (video::encoder_candidate_t {"mediafoundation", kNvidiaLuid, false}));
}

TEST(VideoLiveRetargetTest, CrossAdapterCandidatePlanSwitchesNativelyThenBridgesToPreviousAdapter) {
  constexpr uint64_t kNvidiaLuid = 0x19C27;
  constexpr uint64_t kAmdLuid = 0x1B3A7;
  constexpr uint64_t kIntelLuid = 0x1D001;
  const std::vector<std::string_view> eligible {"nvenc", "quicksync", "amdvce"};
  const std::vector<uint64_t> adapters {kIntelLuid, kNvidiaLuid, kAmdLuid};

  // Switching capture from NVIDIA (where NVENC was active) onto AMD iGPU:
  // Tier 1 tries all eligible encoders natively on AMD first (for zero-copy H.264/HEVC AMF),
  // then Tier 2 tries the previously active (nvenc, kNvidiaLuid) FIRST (for AV1/YUV444 fallback),
  // before trying other adapters.
  const auto plan = video::plan_encoder_candidates(
    eligible,
    "nvenc",
    kNvidiaLuid,
    kAmdLuid,
    adapters,
    ""
  );
  ASSERT_EQ(plan.size(), 9u);
  EXPECT_EQ(plan[0], (video::encoder_candidate_t {"nvenc", kAmdLuid, false}));
  EXPECT_EQ(plan[1], (video::encoder_candidate_t {"quicksync", kAmdLuid, false}));
  EXPECT_EQ(plan[2], (video::encoder_candidate_t {"amdvce", kAmdLuid, false}));
  // First cross-adapter candidate must be the previously working (nvenc, kNvidiaLuid) pair.
  EXPECT_EQ(plan[3], (video::encoder_candidate_t {"nvenc", kNvidiaLuid, true}));
  EXPECT_EQ(plan[4], (video::encoder_candidate_t {"nvenc", kIntelLuid, true}));
  EXPECT_EQ(plan[5], (video::encoder_candidate_t {"quicksync", kIntelLuid, true}));
  EXPECT_EQ(plan[6], (video::encoder_candidate_t {"amdvce", kIntelLuid, true}));
  EXPECT_EQ(plan[7], (video::encoder_candidate_t {"quicksync", kNvidiaLuid, true}));
  EXPECT_EQ(plan[8], (video::encoder_candidate_t {"amdvce", kNvidiaLuid, true}));

  // Returning from AMD (bridged to NVENC on NVIDIA) back onto NVIDIA restores zero-copy NVENC first.
  const auto return_plan = video::plan_encoder_candidates(
    eligible,
    "nvenc",
    kNvidiaLuid,
    kNvidiaLuid,
    adapters,
    ""
  );
  ASSERT_FALSE(return_plan.empty());
  EXPECT_EQ(return_plan[0], (video::encoder_candidate_t {"nvenc", kNvidiaLuid, false}));
}

TEST(VideoLiveRetargetTest, CrossAdapterCandidatePlanHonorsPinnedEncoderWithBridgeFallback) {
  constexpr uint64_t kNvidiaLuid = 0x19C27;
  constexpr uint64_t kAmdLuid = 0x1B3A7;
  const std::vector<std::string_view> eligible {"nvenc", "amdvce"};
  const std::vector<uint64_t> adapters {kNvidiaLuid, kAmdLuid};

  const auto plan = video::plan_encoder_candidates(
    eligible,
    "nvenc",
    kNvidiaLuid,
    kAmdLuid,
    adapters,
    "nvenc"
  );
  ASSERT_EQ(plan.size(), 2u);
  EXPECT_EQ(plan[0], (video::encoder_candidate_t {"nvenc", kAmdLuid, false}));
  EXPECT_EQ(plan[1], (video::encoder_candidate_t {"nvenc", kNvidiaLuid, true}));
}

TEST(VideoLiveRetargetTest, CrossAdapterCandidatePlanOmitsBridgeWhenSingleAdapter) {
  constexpr uint64_t kNvidiaLuid = 0x19C27;
  const std::vector<std::string_view> eligible {"nvenc", "amdvce"};
  const std::vector<uint64_t> adapters {kNvidiaLuid};

  const auto plan = video::plan_encoder_candidates(
    eligible,
    "nvenc",
    kNvidiaLuid,
    kNvidiaLuid,
    adapters,
    ""
  );
  ASSERT_EQ(plan.size(), 2u);
  EXPECT_FALSE(plan[0].cross_adapter);
  EXPECT_FALSE(plan[1].cross_adapter);
}

TEST(VideoLiveRetargetTest, PacketRawRetainsReplacementsOwnerAcrossSessionTeardown) {
  struct owned_state_t {
    std::string old_bytes;
    std::string new_bytes;
    std::vector<video::packet_raw_t::replace_t> replacements;
  };

  auto packet = std::make_unique<video::packet_raw_generic>(std::vector<uint8_t> {0x00, 0x00, 0x01, 0x67}, 42, true);
  std::weak_ptr<owned_state_t> weak_state;
  {
    auto state = std::make_shared<owned_state_t>();
    state->old_bytes = "old-sps";
    state->new_bytes = "new-sps-with-vui";
    state->replacements.emplace_back(state->old_bytes, state->new_bytes);
    weak_state = state;
    packet->replacements = &state->replacements;
    packet->replacements_owner = state;
  }

  EXPECT_FALSE(weak_state.expired());
  ASSERT_NE(packet->replacements, nullptr);
  ASSERT_EQ(packet->replacements->size(), 1u);
  EXPECT_EQ((*packet->replacements)[0].old, "old-sps");
  EXPECT_EQ((*packet->replacements)[0]._new, "new-sps-with-vui");

  packet.reset();
  EXPECT_TRUE(weak_state.expired());
}

#ifdef _WIN32
TEST(VideoRefreshDisplaysTest, DxgiDuplicationTestAcceptsAccessDeniedOnlyDuringEnumeration) {
  // Capturable outputs are accepted in both enumeration and capture open.
  EXPECT_TRUE(platf::dxgi::accept_duplication_test_status(S_OK, true));
  EXPECT_TRUE(platf::dxgi::accept_duplication_test_status(S_OK, false));

  // Transient E_ACCESSDENIED (e.g. mode switch or secure desktop) keeps an attached
  // output enumerated, while actual capture open still fails so the re-init loop retries.
  EXPECT_TRUE(platf::dxgi::accept_duplication_test_status(E_ACCESSDENIED, true));
  EXPECT_FALSE(platf::dxgi::accept_duplication_test_status(E_ACCESSDENIED, false));

  // Permanent or incompatible duplication errors stay excluded during enumeration and open.
  EXPECT_FALSE(platf::dxgi::accept_duplication_test_status(DXGI_ERROR_UNSUPPORTED, true));
  EXPECT_FALSE(platf::dxgi::accept_duplication_test_status(DXGI_ERROR_UNSUPPORTED, false));
  EXPECT_FALSE(platf::dxgi::accept_duplication_test_status(E_INVALIDARG, true));
  EXPECT_FALSE(platf::dxgi::accept_duplication_test_status(DXGI_ERROR_NOT_CURRENTLY_AVAILABLE, true));
  EXPECT_FALSE(platf::dxgi::accept_duplication_test_status(DXGI_ERROR_SESSION_DISCONNECTED, true));
}
#endif
