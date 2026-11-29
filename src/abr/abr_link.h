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
    std::atomic<int> applied_kbps {0};  ///< Bitrate the encoder last applied, or 0 before the first change.
    std::atomic<bool> unsupported {false};  ///< Set when the encoder cannot change its bitrate live.
  };

  /**
   * @brief Result of `apply_encoder_target()`.
   */
  enum class apply_result_e : int {
    none,  ///< Nothing to do.
    applied,  ///< A new bitrate was applied.
    unsupported,  ///< The encoder rejected the change; the link is now marked unsupported.
  };

  /**
   * @brief Apply the latest bitrate target to an encoder, if it changed.
   *
   * Called by the encode thread before each frame.
   *
   * @param link Shared link.
   * @param current_kbps Bitrate the encoder currently uses; updated when a change is applied.
   * @param set_bitrate Callback that reconfigures the encoder and returns whether it succeeded.
   * @return What happened.
   */
  inline apply_result_e apply_encoder_target(encoder_link_t &link, int &current_kbps, const std::function<bool(int)> &set_bitrate) {
    if (link.unsupported.load(std::memory_order_relaxed)) {
      return apply_result_e::none;
    }

    const auto target = link.target_kbps.load(std::memory_order_relaxed);
    if (target <= 0 || target == current_kbps) {
      return apply_result_e::none;
    }

    if (!set_bitrate(target)) {
      link.unsupported.store(true, std::memory_order_relaxed);
      return apply_result_e::unsupported;
    }

    current_kbps = target;
    link.applied_kbps.store(target, std::memory_order_relaxed);
    return apply_result_e::applied;
  }

}  // namespace abr
