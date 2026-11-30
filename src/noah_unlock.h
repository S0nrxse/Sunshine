/**
 * @file src/noah_unlock.h
 * @brief Sunshine-NOAH stream unlock: sign in or unlock the console session for a paired client.
 *
 * When `noah_unlock` is enabled and a verified paired client launches or resumes an app while the
 * console session is locked or signed out, Sunshine signals the NOAH credential provider
 * (noah/unlock/provider) through a SYSTEM-only named event and waits until the session is signed in
 * and unlocked. When the last stream session of a client that unlocked the PC ends, the session is
 * locked again (`noah_unlock_relock`). See noah/unlock/README.md.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>

namespace noah_unlock {

  /**
   * @brief State of the active console session, as far as stream unlock cares.
   */
  struct console_state_t {
    bool has_user_token;  ///< A user is signed in to the console session (WTSQueryUserToken succeeds).
    bool locked;  ///< The console session is locked, or no user desktop is available.
  };

  /**
   * @brief Whether a console state needs the credential provider to sign in or unlock.
   *
   * @param state The console state.
   * @return `true` if no user is signed in or the session is locked.
   */
  bool needs_unlock(const console_state_t &state);

  /**
   * @brief Outcome of one unlock attempt.
   */
  enum class result_e {
    disabled,  ///< `noah_unlock` is disabled.
    unsupported,  ///< This platform has no stream unlock (not Windows), or the state is unknown.
    not_needed,  ///< The session was already signed in and unlocked.
    unlocked,  ///< The session was locked or signed out, and is now signed in and unlocked.
    timed_out,  ///< The session was still locked or signed out when the timeout expired.
    signal_failed,  ///< The trigger event could not be created or set.
  };

  /**
   * @brief Platform operations used by stream unlock. Tests replace them.
   */
  struct platform_t {
    std::function<std::optional<console_state_t>()> probe;  ///< Read the console state, or `std::nullopt` if unknown.
    std::function<bool()> signal;  ///< Set the trigger event. Returns `false` on error.
    std::function<void()> reset;  ///< Reset the trigger event, so a stale signal cannot unlock a later lock.
    std::function<bool()> lock;  ///< Lock the console session. Returns `false` on error.
    std::function<void(std::chrono::milliseconds)> sleep;  ///< Wait between polls.
  };

  /**
   * @brief Platform operations for this build: Windows WTS and the named event, no-ops elsewhere.
   *
   * @return The platform operations.
   */
  platform_t default_platform();

  /**
   * @brief Signal the provider until the session is signed in and unlocked, or until the timeout.
   *
   * Polls the console state every @p interval. While it needs an unlock it sets the trigger event
   * again on each poll. The event is reset when the function returns, whatever the outcome.
   *
   * @param platform Platform operations.
   * @param timeout How long to wait in total.
   * @param interval Time between polls (at least 1 ms).
   * @param[out] signals Number of times the event was set, if not `nullptr`.
   * @return `not_needed`, `unlocked`, `timed_out`, `signal_failed` or `unsupported`.
   */
  result_e wait_for_unlock(const platform_t &platform, std::chrono::milliseconds timeout, std::chrono::milliseconds interval, int *signals = nullptr);

  /**
   * @brief Remembers whether a stream unlocked the session, and decides when to lock it again.
   *
   * Thread-safe. Each unlock starts a new generation, so a grace timer from an older unlock cannot
   * lock a session that a newer stream unlocked.
   */
  class tracker_t {
  public:
    /**
     * @brief Record that a stream request unlocked the session.
     *
     * @return The generation of this unlock, for `grace_expired()`.
     */
    std::uint64_t mark_unlocked();

    /**
     * @brief Record that a stream session started.
     */
    void stream_started();

    /**
     * @brief The last stream session ended.
     *
     * @param relock Value of `noah_unlock_relock`.
     * @return `true` if the session should be locked now.
     */
    bool streams_stopped(bool relock);

    /**
     * @brief A launch or resume request that unlocked the session failed, and no stream is running.
     *
     * @param relock Value of `noah_unlock_relock`.
     * @param sessions_running Number of stream sessions currently running or being set up.
     * @return `true` if the session should be locked now.
     */
    bool request_failed(bool relock, int sessions_running);

    /**
     * @brief The grace period after an unlock expired.
     *
     * @param generation Generation returned by `mark_unlocked()`.
     * @param relock Value of `noah_unlock_relock`.
     * @return `true` if no stream started since that unlock and the session should be locked now.
     */
    bool grace_expired(std::uint64_t generation, bool relock);

    /**
     * @brief Whether the session is currently marked as unlocked by a stream.
     *
     * @return `true` if a stream unlocked the session and it has not been locked again.
     */
    bool stream_unlocked() const;

  private:
    mutable std::mutex mutex_;  ///< Guards the fields below.
    bool unlocked_ {false};  ///< A stream unlocked the session.
    bool stream_seen_ {false};  ///< A stream session started since the unlock.
    std::uint64_t generation_ {0};  ///< Generation of the last unlock.
  };

  /**
   * @brief The process-wide tracker.
   *
   * @return The tracker.
   */
  tracker_t &tracker();

  /**
   * @brief Called by the launch and resume handlers (verified paired clients only) before the app starts.
   *
   * No-op unless `noah_unlock` is enabled. Blocks for at most `noah_unlock_timeout` seconds.
   *
   * @return The outcome.
   */
  result_e before_stream_request();

  /**
   * @brief Called when a launch or resume request finished with an error status.
   *
   * @param outcome Value returned by `before_stream_request()` for this request.
   * @param sessions_running Number of stream sessions currently running or being set up.
   */
  void stream_request_failed(result_e outcome, int sessions_running);

  /**
   * @brief Called when a stream session starts.
   */
  void stream_started();

  /**
   * @brief Called when the last stream session ended. Locks the session if a stream unlocked it.
   */
  void streams_stopped();

  /**
   * @brief Name of an outcome, for logs.
   *
   * @param result The outcome.
   * @return A short lowercase name.
   */
  const char *to_string(result_e result);

}  // namespace noah_unlock
