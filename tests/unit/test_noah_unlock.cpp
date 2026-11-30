/**
 * @file tests/unit/test_noah_unlock.cpp
 * @brief Tests for Sunshine-NOAH stream unlock (src/noah_unlock.*): options, wait loop and relock state.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <optional>
#include <vector>

// local includes
#include <src/config.h>
#include <src/noah_unlock.h>

using namespace std::literals;

namespace {

  /**
   * @brief Restores the global configuration after each test (as in test_abr_config.cpp).
   */
  class NoahUnlockConfigTest: public testing::Test {
  protected:
    /**
     * @brief Point `file_apps` at an existing file so applying a config does not copy one.
     */
    void SetUp() override {
      config::stream.file_apps = SUNSHINE_SOURCE_DIR "/tests/unit/test_noah_unlock.cpp";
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

  /**
   * @brief Scripted platform: a sequence of console states, and counters for each operation.
   */
  struct fake_platform_t {
    std::vector<std::optional<noah_unlock::console_state_t>> states;  ///< States returned by successive probes; the last repeats.
    std::size_t probes = 0;  ///< Number of probes so far.
    int signals = 0;  ///< Number of times the event was set.
    int resets = 0;  ///< Number of times the event was reset.
    int sleeps = 0;  ///< Number of waits between polls.
    bool signal_ok = true;  ///< Value returned by `signal`.

    /**
     * @brief Build the platform operations backed by this fake.
     *
     * @return Platform operations.
     */
    noah_unlock::platform_t platform() {
      noah_unlock::platform_t p;
      p.probe = [this]() {
        const auto i = std::min(probes, states.size() - 1);
        ++probes;
        return states[i];
      };
      p.signal = [this]() {
        if (signal_ok) {
          ++signals;
        }
        return signal_ok;
      };
      p.reset = [this]() {
        ++resets;
      };
      p.lock = []() {
        return true;
      };
      p.sleep = [this](std::chrono::milliseconds) {
        ++sleeps;
      };
      return p;
    }
  };

  constexpr noah_unlock::console_state_t SIGNED_OUT {false, true};  ///< Sign-in screen, nobody signed in.
  constexpr noah_unlock::console_state_t LOCKED {true, true};  ///< Signed in, locked.
  constexpr noah_unlock::console_state_t UNLOCKED {true, false};  ///< Signed in, unlocked.
  constexpr noah_unlock::console_state_t SIGNING_IN {true, true};  ///< Token exists, desktop not yet unlocked.

}  // namespace

TEST_F(NoahUnlockConfigTest, DefaultsKeepUpstreamBehavior) {
  const config::stream_t defaults {};
  EXPECT_FALSE(defaults.noah_unlock);
  EXPECT_EQ(defaults.noah_unlock_timeout, 45);
  EXPECT_TRUE(defaults.noah_unlock_relock);

  config::apply_config_for_test("fec_percentage = 20\n");
  EXPECT_FALSE(config::stream.noah_unlock);
  EXPECT_EQ(config::stream.noah_unlock_timeout, 45);
  EXPECT_TRUE(config::stream.noah_unlock_relock);
}

TEST_F(NoahUnlockConfigTest, ParsesOptions) {
  config::apply_config_for_test("noah_unlock = enabled\nnoah_unlock_timeout = 30\nnoah_unlock_relock = disabled\n");
  EXPECT_TRUE(config::stream.noah_unlock);
  EXPECT_EQ(config::stream.noah_unlock_timeout, 30);
  EXPECT_FALSE(config::stream.noah_unlock_relock);
}

TEST_F(NoahUnlockConfigTest, TimeoutOutOfRangeKeepsDefault) {
  config::apply_config_for_test("noah_unlock_timeout = 0\n");
  EXPECT_EQ(config::stream.noah_unlock_timeout, 45);
  config::apply_config_for_test("noah_unlock_timeout = 601\n");
  EXPECT_EQ(config::stream.noah_unlock_timeout, 45);
  config::apply_config_for_test("noah_unlock_timeout = 600\n");
  EXPECT_EQ(config::stream.noah_unlock_timeout, 600);
}

TEST_F(NoahUnlockConfigTest, DisabledDoesNothing) {
  config::stream.noah_unlock = false;
  EXPECT_EQ(noah_unlock::before_stream_request(), noah_unlock::result_e::disabled);
  EXPECT_FALSE(noah_unlock::tracker().stream_unlocked());
}

#ifndef _WIN32
TEST_F(NoahUnlockConfigTest, EnabledIsUnsupportedOffWindows) {
  config::stream.noah_unlock = true;
  EXPECT_EQ(noah_unlock::before_stream_request(), noah_unlock::result_e::unsupported);
  EXPECT_FALSE(noah_unlock::tracker().stream_unlocked());
  // The hooks are harmless without an unlock.
  noah_unlock::stream_started();
  noah_unlock::streams_stopped();
  noah_unlock::stream_request_failed(noah_unlock::result_e::unsupported, 0);
  EXPECT_FALSE(noah_unlock::default_platform().lock());
  EXPECT_FALSE(noah_unlock::default_platform().signal());
}
#endif

TEST(NoahUnlock, NeedsUnlock) {
  EXPECT_TRUE(noah_unlock::needs_unlock(SIGNED_OUT));
  EXPECT_TRUE(noah_unlock::needs_unlock(LOCKED));
  EXPECT_FALSE(noah_unlock::needs_unlock(UNLOCKED));
  EXPECT_TRUE(noah_unlock::needs_unlock({false, false}));
}

TEST(NoahUnlock, UnknownStateDoesNothing) {
  fake_platform_t f {{std::nullopt}};
  int signals = -1;
  EXPECT_EQ(noah_unlock::wait_for_unlock(f.platform(), 45s, 500ms, &signals), noah_unlock::result_e::unsupported);
  EXPECT_EQ(signals, 0);
  EXPECT_EQ(f.signals, 0);
  EXPECT_EQ(f.resets, 0);
}

TEST(NoahUnlock, AlreadyUnlockedDoesNotSignal) {
  fake_platform_t f {{UNLOCKED}};
  EXPECT_EQ(noah_unlock::wait_for_unlock(f.platform(), 45s, 500ms), noah_unlock::result_e::not_needed);
  EXPECT_EQ(f.signals, 0);
  EXPECT_EQ(f.sleeps, 0);
}

TEST(NoahUnlock, SignalsUntilUnlockedThenResets) {
  // Sign-in screen, then a token without an unlocked desktop, then unlocked.
  fake_platform_t f {{SIGNED_OUT, SIGNED_OUT, SIGNING_IN, UNLOCKED}};
  int signals = 0;
  EXPECT_EQ(noah_unlock::wait_for_unlock(f.platform(), 45s, 500ms, &signals), noah_unlock::result_e::unlocked);
  EXPECT_EQ(signals, 3);
  EXPECT_EQ(f.signals, 3);
  EXPECT_EQ(f.resets, 1);
}

TEST(NoahUnlock, LockedUnlocks) {
  fake_platform_t f {{LOCKED, UNLOCKED}};
  EXPECT_EQ(noah_unlock::wait_for_unlock(f.platform(), 45s, 500ms), noah_unlock::result_e::unlocked);
  EXPECT_EQ(f.signals, 1);
  EXPECT_EQ(f.resets, 1);
}

TEST(NoahUnlock, TimesOutAfterTimeoutOverInterval) {
  fake_platform_t f {{LOCKED}};
  int signals = 0;
  EXPECT_EQ(noah_unlock::wait_for_unlock(f.platform(), 45s, 500ms, &signals), noah_unlock::result_e::timed_out);
  EXPECT_EQ(signals, 90);
  EXPECT_EQ(f.sleeps, 90);
  EXPECT_EQ(f.resets, 1);
}

TEST(NoahUnlock, ShortTimeoutStillSignalsOnce) {
  fake_platform_t f {{LOCKED}};
  EXPECT_EQ(noah_unlock::wait_for_unlock(f.platform(), 100ms, 500ms), noah_unlock::result_e::timed_out);
  EXPECT_EQ(f.signals, 1);
  // A zero interval is raised to 1 ms rather than spinning or dividing by zero.
  fake_platform_t g {{LOCKED}};
  EXPECT_EQ(noah_unlock::wait_for_unlock(g.platform(), 3ms, 0ms), noah_unlock::result_e::timed_out);
  EXPECT_EQ(g.signals, 3);
}

TEST(NoahUnlock, UnknownStateWhileWaitingKeepsWaiting) {
  fake_platform_t f {{LOCKED, std::nullopt, UNLOCKED}};
  EXPECT_EQ(noah_unlock::wait_for_unlock(f.platform(), 45s, 500ms), noah_unlock::result_e::unlocked);
  EXPECT_EQ(f.signals, 2);
}

TEST(NoahUnlock, SignalFailureStopsAndResets) {
  fake_platform_t f {{LOCKED}};
  f.signal_ok = false;
  int signals = -1;
  EXPECT_EQ(noah_unlock::wait_for_unlock(f.platform(), 45s, 500ms, &signals), noah_unlock::result_e::signal_failed);
  EXPECT_EQ(signals, 0);
  EXPECT_EQ(f.sleeps, 0);
  EXPECT_EQ(f.resets, 1);
}

TEST(NoahUnlock, TrackerRelocksWhenStreamEnds) {
  noah_unlock::tracker_t t;
  EXPECT_FALSE(t.stream_unlocked());
  EXPECT_FALSE(t.streams_stopped(true));  // nothing was unlocked by a stream

  t.mark_unlocked();
  EXPECT_TRUE(t.stream_unlocked());
  t.stream_started();
  EXPECT_TRUE(t.streams_stopped(true));
  EXPECT_FALSE(t.stream_unlocked());
  EXPECT_FALSE(t.streams_stopped(true));  // only once
}

TEST(NoahUnlock, TrackerRelockDisabled) {
  noah_unlock::tracker_t t;
  t.mark_unlocked();
  t.stream_started();
  EXPECT_FALSE(t.streams_stopped(false));
  EXPECT_FALSE(t.stream_unlocked());
}

TEST(NoahUnlock, TrackerGraceExpiry) {
  noah_unlock::tracker_t t;
  // No stream started: the grace timer locks again.
  auto g1 = t.mark_unlocked();
  EXPECT_TRUE(t.grace_expired(g1, true));
  EXPECT_FALSE(t.stream_unlocked());

  // A stream started: the grace timer does nothing, the stream end locks.
  auto g2 = t.mark_unlocked();
  t.stream_started();
  EXPECT_FALSE(t.grace_expired(g2, true));
  EXPECT_TRUE(t.stream_unlocked());
  EXPECT_TRUE(t.streams_stopped(true));

  // An older timer cannot lock a newer unlock.
  auto g3 = t.mark_unlocked();
  auto g4 = t.mark_unlocked();
  EXPECT_NE(g3, g4);
  EXPECT_FALSE(t.grace_expired(g3, true));
  EXPECT_TRUE(t.stream_unlocked());
  EXPECT_FALSE(t.grace_expired(g4, false));
  EXPECT_FALSE(t.stream_unlocked());
}

TEST(NoahUnlock, TrackerRequestFailed) {
  noah_unlock::tracker_t t;
  EXPECT_FALSE(t.request_failed(true, 0));  // nothing unlocked

  t.mark_unlocked();
  EXPECT_FALSE(t.request_failed(true, 1));  // another session still streams
  EXPECT_TRUE(t.stream_unlocked());
  EXPECT_TRUE(t.request_failed(true, 0));
  EXPECT_FALSE(t.stream_unlocked());

  t.mark_unlocked();
  t.stream_started();
  EXPECT_FALSE(t.request_failed(true, 0));  // a stream is using the session
  EXPECT_TRUE(t.streams_stopped(true));
}

TEST(NoahUnlock, FailedRequestWithoutUnlockDoesNothing) {
  noah_unlock::tracker().mark_unlocked();
  noah_unlock::stream_request_failed(noah_unlock::result_e::not_needed, 0);
  EXPECT_TRUE(noah_unlock::tracker().stream_unlocked());
  // Clear the global tracker for other tests (relock disabled: nothing is locked).
  EXPECT_FALSE(noah_unlock::tracker().streams_stopped(false));
}

TEST(NoahUnlock, ResultNames) {
  EXPECT_STREQ(noah_unlock::to_string(noah_unlock::result_e::disabled), "disabled");
  EXPECT_STREQ(noah_unlock::to_string(noah_unlock::result_e::unsupported), "unsupported");
  EXPECT_STREQ(noah_unlock::to_string(noah_unlock::result_e::not_needed), "not needed");
  EXPECT_STREQ(noah_unlock::to_string(noah_unlock::result_e::unlocked), "unlocked");
  EXPECT_STREQ(noah_unlock::to_string(noah_unlock::result_e::timed_out), "timed out");
  EXPECT_STREQ(noah_unlock::to_string(noah_unlock::result_e::signal_failed), "signal failed");
  EXPECT_STREQ(noah_unlock::to_string(static_cast<noah_unlock::result_e>(99)), "unknown");
}
