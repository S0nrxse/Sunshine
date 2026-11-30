/**
 * @file src/platform/windows/noah_unlock.h
 * @brief Windows operations for Sunshine-NOAH stream unlock (console state, trigger event, lock).
 */
#pragma once

// standard includes
#include <optional>

// local includes
#include "src/noah_unlock.h"

namespace platf::noah_unlock {

  /**
   * @brief Name of the trigger event shared with the NOAH credential provider.
   *
   * Must match `NOAH_UNLOCK_EVENT_NAME` in noah/unlock/provider/common.h.
   */
  inline constexpr wchar_t EVENT_NAME[] = L"Global\\NoahStreamUnlock";

  /**
   * @brief Security descriptor of the trigger event: owner SYSTEM, only SYSTEM has access.
   *
   * Must match `NOAH_UNLOCK_EVENT_SDDL` in noah/unlock/provider/common.h.
   */
  inline constexpr wchar_t EVENT_SDDL[] = L"O:SYD:P(A;;GA;;;SY)";

  /**
   * @brief Read the state of the active console session.
   *
   * @return The state, or `std::nullopt` if it cannot be determined (then nothing is done).
   */
  std::optional<::noah_unlock::console_state_t> console_state();

  /**
   * @brief Create or open the trigger event and set it.
   *
   * Refuses an existing event whose owner is not SYSTEM (a squatted name).
   *
   * @return `true` if the event was set.
   */
  bool signal_provider();

  /**
   * @brief Reset the trigger event if it exists.
   */
  void reset_signal();

  /**
   * @brief Lock the console session: runs `rundll32.exe user32.dll,LockWorkStation` as the console user.
   *
   * @return `true` if the command started.
   */
  bool lock_console();

}  // namespace platf::noah_unlock
