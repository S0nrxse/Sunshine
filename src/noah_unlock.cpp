/**
 * @file src/noah_unlock.cpp
 * @brief Sunshine-NOAH stream unlock: portable state logic and the hooks used by nvhttp and stream.
 */
// standard includes
#include <algorithm>
#include <thread>

// local includes
#include "config.h"
#include "globals.h"
#include "logging.h"
#include "noah_unlock.h"

#ifdef _WIN32
  #include "platform/windows/noah_unlock.h"
#endif

using namespace std::literals;

namespace noah_unlock {

  namespace {
    /**
     * @brief Time between polls of the console state while waiting for the provider.
     */
    constexpr auto POLL_INTERVAL = 500ms;

    /**
     * @brief How long after an unlock a stream session must start before the session is locked again.
     */
    constexpr auto GRACE_PERIOD = 60s;
  }  // namespace

  bool needs_unlock(const console_state_t &state) {
    return !state.has_user_token || state.locked;
  }

  platform_t default_platform() {
    platform_t p;
#ifdef _WIN32
    p.probe = platf::noah_unlock::console_state;
    p.signal = platf::noah_unlock::signal_provider;
    p.reset = platf::noah_unlock::reset_signal;
    p.lock = platf::noah_unlock::lock_console;
#else
    p.probe = []() -> std::optional<console_state_t> {
      return std::nullopt;
    };
    p.signal = []() {
      return false;
    };
    p.reset = []() {
    };
    p.lock = []() {
      return false;
    };
#endif
    p.sleep = [](std::chrono::milliseconds d) {
      std::this_thread::sleep_for(d);
    };
    return p;
  }

  result_e wait_for_unlock(const platform_t &platform, std::chrono::milliseconds timeout, std::chrono::milliseconds interval, int *signals) {
    int count = 0;
    if (signals) {
      *signals = 0;
    }
    auto state = platform.probe();
    if (!state) {
      return result_e::unsupported;
    }
    if (!needs_unlock(*state)) {
      return result_e::not_needed;
    }

    interval = std::max(interval, 1ms);
    const auto polls = std::max<long long>(1, timeout / interval);
    auto result = result_e::timed_out;
    for (long long i = 0; i < polls; ++i) {
      if (!platform.signal()) {
        result = result_e::signal_failed;
        break;
      }
      ++count;
      platform.sleep(interval);
      state = platform.probe();
      if (state && !needs_unlock(*state)) {
        result = result_e::unlocked;
        break;
      }
    }
    // A signal left set would unlock the next lock screen as soon as the provider loads.
    platform.reset();
    if (signals) {
      *signals = count;
    }
    return result;
  }

  std::uint64_t tracker_t::mark_unlocked() {
    std::lock_guard lg {mutex_};
    unlocked_ = true;
    stream_seen_ = false;
    return ++generation_;
  }

  void tracker_t::stream_started() {
    std::lock_guard lg {mutex_};
    stream_seen_ = true;
  }

  bool tracker_t::streams_stopped(bool relock) {
    std::lock_guard lg {mutex_};
    const bool was_unlocked = unlocked_;
    unlocked_ = false;
    stream_seen_ = false;
    return was_unlocked && relock;
  }

  bool tracker_t::request_failed(bool relock, int sessions_running) {
    std::lock_guard lg {mutex_};
    if (!unlocked_ || stream_seen_ || sessions_running > 0) {
      return false;
    }
    unlocked_ = false;
    return relock;
  }

  bool tracker_t::grace_expired(std::uint64_t generation, bool relock) {
    std::lock_guard lg {mutex_};
    if (!unlocked_ || stream_seen_ || generation != generation_) {
      return false;
    }
    unlocked_ = false;
    return relock;
  }

  bool tracker_t::stream_unlocked() const {
    std::lock_guard lg {mutex_};
    return unlocked_;
  }

  tracker_t &tracker() {
    static tracker_t t;
    return t;
  }

  const char *to_string(result_e result) {
    switch (result) {
      case result_e::disabled:
        return "disabled";
      case result_e::unsupported:
        return "unsupported";
      case result_e::not_needed:
        return "not needed";
      case result_e::unlocked:
        return "unlocked";
      case result_e::timed_out:
        return "timed out";
      case result_e::signal_failed:
        return "signal failed";
    }
    return "unknown";
  }

  namespace {
    /**
     * @brief Lock the console session and log the outcome.
     *
     * @param why Reason, for the log.
     */
    void relock(const char *why) {
      const auto ok = default_platform().lock();
      BOOST_LOG(info) << "noah_unlock: locking the console session ("sv << why << "): "sv << (ok ? "ok"sv : "failed"sv);
    }
  }  // namespace

  result_e before_stream_request() {
    if (!config::stream.noah_unlock) {
      return result_e::disabled;
    }
    const auto platform = default_platform();
    const auto timeout = std::chrono::seconds {config::stream.noah_unlock_timeout};
    const auto start = std::chrono::steady_clock::now();
    int signals = 0;
    const auto result = wait_for_unlock(platform, timeout, POLL_INTERVAL, &signals);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    if (result == result_e::not_needed || result == result_e::unsupported) {
      BOOST_LOG(debug) << "noah_unlock: "sv << to_string(result);
      return result;
    }
    if (result == result_e::unlocked) {
      const auto generation = tracker().mark_unlocked();
      BOOST_LOG(info) << "noah_unlock: console session signed in and unlocked after "sv << ms << " ms ("sv << signals << " signals)"sv;
      task_pool.pushDelayed([generation]() {
        if (tracker().grace_expired(generation, config::stream.noah_unlock_relock)) {
          relock("no stream started after the unlock");
        }
      },
                            GRACE_PERIOD);
    } else {
      BOOST_LOG(warning) << "noah_unlock: console session still locked or signed out after "sv << ms << " ms ("sv << to_string(result) << ", "sv << signals << " signals); continuing without it"sv;
    }
    return result;
  }

  void stream_request_failed(result_e outcome, int sessions_running) {
    if (outcome != result_e::unlocked) {
      return;
    }
    if (tracker().request_failed(config::stream.noah_unlock_relock, sessions_running)) {
      relock("the stream request failed");
    }
  }

  void stream_started() {
    tracker().stream_started();
  }

  void streams_stopped() {
    if (tracker().streams_stopped(config::stream.noah_unlock_relock)) {
      relock("the stream ended");
    }
  }

}  // namespace noah_unlock
