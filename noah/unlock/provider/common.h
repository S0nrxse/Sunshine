/**
 * @file noah/unlock/provider/common.h
 * @brief Shared by the NOAH stream-unlock credential provider and noah-unlock.exe: names, the
 *        trigger event, the stored credential (LSA private data), the lockout guard and the log.
 *
 * Nothing here ever logs or prints a password.
 */
#pragma once

// clang-format off
#include <windows.h>
// clang-format on

#include <string>

namespace noah {

  /// CLSID of the credential provider (generated for NOAH; not used by anything else).
  inline constexpr wchar_t PROVIDER_CLSID_STR[] = L"{BE7D013D-A7BD-47CD-80EF-4C12FF4C4981}";
  /// Same CLSID as a GUID.
  inline constexpr GUID PROVIDER_CLSID = {0xbe7d013d, 0xa7bd, 0x47cd, {0x80, 0xef, 0x4c, 0x12, 0xff, 0x4c, 0x49, 0x81}};
  /// Display name in the registry.
  inline constexpr wchar_t PROVIDER_NAME[] = L"NOAH Stream Unlock";

  /// Trigger event. Must match platf::noah_unlock::EVENT_NAME in src/platform/windows/noah_unlock.h.
  inline constexpr wchar_t EVENT_NAME[] = L"Global\\NoahStreamUnlock";
  /// Owner SYSTEM, protected DACL, only SYSTEM. Must match platf::noah_unlock::EVENT_SDDL.
  inline constexpr wchar_t EVENT_SDDL[] = L"O:SYD:P(A;;GA;;;SY)";

  /// LSA private data key. `L$` = local secret, never replicated, not readable by non-SYSTEM callers.
  inline constexpr wchar_t SECRET_KEY[] = L"L$NoahStreamUnlock";
  /// Non-secret state (lockout guard), HKLM: only administrators and SYSTEM can write.
  inline constexpr wchar_t STATE_KEY[] = L"SOFTWARE\\NOAH\\StreamUnlock";
  /// Log directory (created with a SYSTEM/Administrators-only DACL).
  inline constexpr wchar_t LOG_DIR[] = L"C:\\ProgramData\\NOAH\\stream-unlock";
  /// SDDL for the log directory and files.
  inline constexpr wchar_t LOG_DIR_SDDL[] = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";

  /// After this many attempts without a reported result, stop until the secret is set again.
  inline constexpr DWORD MAX_UNCONFIRMED = 3;

  /**
   * @brief Create or open the trigger event with the SYSTEM-only security descriptor.
   *
   * An existing event is accepted only if SYSTEM owns it.
   *
   * @param[out] error Win32 error on failure (optional).
   * @return The event handle, or `nullptr`.
   */
  HANDLE open_trigger_event(DWORD *error = nullptr);

  /**
   * @brief Store the credential as LSA private data.
   *
   * @param user Account name (local account).
   * @param password Password.
   * @return NTSTATUS-derived Win32 error, `ERROR_SUCCESS` on success.
   */
  DWORD store_secret(const std::wstring &user, const std::wstring &password);

  /**
   * @brief Load the credential. The caller must SecureZeroMemory the password when done.
   *
   * @param[out] user Account name.
   * @param[out] password Password.
   * @return `ERROR_SUCCESS`, `ERROR_FILE_NOT_FOUND` if none is stored, or another Win32 error.
   */
  DWORD load_secret(std::wstring &user, std::wstring &password);

  /**
   * @brief Delete the stored credential.
   *
   * @return `ERROR_SUCCESS` (also when none was stored) or a Win32 error.
   */
  DWORD clear_secret();

  /**
   * @brief Whether automatic attempts are stopped (a failed attempt, or too many unconfirmed ones).
   *
   * @return `true` if stopped.
   */
  bool lockout_active();

  /**
   * @brief Set or clear the lockout flag, and reset the unconfirmed-attempt counter.
   *
   * @param active New value.
   * @param reason Short reason, stored for `status`.
   */
  void set_lockout(bool active, const wchar_t *reason);

  /**
   * @brief Count an attempt whose result has not been reported yet.
   *
   * @return The new count.
   */
  DWORD add_unconfirmed();

  /**
   * @brief Reset the unconfirmed-attempt counter (a result was reported).
   */
  void clear_unconfirmed();

  /**
   * @brief Read a DWORD from the state key.
   *
   * @param name Value name.
   * @param fallback Value if missing.
   * @return The value.
   */
  DWORD read_state_dword(const wchar_t *name, DWORD fallback);

  /**
   * @brief Read a string from the state key.
   *
   * @param name Value name.
   * @return The value, or an empty string.
   */
  std::wstring read_state_string(const wchar_t *name);

  /**
   * @brief Append one line to provider.log with a timestamp, process id and component.
   *
   * @param component Short tag (`provider`, `tool`).
   * @param fmt printf-style format (wide).
   */
  void log(const wchar_t *component, const wchar_t *fmt, ...);

  /**
   * @brief Console session state as Sunshine sees it.
   */
  struct console_state_t {
    DWORD session;  ///< Active console session id, or 0xFFFFFFFF.
    bool has_user_token;  ///< WTSQueryUserToken succeeded (needs SeTcbPrivilege; false when not SYSTEM).
    DWORD flags;  ///< WTSINFOEX level 1 SessionFlags (0 locked, 1 unlocked, 0xFFFFFFFF unknown).
    std::wstring user;  ///< WTSUserName of the console session (empty at the sign-in screen).
  };

  /**
   * @brief Read the console session state.
   *
   * @return The state.
   */
  console_state_t console_state();

}  // namespace noah
