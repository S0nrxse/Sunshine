/**
 * @file noah/unlock/provider/common.cpp
 * @brief Shared helpers for the NOAH stream-unlock credential provider and noah-unlock.exe.
 */
// clang-format off
#include <windows.h>
#include <aclapi.h>
#include <ntsecapi.h>
#include <sddl.h>
#include <wtsapi32.h>
// clang-format on

#include <cstdarg>
#include <cstdio>
#include <vector>

#include "common.h"

namespace noah {

  namespace {
    /**
     * @brief Open the LSA policy with the given access.
     *
     * @param access Desired access.
     * @param[out] policy Policy handle.
     * @return Win32 error.
     */
    DWORD open_policy(ACCESS_MASK access, LSA_HANDLE &policy) {
      LSA_OBJECT_ATTRIBUTES oa {};
      const NTSTATUS st = LsaOpenPolicy(nullptr, &oa, access, &policy);
      return LsaNtStatusToWinError(st);
    }

    /**
     * @brief Build an LSA_UNICODE_STRING over a wide string (no copy).
     *
     * @param s The string.
     * @return The view.
     */
    LSA_UNICODE_STRING lsa_view(const std::wstring &s) {
      LSA_UNICODE_STRING u;
      u.Buffer = const_cast<PWSTR>(s.c_str());
      u.Length = static_cast<USHORT>(s.size() * sizeof(wchar_t));
      u.MaximumLength = u.Length;
      return u;
    }

    /**
     * @brief Open (create) the state key for writing.
     *
     * @return The key, or `nullptr`.
     */
    HKEY open_state_write() {
      HKEY key = nullptr;
      if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, STATE_KEY, 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE | KEY_WOW64_64KEY, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return nullptr;
      }
      return key;
    }

    /**
     * @brief Write a DWORD to the state key.
     *
     * @param name Value name.
     * @param value Value.
     */
    void write_state_dword(const wchar_t *name, DWORD value) {
      if (HKEY key = open_state_write()) {
        RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE *>(&value), sizeof(value));
        RegCloseKey(key);
      }
    }

    /**
     * @brief Write a string to the state key.
     *
     * @param name Value name.
     * @param value Value.
     */
    void write_state_string(const wchar_t *name, const std::wstring &value) {
      if (HKEY key = open_state_write()) {
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE *>(value.c_str()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
      }
    }

    /**
     * @brief Current local time as ISO-8601 text.
     *
     * @return The timestamp.
     */
    std::wstring now_text() {
      SYSTEMTIME t;
      GetLocalTime(&t);
      wchar_t buf[64];
      swprintf(buf, 64, L"%04u-%02u-%02uT%02u:%02u:%02u.%03u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
      return buf;
    }

    /**
     * @brief Create the log directory with its restricted DACL if it does not exist.
     */
    void ensure_log_dir() {
      CreateDirectoryW(L"C:\\ProgramData\\NOAH", nullptr);
      PSECURITY_DESCRIPTOR sd = nullptr;
      if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(LOG_DIR_SDDL, SDDL_REVISION_1, &sd, nullptr)) {
        return;
      }
      SECURITY_ATTRIBUTES sa {sizeof(sa), sd, FALSE};
      CreateDirectoryW(LOG_DIR, &sa);
      LocalFree(sd);
    }
  }  // namespace

  HANDLE open_trigger_event(DWORD *error) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(EVENT_SDDL, SDDL_REVISION_1, &sd, nullptr)) {
      if (error) {
        *error = GetLastError();
      }
      return nullptr;
    }
    SECURITY_ATTRIBUTES sa {sizeof(sa), sd, FALSE};
    HANDLE h = CreateEventW(&sa, TRUE, FALSE, EVENT_NAME);
    const DWORD err = GetLastError();
    LocalFree(sd);
    if (!h) {
      if (error) {
        *error = err;
      }
      return nullptr;
    }
    if (err == ERROR_ALREADY_EXISTS) {
      PSID owner = nullptr;
      PSECURITY_DESCRIPTOR existing = nullptr;
      const bool ok = GetSecurityInfo(h, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &existing) == ERROR_SUCCESS && owner && IsWellKnownSid(owner, WinLocalSystemSid);
      if (existing) {
        LocalFree(existing);
      }
      if (!ok) {
        CloseHandle(h);
        if (error) {
          *error = ERROR_INVALID_OWNER;
        }
        return nullptr;
      }
    }
    if (error) {
      *error = ERROR_SUCCESS;
    }
    return h;
  }

  DWORD store_secret(const std::wstring &user, const std::wstring &password) {
    LSA_HANDLE policy = nullptr;
    DWORD err = open_policy(POLICY_CREATE_SECRET, policy);
    if (err != ERROR_SUCCESS) {
      return err;
    }
    std::wstring blob;
    blob.reserve(user.size() + 1 + password.size());
    blob.append(user);
    blob.push_back(L'\0');
    blob.append(password);
    const std::wstring key {SECRET_KEY};
    LSA_UNICODE_STRING k = lsa_view(key);
    LSA_UNICODE_STRING v = lsa_view(blob);
    err = LsaNtStatusToWinError(LsaStorePrivateData(policy, &k, &v));
    SecureZeroMemory(blob.data(), blob.size() * sizeof(wchar_t));
    LsaClose(policy);
    if (err == ERROR_SUCCESS) {
      write_state_dword(L"Configured", 1);
      write_state_string(L"ConfiguredAt", now_text());
    }
    return err;
  }

  DWORD load_secret(std::wstring &user, std::wstring &password) {
    user.clear();
    password.clear();
    LSA_HANDLE policy = nullptr;
    DWORD err = open_policy(POLICY_GET_PRIVATE_INFORMATION, policy);
    if (err != ERROR_SUCCESS) {
      return err;
    }
    const std::wstring key {SECRET_KEY};
    LSA_UNICODE_STRING k = lsa_view(key);
    PLSA_UNICODE_STRING data = nullptr;
    err = LsaNtStatusToWinError(LsaRetrievePrivateData(policy, &k, &data));
    LsaClose(policy);
    if (err != ERROR_SUCCESS) {
      return err;
    }
    if (!data || !data->Buffer || data->Length == 0) {
      if (data) {
        LsaFreeMemory(data);
      }
      return ERROR_FILE_NOT_FOUND;
    }
    const size_t n = data->Length / sizeof(wchar_t);
    size_t sep = 0;
    while (sep < n && data->Buffer[sep] != L'\0') {
      ++sep;
    }
    if (sep == 0 || sep >= n) {
      err = ERROR_INVALID_DATA;
    } else {
      user.assign(data->Buffer, sep);
      password.assign(data->Buffer + sep + 1, n - sep - 1);
    }
    SecureZeroMemory(data->Buffer, data->Length);
    LsaFreeMemory(data);
    return err;
  }

  DWORD clear_secret() {
    LSA_HANDLE policy = nullptr;
    DWORD err = open_policy(POLICY_CREATE_SECRET, policy);
    if (err != ERROR_SUCCESS) {
      return err;
    }
    const std::wstring key {SECRET_KEY};
    LSA_UNICODE_STRING k = lsa_view(key);
    err = LsaNtStatusToWinError(LsaStorePrivateData(policy, &k, nullptr));
    LsaClose(policy);
    if (err == ERROR_FILE_NOT_FOUND) {
      err = ERROR_SUCCESS;
    }
    if (err == ERROR_SUCCESS) {
      write_state_dword(L"Configured", 0);
    }
    return err;
  }

  DWORD read_state_dword(const wchar_t *name, DWORD fallback) {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, STATE_KEY, name, RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY, nullptr, &value, &size) != ERROR_SUCCESS) {
      return fallback;
    }
    return value;
  }

  std::wstring read_state_string(const wchar_t *name) {
    wchar_t buf[512];
    DWORD size = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, STATE_KEY, name, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buf, &size) != ERROR_SUCCESS) {
      return {};
    }
    return buf;
  }

  bool lockout_active() {
    return read_state_dword(L"Lockout", 0) != 0;
  }

  void set_lockout(bool active, const wchar_t *reason) {
    write_state_dword(L"Lockout", active ? 1 : 0);
    write_state_dword(L"Unconfirmed", 0);
    write_state_string(L"LockoutReason", reason ? reason : L"");
    write_state_string(L"LockoutChangedAt", now_text());
  }

  DWORD add_unconfirmed() {
    const DWORD n = read_state_dword(L"Unconfirmed", 0) + 1;
    write_state_dword(L"Unconfirmed", n);
    return n;
  }

  void clear_unconfirmed() {
    write_state_dword(L"Unconfirmed", 0);
  }

  void log(const wchar_t *component, const wchar_t *fmt, ...) {
    wchar_t msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vswprintf(msg, 1024, fmt, ap);
    va_end(ap);
    wchar_t line[1200];
    swprintf(line, 1200, L"%ls [%lu] %ls: %ls\r\n", now_text().c_str(), GetCurrentProcessId(), component, msg);

    const int len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) {
      return;
    }
    std::vector<char> utf8(len);
    WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), len, nullptr, nullptr);

    ensure_log_dir();
    const std::wstring path = std::wstring {LOG_DIR} + L"\\provider.log";
    HANDLE f = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
      return;
    }
    DWORD written = 0;
    WriteFile(f, utf8.data(), static_cast<DWORD>(len - 1), &written, nullptr);
    CloseHandle(f);
  }

  console_state_t console_state() {
    console_state_t s {WTSGetActiveConsoleSessionId(), false, 0xFFFFFFFF, {}};
    if (s.session == 0xFFFFFFFF) {
      return s;
    }
    HANDLE token = nullptr;
    if (WTSQueryUserToken(s.session, &token)) {
      s.has_user_token = true;
      CloseHandle(token);
    }
    LPWSTR buffer = nullptr;
    DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, s.session, WTSSessionInfoEx, &buffer, &bytes) && buffer) {
      const auto *info = reinterpret_cast<const WTSINFOEXW *>(buffer);
      if (info->Level == 1) {
        s.flags = static_cast<DWORD>(info->Data.WTSInfoExLevel1.SessionFlags);
        s.user = info->Data.WTSInfoExLevel1.UserName;
      }
      WTSFreeMemory(buffer);
    }
    return s;
  }

}  // namespace noah
