/**
 * @file tests/unit/test_abr_config.cpp
 * @brief Tests for the Sunshine-NOAH ABR configuration options (src/config.*).
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <filesystem>
#include <string>

// local includes
#include <src/abr/abr_controller.h>
#include <src/abr/abr_session.h>
#include <src/config.h>

namespace {

  /**
   * @brief Restores the global configuration after each test (as in test_video.cpp).
   */
  class AbrConfigTest: public testing::Test {
  protected:
    /**
     * @brief Point `file_apps` at an existing file so applying a config does not copy one.
     */
    void SetUp() override {
      config::stream.file_apps = SUNSHINE_SOURCE_DIR "/tests/unit/test_abr_config.cpp";
    }

    /**
     * @brief Restore the saved configuration.
     */
    void TearDown() override {
      config::video = original_video;
      config::audio = original_audio;
      config::stream = original_stream;
      config::nvhttp = original_nvhttp;
      config::input = original_input;
      config::sunshine = original_sunshine;
      config::modified_config_settings = original_modified_config_settings;
    }

    config::video_t original_video {config::video};  ///< Video configuration restored after each test.
    config::audio_t original_audio {config::audio};  ///< Audio configuration restored after each test.
    config::stream_t original_stream {config::stream};  ///< Stream configuration restored after each test.
    config::nvhttp_t original_nvhttp {config::nvhttp};  ///< HTTP configuration restored after each test.
    config::input_t original_input {config::input};  ///< Input configuration restored after each test.
    config::sunshine_t original_sunshine {config::sunshine};  ///< Core configuration restored after each test.
    decltype(config::modified_config_settings) original_modified_config_settings {config::modified_config_settings};  ///< Modified settings restored after each test.
  };

}  // namespace

TEST_F(AbrConfigTest, DefaultsKeepUpstreamBehavior) {
  const config::stream_t defaults {};
  EXPECT_FALSE(defaults.abr_enabled);
  EXPECT_EQ(defaults.abr_min_kbps, 2000);
  EXPECT_EQ(defaults.abr_fec_min, -1);
  EXPECT_EQ(defaults.abr_fec_max, -1);
  EXPECT_TRUE(defaults.abr_metrics_path.empty());
  EXPECT_EQ(defaults.noah_pacing_mbps, 0);

  // The global configuration matches when no ABR option is set
  config::apply_config_for_test("fec_percentage = 20\n");
  EXPECT_FALSE(config::stream.abr_enabled);
  EXPECT_EQ(config::stream.noah_pacing_mbps, 0);
  EXPECT_EQ(config::stream.fec_percentage, 20);
}

TEST_F(AbrConfigTest, AbrEnabledAloneFixesFecAtTheConfiguredPercentage) {
  // Tuning round 2 (noah/bench/results/ab-20261129.md, section 8): fixed FEC beat 10-40% on every
  // measured axis. It is the default: abr_fec_min and abr_fec_max fall back to fec_percentage.
  config::apply_config_for_test("abr_enabled = enabled\n");
  ASSERT_TRUE(config::stream.abr_enabled);
  EXPECT_EQ(config::stream.abr_fec_min, -1);
  EXPECT_EQ(config::stream.abr_fec_max, -1);
  const auto params = abr::make_params(14'988, config::stream.abr_min_kbps, config::stream.fec_percentage, config::stream.abr_fec_min, config::stream.abr_fec_max);
  EXPECT_EQ(params.fec_min, 20);
  EXPECT_EQ(params.fec_max, 20);

  // Heavy random loss does not move FEC away from 20%
  abr::controller_t controller {params, 0};
  abr::tick_input_t input;
  for (int i = 1; i <= 100; ++i) {
    input.now_ms = i * 100;
    input.packets_sent = 160;
    input.packets_lost = 30;
    input.blocks_reported = 1;
    input.rtt_valid = true;
    input.rtt_sample_ms = 30;
    input.srtt_ms = 30;
    ASSERT_EQ(controller.update(input).fec_percentage, 20);
  }
}

TEST_F(AbrConfigTest, RfiDpbFramesDefaultsToUpstreamAndParses) {
  EXPECT_EQ(nvenc::nvenc_config {}.rfi_dpb_frames, 0);
  config::apply_config_for_test("noah_rfi_dpb_frames = 16\n");
  EXPECT_EQ(config::video.nv.rfi_dpb_frames, 16);
  config::apply_config_for_test("noah_rfi_dpb_frames = 17\n");
  EXPECT_LE(config::video.nv.rfi_dpb_frames, 16);
}

TEST_F(AbrConfigTest, ParsesAllOptions) {
  const auto metrics = (std::filesystem::temp_directory_path() / "abr-metrics").string();  // NOSONAR(cpp:S5443): safe for tests
  config::apply_config_for_test(
    "abr_enabled = enabled\n"
    "abr_min_kbps = 3000\n"
    "abr_fec_min = 10\n"
    "abr_fec_max = 40\n"
    "abr_metrics_path = " +
    metrics +
    "\n"
    "noah_pacing_mbps = 150\n"
  );

  EXPECT_TRUE(config::stream.abr_enabled);
  EXPECT_EQ(config::stream.abr_min_kbps, 3000);
  EXPECT_EQ(config::stream.abr_fec_min, 10);
  EXPECT_EQ(config::stream.abr_fec_max, 40);
  EXPECT_EQ(config::stream.abr_metrics_path, metrics);
  EXPECT_EQ(config::stream.noah_pacing_mbps, 150);
}

TEST_F(AbrConfigTest, RejectsOutOfRangeValues) {
  config::apply_config_for_test(
    "abr_min_kbps = 0\n"
    "abr_fec_min = -5\n"
    "abr_fec_max = 256\n"
    "noah_pacing_mbps = -1\n"
  );

  const config::stream_t defaults {};
  EXPECT_EQ(config::stream.abr_min_kbps, defaults.abr_min_kbps);
  EXPECT_EQ(config::stream.abr_fec_min, defaults.abr_fec_min);
  EXPECT_EQ(config::stream.abr_fec_max, defaults.abr_fec_max);
  EXPECT_EQ(config::stream.noah_pacing_mbps, defaults.noah_pacing_mbps);
}

TEST_F(AbrConfigTest, DisablesAbrExplicitly) {
  config::apply_config_for_test("abr_enabled = enabled\n");
  ASSERT_TRUE(config::stream.abr_enabled);
  config::apply_config_for_test("abr_enabled = disabled\n");
  EXPECT_FALSE(config::stream.abr_enabled);
}

TEST_F(AbrConfigTest, RelativeMetricsPathIsUnderAppData) {
  config::apply_config_for_test("abr_metrics_path = abr\n");

  const std::filesystem::path path {config::stream.abr_metrics_path};
  EXPECT_TRUE(path.is_absolute());
  EXPECT_EQ(path.filename(), "abr");
}
