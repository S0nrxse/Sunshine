/**
 * @file src/platform/windows/noah_unlock.cpp
 * @brief Windows operations for Sunshine-NOAH stream unlock (console state, trigger event, lock).
 */
// standard includes
#include <mutex>
#include <string>
#include <system_error>

// lib includes
#include <boost/process/v1.hpp>

// prevent clang format from "optimizing" the header include order
// clang-format off
#include <Windows.h>
#include <AclAPI.h>
#include <sddl.h>
#include <WtsApi32.h>
// clang-format on

// local includes
#include "noah_unlock.h"
#include "src/logging.h"
#include "src/platform/common.h"

using namespace std::literals;

namespace platf::noah_unlock {

  namespace {
    std::mutex event_mutex;  ///< Guards `event_handle`.
    HANDLE event_handle = nullptr;  ///< The trigger event, opened on first use and kept open.

    /**
     * @brief Create or open the trigger event with the SYSTEM-only security descriptor.
     *
     * Call with `event_mutex` held.
     *
     * @return The event handle, or `nullptr`.
     */
    HANDLE open_event() {
      if (event_handle) {
        return event_handle;
      }
      PSECURITY_DESCRIPTOR sd = nullptr;
      if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(EVENT_SDDL, SDDL_REVISION_1, &sd, nullptr)) {
        BOOST_LOG(error) << "noah_unlock: cannot build the event security descriptor: "sv << GetLastError();
        return nullptr;
      }
      SECURITY_ATTRIBUTES sa {sizeof(sa), sd, FALSE};
      HANDLE h = CreateEventW(&sa, TRUE, FALSE, EVENT_NAME);
      const auto err = GetLastError();
      LocalFree(sd);
      if (!h) {
        BOOST_LOG(error) << "noah_unlock: cannot create or open the trigger event: "sv << err;
        return nullptr;
      }
      if (err == ERROR_ALREADY_EXISTS) {
        // Someone created the name first. Only accept it if SYSTEM owns it, so a squatter cannot
        // hold a copy of the event that it could set.
        PSID owner = nullptr;
        PSECURITY_DESCRIPTOR existing = nullptr;
        bool ok = GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &existing) == ERROR_SUCCESS && owner && IsWellKnownSid(owner, WinLocalSystemSid);
        if (existing) {
          LocalFree(existing);
        }
        if (!ok) {
          BOOST_LOG(error) << "noah_unlock: the trigger event exists but is not owned by SYSTEM; refusing to use it"sv;
          CloseHandle(h);
          return nullptr;
        }
      }
      event_handle = h;
      return event_handle;
    }
  }  // namespace

  std::optional<::noah_unlock::console_state_t> console_state() {
    ::noah_unlock::console_state_t state {false, true};
    const DWORD session = WTSGetActiveConsoleSessionId();
    if (session == 0xFFFFFFFF) {
      // Between sessions (sign-out in progress): nothing to unlock yet, retry on the next poll.
      return state;
    }
    HANDLE token = nullptr;
    if (WTSQueryUserToken(session, &token)) {
      state.has_user_token = true;
      CloseHandle(token);
    }
    LPWSTR buffer = nullptr;
    DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx, &buffer, &bytes) || !buffer) {
      // Without a user it needs signing in whatever the flags say. With one, the state is unknown.
      return state.has_user_token ? std::nullopt : std::optional {state};
    }
    const auto *info = reinterpret_cast<const WTSINFOEXW *>(buffer);
    std::optional<::noah_unlock::console_state_t> result {state};
    if (info->Level == 1) {
      const auto flags = info->Data.WTSInfoExLevel1.SessionFlags;
      if (flags == WTS_SESSIONSTATE_UNLOCK) {
        result->locked = false;
      } else if (flags != WTS_SESSIONSTATE_LOCK && state.has_user_token) {
        result = std::nullopt;
      }
    } else if (state.has_user_token) {
      result = std::nullopt;
    }
    WTSFreeMemory(buffer);
    return result;
  }

  bool signal_provider() {
    std::lock_guard lg {event_mutex};
    HANDLE h = open_event();
    if (!h) {
      return false;
    }
    if (!SetEvent(h)) {
      BOOST_LOG(error) << "noah_unlock: SetEvent failed: "sv << GetLastError();
      return false;
    }
    return true;
  }

  void reset_signal() {
    std::lock_guard lg {event_mutex};
    if (event_handle) {
      ResetEvent(event_handle);
    }
  }

  bool lock_console() {
    boost::process::v1::environment env = boost::this_process::environment();
    auto working_dir = boost::filesystem::path();
    std::error_code ec;
    auto child = platf::run_command(false, false, "rundll32.exe user32.dll,LockWorkStation", working_dir, env, nullptr, ec, nullptr);
    if (ec) {
      BOOST_LOG(warning) << "noah_unlock: cannot run LockWorkStation as the console user: "sv << ec.message();
      return false;
    }
    child.detach();
    return true;
  }

}  // namespace platf::noah_unlock
