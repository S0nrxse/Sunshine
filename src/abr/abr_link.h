/**
 * @file src/abr/abr_link.h
 * @brief Thread-safe hand-off of ABR bitrate targets from the control thread to the encode thread.
 */
#pragma once

// standard includes
#include <atomic>
#include <functional>

namespace abr {

  /**
   * @brief Shared state between the ABR controller (control thread) and the encoder (encode thread).
   *
   * The control thread writes `target_kbps`; the encode thread applies it between
   * frames and reports back through `applied_kbps` and `unsupported`. All fields are
   * atomics, so no lock is needed and the latest target always wins.
   */
  struct encoder_link_t {
    std::atomic<int> target_kbps {0};  ///< Requested encoder bitrate, or 0 for "keep the initial bitrate".
    std::atomic<int> applied_kbps {0};  ///< Bitrate the encoder runs at: the last one applied, or 0 before the first change.
    std::atomic<bool> unsupported {false};  ///< Set once the encoder's bitrate is fixed (at `applied_kbps`, or the initial bitrate if 0).
  };

  /**
   * @brief Retry state of `apply_encoder_target()`, owned by the encode thread.
   */
  struct apply_state_t {
    bool ever_applied = false;  ///< Whether any live change succeeded.
    int failures = 0;  ///< Consecutive failed changes since the last success.
    int skip = 0;  ///< Calls (frames) to wait before the next attempt.
  };

  /**
   * @brief Result of `apply_encoder_target()`.
   */
  enum class apply_result_e : int {
    none,  ///< Nothing to do (or waiting before a retry).
    applied,  ///< A new bitrate was applied.
    retrying,  ///< The change failed after earlier successes; it will be retried.
    unsupported,  ///< The encoder's bitrate is now fixed; the link is marked unsupported.
  };

  /**
   * @brief Attempts at a failing change after an earlier success, before giving up.
   */
  constexpr int apply_max_failures = 4;

  /**
   * @brief Frames to wait after the first failure; doubled after each further one.
   *
   * At 60 fps the retries come after 0.25, 0.5 and 1 s.
   */
  constexpr int apply_backoff_frames = 15;

  /**
   * @brief Apply the latest bitrate target to an encoder, if it changed.
   *
   * Called by the encode thread before each frame.
   *
   * - The first failure, before any change succeeded, means the encoder cannot change its
   *   bitrate live: the link is marked unsupported at the initial bitrate.
   * - A failure after an earlier success is retried, waiting `apply_backoff_frames` frames,
   *   doubled each time. After `apply_max_failures` failures in a row the encoder is set back to
   *   `initial_kbps`. The link is then marked unsupported at the bitrate the encoder actually runs
   *   at: `initial_kbps` if that change succeeded, otherwise the last bitrate that did.
   *
   * @param link Shared link.
   * @param state Retry state, kept by the caller across calls.
   * @param current_kbps Bitrate the encoder currently uses; updated when a change is applied.
   * @param initial_kbps Bitrate the encoder was created with.
   * @param set_bitrate Callback that reconfigures the encoder and returns whether it succeeded.
   * @return What happened.
   */
  inline apply_result_e apply_encoder_target(encoder_link_t &link, apply_state_t &state, int &current_kbps, int initial_kbps, const std::function<bool(int)> &set_bitrate) {
    if (link.unsupported.load(std::memory_order_relaxed)) {
      return apply_result_e::none;
    }

    const auto target = link.target_kbps.load(std::memory_order_relaxed);
    if (target <= 0 || target == current_kbps) {
      state.failures = 0;
      state.skip = 0;
      return apply_result_e::none;
    }
    if (state.skip > 0) {
      --state.skip;
      return apply_result_e::none;
    }

    if (set_bitrate(target)) {
      current_kbps = target;
      state.ever_applied = true;
      state.failures = 0;
      link.applied_kbps.store(target, std::memory_order_relaxed);
      return apply_result_e::applied;
    }

    if (state.ever_applied && ++state.failures < apply_max_failures) {
      state.skip = apply_backoff_frames << (state.failures - 1);
      return apply_result_e::retrying;
    }

    // Give up: fix the bitrate where the encoder really is, preferably at its creation value
    if (state.ever_applied && current_kbps != initial_kbps && initial_kbps > 0 && set_bitrate(initial_kbps)) {
      current_kbps = initial_kbps;
    }
    link.applied_kbps.store(current_kbps, std::memory_order_relaxed);
    link.unsupported.store(true, std::memory_order_release);
    return apply_result_e::unsupported;
  }

}  // namespace abr
