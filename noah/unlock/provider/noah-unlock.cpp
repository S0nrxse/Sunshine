/**
 * @file noah/unlock/provider/noah-unlock.cpp
 * @brief Setup and test tool for the NOAH stream-unlock credential provider.
 *
 *   noah-unlock set <user>      read the password from stdin, validate it, store it (LSA secret)
 *   noah-unlock clear           delete the stored credential
 *   noah-unlock status          configured?, lockout, registration, console state (never the secret)
 *   noah-unlock state           console session state (one line)
 *   noah-unlock signal [sec]    set the trigger like Sunshine does, until unlocked (SYSTEM only)
 *   noah-unlock register <dll>  register the provider DLL (HKLM + HKCR)
 *   noah-unlock unregister      remove both registrations
 *
 * The password is read only from stdin, never from the command line, and is never printed.
 */
// clang-format off
#include <windows.h>
#include <wtsapi32.h>
// clang-format on

#include "common.h"

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace {

  constexpr wchar_t TAG[] = L"tool";  ///< Log component.

  /// HKLM credential provider registration.
  const std::wstring CP_KEY = std::wstring {L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\"} + noah::PROVIDER_CLSID_STR;
  /// COM registration (HKLM\SOFTWARE\Classes is HKCR for machine-wide classes).
  const std::wstring CLSID_KEY = std::wstring {L"SOFTWARE\\Classes\\CLSID\\"} + noah::PROVIDER_CLSID_STR;

  /**
   * @brief Print usage.
   *
   * @return Exit code 2.
   */
  int usage() {
    fwprintf(stderr, L"usage: noah-unlock set <user> | clear | status | state | signal [seconds] | register <dll> | unregister\n");
    return 2;
  }

  /**
   * @brief Text for a Win32 error.
   *
   * @param err Error.
   * @return Message.
   */
  std::wstring err_text(DWORD err) {
    wchar_t *buf = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::wstring s = buf ? buf : L"";
    if (buf) {
      LocalFree(buf);
    }
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) {
      s.pop_back();
    }
    return std::to_wstring(err) + L" (" + s + L")";
  }

  /**
   * @brief Read all of stdin as bytes.
   *
   * @return The bytes.
   */
  std::vector<char> read_stdin() {
    std::vector<char> data;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (in == INVALID_HANDLE_VALUE || in == nullptr) {
      return data;
    }
    char buf[256];
    DWORD got = 0;
    while (ReadFile(in, buf, sizeof(buf), &got, nullptr) && got > 0) {
      data.insert(data.end(), buf, buf + got);
      if (data.size() > 4096) {
        break;
      }
    }
    SecureZeroMemory(buf, sizeof(buf));
    return data;
  }

  /**
   * @brief Text of a WTS session flag.
   *
   * @param flags SessionFlags.
   * @return `locked`, `unlocked` or `unknown`.
   */
  const wchar_t *flags_text(DWORD flags) {
    return flags == 0 ? L"locked" : flags == 1 ? L"unlocked" :
                                                 L"unknown";
  }

  /**
   * @brief Print the console state on one line.
   *
   * @param s State.
   */
  void print_state(const noah::console_state_t &s) {
    wprintf(L"session=%lu user_token=%ls wts=%ls signed_in=%ls\n", s.session, s.has_user_token ? L"yes" : L"no", flags_text(s.flags), s.user.empty() ? L"no" : L"yes");
  }

  /**
   * @brief `set <user>`.
   *
   * @param user Account name.
   * @return Exit code.
   */
  int cmd_set(const std::wstring &user) {
    std::vector<char> raw = read_stdin();
    size_t n = raw.size();
    if (n >= 1 && raw[n - 1] == '\n') {
      --n;
    }
    if (n >= 1 && raw[n - 1] == '\r') {
      --n;
    }
    if (n == 0) {
      SecureZeroMemory(raw.data(), raw.size());
      fwprintf(stderr, L"no password on stdin\n");
      return 1;
    }
    const int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data(), static_cast<int>(n), nullptr, 0);
    if (wlen <= 0) {
      SecureZeroMemory(raw.data(), raw.size());
      fwprintf(stderr, L"password on stdin is not valid UTF-8\n");
      return 1;
    }
    std::wstring password(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, raw.data(), static_cast<int>(n), password.data(), wlen);
    SecureZeroMemory(raw.data(), raw.size());

    // Validate before storing, so a typo cannot become repeated failed logons.
    HANDLE token = nullptr;
    const BOOL ok = LogonUserW(user.c_str(), L".", password.c_str(), LOGON32_LOGON_NETWORK, LOGON32_PROVIDER_DEFAULT, &token);
    const DWORD logon_err = ok ? ERROR_SUCCESS : GetLastError();
    if (token) {
      CloseHandle(token);
    }
    if (!ok) {
      SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
      fwprintf(stderr, L"the password was not accepted for that user: %ls; nothing stored\n", err_text(logon_err).c_str());
      noah::log(TAG, L"set: validation failed (%lu); nothing stored", logon_err);
      return 1;
    }
    const DWORD err = noah::store_secret(user, password);
    SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    if (err != ERROR_SUCCESS) {
      fwprintf(stderr, L"LsaStorePrivateData failed: %ls\n", err_text(err).c_str());
      return 1;
    }
    noah::set_lockout(false, L"credential set");
    noah::log(TAG, L"set: credential validated and stored; lockout cleared");
    wprintf(L"stored: credential validated (LogonUser network logon) and saved as LSA private data; lockout cleared\n");
    return 0;
  }

  /**
   * @brief `clear`.
   *
   * @return Exit code.
   */
  int cmd_clear() {
    const DWORD err = noah::clear_secret();
    if (err != ERROR_SUCCESS) {
      fwprintf(stderr, L"clear failed: %ls\n", err_text(err).c_str());
      return 1;
    }
    noah::log(TAG, L"clear: credential deleted");
    wprintf(L"cleared\n");
    return 0;
  }

  /**
   * @brief Whether a registry key exists.
   *
   * @param path Path under HKLM.
   * @return `true` if it exists.
   */
  bool key_exists(const std::wstring &path) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
      return false;
    }
    RegCloseKey(k);
    return true;
  }

  /**
   * @brief `status`.
   *
   * @return Exit code.
   */
  int cmd_status() {
    std::wstring user;
    std::wstring password;
    const DWORD err = noah::load_secret(user, password);
    SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    const bool configured = noah::read_state_dword(L"Configured", 0) != 0;
    wprintf(L"configured: %ls (since %ls)\n", configured ? L"yes" : L"no", noah::read_state_string(L"ConfiguredAt").c_str());
    if (err == ERROR_SUCCESS) {
      wprintf(L"secret: present and readable by this account\n");
    } else if (err == ERROR_FILE_NOT_FOUND) {
      wprintf(L"secret: absent\n");
    } else {
      wprintf(L"secret: not readable by this account (%ls)\n", err_text(err).c_str());
    }
    wprintf(L"lockout: %ls (%ls, %ls)\n", noah::lockout_active() ? L"ACTIVE" : L"no", noah::read_state_string(L"LockoutReason").c_str(), noah::read_state_string(L"LockoutChangedAt").c_str());
    wprintf(L"unconfirmed attempts: %lu\n", noah::read_state_dword(L"Unconfirmed", 0));
    wprintf(L"registered: provider=%ls com=%ls\n", key_exists(CP_KEY) ? L"yes" : L"no", key_exists(CLSID_KEY + L"\\InprocServer32") ? L"yes" : L"no");
    wprintf(L"console: ");
    print_state(noah::console_state());
    return 0;
  }

  /**
   * @brief `signal [seconds]`: what Sunshine does, for tests.
   *
   * @param seconds Timeout.
   * @return 0 if the session ends up signed in and unlocked.
   */
  int cmd_signal(int seconds) {
    DWORD err = 0;
    HANDLE ev = noah::open_trigger_event(&err);
    if (!ev) {
      fwprintf(stderr, L"cannot open the trigger event: %ls (only SYSTEM can)\n", err_text(err).c_str());
      return 1;
    }
    const ULONGLONG start = GetTickCount64();
    auto s = noah::console_state();
    wprintf(L"before: ");
    print_state(s);
    int signals = 0;
    bool done = s.has_user_token && s.flags == 1;
    while (!done && GetTickCount64() - start < static_cast<ULONGLONG>(seconds) * 1000) {
      SetEvent(ev);
      ++signals;
      Sleep(500);
      s = noah::console_state();
      done = s.has_user_token && s.flags == 1;
    }
    ResetEvent(ev);
    CloseHandle(ev);
    wprintf(L"after %llu ms, %d signals: ", GetTickCount64() - start, signals);
    print_state(s);
    noah::log(TAG, L"signal: %d signals, %ls", signals, done ? L"signed in and unlocked" : L"still locked or signed out");
    return done ? 0 : 1;
  }

  /**
   * @brief Set a string value (default value if `name` is null).
   *
   * @param path Key under HKLM.
   * @param name Value name or `nullptr`.
   * @param value Data.
   * @return Win32 error.
   */
  DWORD set_value(const std::wstring &path, const wchar_t *name, const std::wstring &value) {
    HKEY k = nullptr;
    DWORD err = RegCreateKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k, nullptr);
    if (err != ERROR_SUCCESS) {
      return err;
    }
    err = RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return err;
  }

  /**
   * @brief `register <dll>`.
   *
   * @param dll Full path of the provider DLL.
   * @return Exit code.
   */
  int cmd_register(const std::wstring &dll) {
    if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) {
      fwprintf(stderr, L"%ls does not exist\n", dll.c_str());
      return 1;
    }
    DWORD err = set_value(CLSID_KEY, nullptr, noah::PROVIDER_NAME);
    if (err == ERROR_SUCCESS) {
      err = set_value(CLSID_KEY + L"\\InprocServer32", nullptr, dll);
    }
    if (err == ERROR_SUCCESS) {
      err = set_value(CLSID_KEY + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
    }
    if (err == ERROR_SUCCESS) {
      err = set_value(CP_KEY, nullptr, noah::PROVIDER_NAME);
    }
    if (err != ERROR_SUCCESS) {
      fwprintf(stderr, L"registration failed: %ls\n", err_text(err).c_str());
      return 1;
    }
    noah::log(TAG, L"register: %ls", dll.c_str());
    wprintf(L"registered %ls as %ls\n", dll.c_str(), noah::PROVIDER_CLSID_STR);
    return 0;
  }

  /**
   * @brief `unregister`.
   *
   * @return Exit code.
   */
  int cmd_unregister() {
    // The credential provider entry first: without it LogonUI no longer loads the DLL.
    LSTATUS a = RegDeleteTreeW(HKEY_LOCAL_MACHINE, CP_KEY.c_str());
    LSTATUS b = RegDeleteTreeW(HKEY_LOCAL_MACHINE, CLSID_KEY.c_str());
    const bool ok = (a == ERROR_SUCCESS || a == ERROR_FILE_NOT_FOUND) && (b == ERROR_SUCCESS || b == ERROR_FILE_NOT_FOUND);
    noah::log(TAG, L"unregister: provider %ld, com %ld", static_cast<long>(a), static_cast<long>(b));
    wprintf(L"unregistered (provider %ls, com %ls)\n", a == ERROR_SUCCESS ? L"removed" : L"absent", b == ERROR_SUCCESS ? L"removed" : L"absent");
    return ok ? 0 : 1;
  }

}  // namespace

/**
 * @brief Entry point.
 *
 * @param argc Argument count.
 * @param argv Arguments.
 * @return Exit code.
 */
int wmain(int argc, wchar_t **argv) {
  if (argc < 2) {
    return usage();
  }
  const std::wstring cmd = argv[1];
  if (cmd == L"set" && argc == 3) {
    return cmd_set(argv[2]);
  }
  if (cmd == L"clear" && argc == 2) {
    return cmd_clear();
  }
  if (cmd == L"status" && argc == 2) {
    return cmd_status();
  }
  if (cmd == L"state" && argc == 2) {
    print_state(noah::console_state());
    return 0;
  }
  if (cmd == L"signal" && argc <= 3) {
    const int seconds = argc == 3 ? _wtoi(argv[2]) : 45;
    return cmd_signal(seconds > 0 ? seconds : 45);
  }
  if (cmd == L"register" && argc == 3) {
    return cmd_register(argv[2]);
  }
  if (cmd == L"unregister" && argc == 2) {
    return cmd_unregister();
  }
  return usage();
}
