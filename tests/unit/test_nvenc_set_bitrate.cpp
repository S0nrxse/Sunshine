/**
 * @file tests/unit/test_nvenc_set_bitrate.cpp
 * @brief Tests for `nvenc_base::set_bitrate()` (Sunshine-NOAH ABR) against a fake NVENC function table.
 */
#ifdef _WIN32

  // The test drives the SDK 13.1 implementation, compiled against the same headers
  #define NVENC_NAMESPACE nvenc_1301
  #define NVENC_SDK_VERSION 1301

  // test includes
  #include "../tests_common.h"

  // standard includes
  #include <cstdint>
  #include <limits>
  #include <memory>

  // local includes
  #include <src/nvenc/nvenc_base.h>

namespace {

  using namespace nvenc_1301;

  int reconfigure_calls = 0;  ///< Calls of the fake `nvEncReconfigureEncoder()`.
  NVENCSTATUS reconfigure_status = NV_ENC_SUCCESS;  ///< Status the fake returns.
  NV_ENC_CONFIG reconfigured_config {};  ///< Encoder config of the last call.
  NV_ENC_RECONFIGURE_PARAMS reconfigured_params {};  ///< Parameters of the last call.

  /**
   * @brief Fake `nvEncReconfigureEncoder()` that records its arguments.
   *
   * @param encoder Encoder handle.
   * @param params Reconfiguration parameters.
   * @return The configured status.
   */
  NVENCSTATUS NVENCAPI fake_reconfigure(void *encoder, NV_ENC_RECONFIGURE_PARAMS *params) {
    static_cast<void>(encoder);
    ++reconfigure_calls;
    reconfigured_params = *params;
    reconfigured_config = *params->reInitEncodeParams.encodeConfig;
    return reconfigure_status;
  }

  /**
   * @brief NVENC encoder with a fake function table and an encoder created at 20 Mbps.
   */
  class fake_nvenc_t final: public nvenc_base {
  public:
    /**
     * @brief Create the fake as if `create_encoder()` had succeeded.
     *
     * @param dynamic_bitrate Whether the encoder reports `NV_ENC_CAPS_SUPPORT_DYN_BITRATE_CHANGE`.
     */
    explicit fake_nvenc_t(bool dynamic_bitrate = true):
        nvenc_base(NV_ENC_DEVICE_TYPE_DIRECTX) {
      nvenc = std::make_shared<NV_ENCODE_API_FUNCTION_LIST>();
      nvenc->nvEncReconfigureEncoder = fake_reconfigure;
      encoder = this;  // any non-null handle

      reconfigure_state = std::make_unique<reconfigure_state_t>();
      auto &state = *reconfigure_state;
      state.enc_config.rcParams.averageBitRate = 20'000'000;
      state.enc_config.rcParams.vbvBufferSize = 333'333;
      state.enc_config.rcParams.vbvInitialDelay = 333'333;
      state.enc_config.gopLength = 1234;
      state.init_params.encodeConfig = &state.enc_config;
      state.init_params.frameRateNum = 60;
      state.base_bitrate = 20'000'000;
      state.base_vbv_buffer_size = 333'333;
      state.base_vbv_initial_delay = 333'333;
      state.dynamic_bitrate = dynamic_bitrate;

      reconfigure_calls = 0;
      reconfigure_status = NV_ENC_SUCCESS;
    }

    ~fake_nvenc_t() override {
      encoder = nullptr;
    }

    /**
     * @brief Current average bitrate in the saved configuration.
     *
     * @return Bits per second.
     */
    std::uint32_t saved_bitrate() const {
      return reconfigure_state->enc_config.rcParams.averageBitRate;
    }

  protected:
    bool init_library() override {
      return true;
    }

    bool create_and_register_input_buffer() override {
      return true;
    }
  };

}  // namespace

TEST(NvencSetBitrateTests, ReconfiguresAndScalesTheVbv) {
  fake_nvenc_t enc;
  ASSERT_TRUE(enc.supports_bitrate_change());
  ASSERT_TRUE(enc.set_bitrate(10'000));
  EXPECT_EQ(reconfigure_calls, 1);
  EXPECT_EQ(reconfigured_config.rcParams.averageBitRate, 10'000'000u);
  // The VBV keeps holding the same number of frames: half the bitrate, half the buffer
  EXPECT_EQ(reconfigured_config.rcParams.vbvBufferSize, 166'666u);
  EXPECT_EQ(reconfigured_config.rcParams.vbvInitialDelay, 166'666u);
  // Everything else stays: same GOP, no encoder reset, no IDR, the creation parameters
  EXPECT_EQ(reconfigured_config.gopLength, 1234u);
  EXPECT_EQ(static_cast<unsigned>(reconfigured_params.resetEncoder), 0u);
  EXPECT_EQ(static_cast<unsigned>(reconfigured_params.forceIDR), 0u);
  EXPECT_EQ(reconfigured_params.reInitEncodeParams.frameRateNum, 60u);
  EXPECT_EQ(enc.saved_bitrate(), 10'000'000u);

  // The VBV is scaled from the creation values, not compounded
  ASSERT_TRUE(enc.set_bitrate(40'000));
  EXPECT_EQ(reconfigured_config.rcParams.vbvBufferSize, 666'666u);
}

TEST(NvencSetBitrateTests, EqualBitrateReturnsWithoutReconfiguring) {
  fake_nvenc_t enc;
  EXPECT_TRUE(enc.set_bitrate(20'000));
  EXPECT_EQ(reconfigure_calls, 0);
}

TEST(NvencSetBitrateTests, RejectsBitratesBeyondThirtyTwoBits) {
  fake_nvenc_t enc;
  // 4 294 968 kbps is just over UINT32_MAX bits per second
  EXPECT_FALSE(enc.set_bitrate(4'294'968));
  EXPECT_FALSE(enc.set_bitrate(std::numeric_limits<std::uint32_t>::max()));
  EXPECT_FALSE(enc.set_bitrate(0));
  EXPECT_EQ(reconfigure_calls, 0);
  EXPECT_EQ(enc.saved_bitrate(), 20'000'000u);
}

TEST(NvencSetBitrateTests, FailureKeepsTheSavedConfiguration) {
  fake_nvenc_t enc;
  ASSERT_TRUE(enc.set_bitrate(10'000));
  reconfigure_status = NV_ENC_ERR_INVALID_PARAM;
  EXPECT_FALSE(enc.set_bitrate(5'000));
  EXPECT_EQ(reconfigure_calls, 2);
  // The encoder still runs at 10 Mbps, and the next change scales from that state
  EXPECT_EQ(enc.saved_bitrate(), 10'000'000u);
  reconfigure_status = NV_ENC_SUCCESS;
  EXPECT_TRUE(enc.set_bitrate(10'000));
  EXPECT_EQ(reconfigure_calls, 2);
}

TEST(NvencSetBitrateTests, NeedsTheDynamicBitrateCapability) {
  fake_nvenc_t enc {false};
  EXPECT_FALSE(enc.supports_bitrate_change());
  EXPECT_FALSE(enc.set_bitrate(10'000));
  EXPECT_EQ(reconfigure_calls, 0);
}

#endif
