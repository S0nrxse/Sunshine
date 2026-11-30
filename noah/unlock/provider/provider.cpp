/**
 * @file noah/unlock/provider/provider.cpp
 * @brief NOAH stream-unlock credential provider (LogonUI, CPUS_LOGON and CPUS_UNLOCK_WORKSTATION).
 *
 * Shows no tile until the SYSTEM-only event `Global\NoahStreamUnlock` is set. Then it offers one
 * credential with auto-logon, built from the credential stored by `noah-unlock.exe set` (LSA
 * private data). One attempt per trigger; a failed attempt stops all further automatic attempts
 * until the secret is set again. Every error means "no credential"; nothing throws across COM.
 */
// clang-format off
#include <windows.h>
#include <ntsecapi.h>
#include <shlwapi.h>
#include <wincred.h>
#include <initguid.h>
#include <credentialprovider.h>
// clang-format on

#include "common.h"

#include <atomic>
#include <cstring>
#include <new>
#include <string>

namespace {

  constexpr NTSTATUS STATUS_OK = 0;  ///< NTSTATUS success.
  constexpr wchar_t TAG[] = L"provider";  ///< Log component.

  HINSTANCE g_module = nullptr;  ///< This DLL.
  std::atomic<long> g_refs {0};  ///< Live objects plus server locks.

  /**
   * @brief Duplicate a string into CoTaskMem (what LogonUI frees).
   *
   * @param s Source.
   * @param[out] out Copy.
   * @return HRESULT.
   */
  HRESULT co_dup(const wchar_t *s, PWSTR *out) {
    if (!out) {
      return E_INVALIDARG;
    }
    const size_t bytes = (wcslen(s) + 1) * sizeof(wchar_t);
    *out = static_cast<PWSTR>(CoTaskMemAlloc(bytes));
    if (!*out) {
      return E_OUTOFMEMORY;
    }
    memcpy(*out, s, bytes);
    return S_OK;
  }

  /**
   * @brief Pack a KERB_INTERACTIVE_UNLOCK_LOGON with relative buffer offsets, as LogonUI expects.
   *
   * @param cpus Usage scenario (logon or unlock).
   * @param domain Domain (the computer name for a local account).
   * @param user User name.
   * @param password Password (plain or CredProtect'ed).
   * @param[out] out CoTaskMem buffer.
   * @param[out] size Its size.
   * @return HRESULT.
   */
  HRESULT pack_logon(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, const std::wstring &domain, const std::wstring &user, const std::wstring &password, BYTE **out, ULONG *size) {
    const size_t cb_d = domain.size() * sizeof(wchar_t);
    const size_t cb_u = user.size() * sizeof(wchar_t);
    const size_t cb_p = password.size() * sizeof(wchar_t);
    if (cb_d > 0xFFFF || cb_u > 0xFFFF || cb_p > 0xFFFF) {
      return E_INVALIDARG;
    }
    const size_t total = sizeof(KERB_INTERACTIVE_UNLOCK_LOGON) + cb_d + cb_u + cb_p;
    auto *buf = static_cast<BYTE *>(CoTaskMemAlloc(total));
    if (!buf) {
      return E_OUTOFMEMORY;
    }
    ZeroMemory(buf, total);
    auto *kiul = reinterpret_cast<KERB_INTERACTIVE_UNLOCK_LOGON *>(buf);
    KERB_INTERACTIVE_LOGON &kil = kiul->Logon;
    kil.MessageType = cpus == CPUS_UNLOCK_WORKSTATION ? KerbWorkstationUnlockLogon : KerbInteractiveLogon;
    BYTE *p = buf + sizeof(KERB_INTERACTIVE_UNLOCK_LOGON);
    auto put = [&](LSA_UNICODE_STRING &u, const std::wstring &s, size_t cb) {
      u.Length = static_cast<USHORT>(cb);
      u.MaximumLength = static_cast<USHORT>(cb);
      u.Buffer = cb ? reinterpret_cast<PWSTR>(p - buf) : nullptr;
      memcpy(p, s.data(), cb);
      p += cb;
    };
    put(kil.LogonDomainName, domain, cb_d);
    put(kil.UserName, user, cb_u);
    put(kil.Password, password, cb_p);
    *out = buf;
    *size = static_cast<ULONG>(total);
    return S_OK;
  }

  /**
   * @brief Look up the Negotiate authentication package.
   *
   * @param[out] package Package id.
   * @return HRESULT.
   */
  HRESULT negotiate_package(ULONG *package) {
    HANDLE lsa = nullptr;
    NTSTATUS st = LsaConnectUntrusted(&lsa);
    if (st != STATUS_OK) {
      return HRESULT_FROM_NT(st);
    }
    char name[] = "Negotiate";
    LSA_STRING ls;
    ls.Buffer = name;
    ls.Length = static_cast<USHORT>(strlen(name));
    ls.MaximumLength = ls.Length + 1;
    ULONG id = 0;
    st = LsaLookupAuthenticationPackage(lsa, &ls, &id);
    LsaDeregisterLogonProcess(lsa);
    if (st != STATUS_OK) {
      return HRESULT_FROM_NT(st);
    }
    *package = id;
    return S_OK;
  }

  class provider_t;

  /**
   * @brief The single credential offered after a trigger.
   */
  class credential_t final: public ICredentialProviderCredential {
  public:
    /**
     * @brief Create a credential for a scenario.
     *
     * @param cpus Usage scenario.
     * @param owner Provider, notified of the result.
     */
    credential_t(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, provider_t *owner);
    ~credential_t();

    // IUnknown
    IFACEMETHODIMP_(ULONG)

    AddRef() override {
      return ++refs_;
    }

    IFACEMETHODIMP_(ULONG)

    Release() override {
      const long r = --refs_;
      if (r == 0) {
        delete this;
      }
      return r;
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void **ppv) override {
      if (!ppv) {
        return E_POINTER;
      }
      if (riid == IID_IUnknown || riid == IID_ICredentialProviderCredential) {
        *ppv = static_cast<ICredentialProviderCredential *>(this);
        AddRef();
        return S_OK;
      }
      *ppv = nullptr;
      return E_NOINTERFACE;
    }

    // ICredentialProviderCredential
    IFACEMETHODIMP Advise(ICredentialProviderCredentialEvents *) override {
      return S_OK;
    }

    IFACEMETHODIMP UnAdvise() override {
      return S_OK;
    }

    IFACEMETHODIMP SetSelected(BOOL *auto_logon) override {
      if (auto_logon) {
        *auto_logon = TRUE;
      }
      return S_OK;
    }

    IFACEMETHODIMP SetDeselected() override {
      return S_OK;
    }

    IFACEMETHODIMP GetFieldState(DWORD field, CREDENTIAL_PROVIDER_FIELD_STATE *state, CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE *istate) override {
      if (field != 0 || !state || !istate) {
        return E_INVALIDARG;
      }
      *state = CPFS_DISPLAY_IN_BOTH;
      *istate = CPFIS_NONE;
      return S_OK;
    }

    IFACEMETHODIMP GetStringValue(DWORD field, PWSTR *value) override {
      if (field != 0) {
        return E_INVALIDARG;
      }
      return co_dup(L"Signing in for a stream", value);
    }

    IFACEMETHODIMP GetBitmapValue(DWORD, HBITMAP *) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP GetCheckboxValue(DWORD, BOOL *, PWSTR *) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP GetSubmitButtonValue(DWORD, DWORD *) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP GetComboBoxValueCount(DWORD, DWORD *, DWORD *) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP GetComboBoxValueAt(DWORD, DWORD, PWSTR *) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP SetStringValue(DWORD, PCWSTR) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP SetCheckboxValue(DWORD, BOOL) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP SetComboBoxSelectedValue(DWORD, DWORD) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP CommandLinkClicked(DWORD) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE *response, CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION *cs, PWSTR *status_text, CREDENTIAL_PROVIDER_STATUS_ICON *status_icon) override;

    IFACEMETHODIMP ReportResult(NTSTATUS status, NTSTATUS substatus, PWSTR *status_text, CREDENTIAL_PROVIDER_STATUS_ICON *status_icon) override;

  private:
    std::atomic<long> refs_ {1};  ///< COM reference count.
    CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus_;  ///< Scenario.
    provider_t *owner_;  ///< Provider (AddRef'ed).
  };

  /**
   * @brief The credential provider.
   */
  class provider_t final: public ICredentialProvider {
  public:
    provider_t() {
      ++g_refs;
      InitializeCriticalSection(&lock_);
    }

    ~provider_t() {
      stop_thread();
      if (cred_) {
        cred_->Release();
      }
      DeleteCriticalSection(&lock_);
      --g_refs;
    }

    // IUnknown
    IFACEMETHODIMP_(ULONG)

    AddRef() override {
      return ++refs_;
    }

    IFACEMETHODIMP_(ULONG)

    Release() override {
      const long r = --refs_;
      if (r == 0) {
        delete this;
      }
      return r;
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void **ppv) override {
      if (!ppv) {
        return E_POINTER;
      }
      if (riid == IID_IUnknown || riid == IID_ICredentialProvider) {
        *ppv = static_cast<ICredentialProvider *>(this);
        AddRef();
        return S_OK;
      }
      *ppv = nullptr;
      return E_NOINTERFACE;
    }

    // ICredentialProvider
    IFACEMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, DWORD) override {
      if (cpus != CPUS_LOGON && cpus != CPUS_UNLOCK_WORKSTATION) {
        return E_NOTIMPL;
      }
      cpus_ = cpus;
      noah::log(TAG, L"SetUsageScenario %ls", cpus == CPUS_LOGON ? L"logon" : L"unlock");
      return S_OK;
    }

    IFACEMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION *) override {
      return E_NOTIMPL;
    }

    IFACEMETHODIMP Advise(ICredentialProviderEvents *events, UINT_PTR context) override {
      if (!events) {
        return E_INVALIDARG;
      }
      stop_thread();
      EnterCriticalSection(&lock_);
      if (events_) {
        events_->Release();
      }
      events_ = events;
      events_->AddRef();
      context_ = context;
      LeaveCriticalSection(&lock_);
      start_thread();
      return S_OK;
    }

    IFACEMETHODIMP UnAdvise() override {
      stop_thread();
      EnterCriticalSection(&lock_);
      if (events_) {
        events_->Release();
        events_ = nullptr;
      }
      LeaveCriticalSection(&lock_);
      return S_OK;
    }

    IFACEMETHODIMP GetFieldDescriptorCount(DWORD *count) override {
      if (!count) {
        return E_POINTER;
      }
      *count = 1;
      return S_OK;
    }

    IFACEMETHODIMP GetFieldDescriptorAt(DWORD index, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR **out) override {
      if (!out || index != 0) {
        return E_INVALIDARG;
      }
      auto *d = static_cast<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR *>(CoTaskMemAlloc(sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR)));
      if (!d) {
        return E_OUTOFMEMORY;
      }
      ZeroMemory(d, sizeof(*d));
      d->dwFieldID = 0;
      d->cpft = CPFT_LARGE_TEXT;
      d->guidFieldType = GUID_NULL;
      if (FAILED(co_dup(noah::PROVIDER_NAME, &d->pszLabel))) {
        CoTaskMemFree(d);
        return E_OUTOFMEMORY;
      }
      *out = d;
      return S_OK;
    }

    IFACEMETHODIMP GetCredentialCount(DWORD *count, DWORD *default_index, BOOL *auto_logon) override {
      if (!count || !default_index || !auto_logon) {
        return E_POINTER;
      }
      const bool pending = pending_.load();
      *count = pending ? 1 : 0;
      *default_index = pending ? 0 : CREDENTIAL_PROVIDER_NO_DEFAULT;
      *auto_logon = pending ? TRUE : FALSE;
      if (pending) {
        noah::log(TAG, L"GetCredentialCount: offering the stream credential (auto-logon)");
      }
      return S_OK;
    }

    IFACEMETHODIMP GetCredentialAt(DWORD index, ICredentialProviderCredential **out) override {
      if (!out) {
        return E_POINTER;
      }
      *out = nullptr;
      if (index != 0 || !pending_.load()) {
        return E_INVALIDARG;
      }
      EnterCriticalSection(&lock_);
      if (!cred_) {
        cred_ = new (std::nothrow) credential_t(cpus_, this);
      }
      HRESULT hr = E_OUTOFMEMORY;
      if (cred_) {
        hr = cred_->QueryInterface(IID_ICredentialProviderCredential, reinterpret_cast<void **>(out));
      }
      LeaveCriticalSection(&lock_);
      return hr;
    }

    /**
     * @brief Take the pending trigger: returns true once per trigger.
     *
     * @return `true` if a trigger was pending.
     */
    bool take_pending() {
      return pending_.exchange(false);
    }

    /**
     * @brief Ask the worker thread to tell LogonUI to re-enumerate (safe from LogonUI's thread).
     */
    void request_refresh() {
      if (refresh_) {
        SetEvent(refresh_);
      }
    }

  private:
    /**
     * @brief Tell LogonUI to re-enumerate. Worker thread only.
     */
    void notify_changed() {
      EnterCriticalSection(&lock_);
      ICredentialProviderEvents *ev = events_;
      UINT_PTR ctx = context_;
      if (ev) {
        ev->AddRef();
      }
      LeaveCriticalSection(&lock_);
      if (ev) {
        ev->CredentialsChanged(ctx);
        ev->Release();
      }
    }

    /**
     * @brief Start the trigger thread.
     */
    void start_thread() {
      DWORD err = 0;
      trigger_ = noah::open_trigger_event(&err);
      if (!trigger_) {
        noah::log(TAG, L"Advise: cannot open the trigger event (error %lu); stream unlock is off", err);
        return;
      }
      // Discard a signal left from before this LogonUI instance: only a live request counts.
      ResetEvent(trigger_);
      stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      refresh_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
      if (!stop_ || !refresh_) {
        close_handles();
        return;
      }
      AddRef();  // the thread holds a reference
      thread_ = CreateThread(nullptr, 0, &provider_t::thread_main, this, 0, nullptr);
      if (!thread_) {
        Release();
        close_handles();
        return;
      }
      noah::log(TAG, L"Advise: waiting for stream unlock requests");
    }

    /**
     * @brief Stop and join the trigger thread.
     */
    void stop_thread() {
      pending_ = false;
      if (thread_) {
        SetEvent(stop_);
        // Pump messages while waiting: the worker may be inside CredentialsChanged, which can
        // need this (LogonUI's) thread.
        DWORD index = 0;
        const HRESULT hr = CoWaitForMultipleHandles(0, 10000, 1, &thread_, &index);
        CloseHandle(thread_);
        thread_ = nullptr;
        if (hr != S_OK) {
          // Still running: it holds a reference, so leave its handles to it rather than close them.
          noah::log(TAG, L"UnAdvise: worker did not stop in 10 s (0x%08lx); leaving it to exit", static_cast<unsigned long>(hr));
          stop_ = trigger_ = refresh_ = nullptr;
          return;
        }
        noah::log(TAG, L"UnAdvise: stopped");
      }
      close_handles();
    }

    /**
     * @brief Close the worker's event handles.
     */
    void close_handles() {
      for (HANDLE *h : {&stop_, &trigger_, &refresh_}) {
        if (*h) {
          CloseHandle(*h);
          *h = nullptr;
        }
      }
    }

    /**
     * @brief Trigger thread entry.
     *
     * @param param The provider.
     * @return 0.
     */
    static DWORD WINAPI thread_main(LPVOID param) {
      auto *self = static_cast<provider_t *>(param);
      self->run();
      self->Release();
      return 0;
    }

    /**
     * @brief Wait for triggers until stopped.
     */
    void run() {
      HANDLE handles[3] = {stop_, trigger_, refresh_};
      for (;;) {
        const DWORD w = WaitForMultipleObjects(3, handles, FALSE, INFINITE);
        if (w == WAIT_OBJECT_0 + 2) {
          notify_changed();
          continue;
        }
        if (w != WAIT_OBJECT_0 + 1) {
          return;
        }
        ResetEvent(handles[1]);
        if (pending_.load()) {
          continue;  // one attempt per trigger: already offered, not yet used
        }
        if (noah::lockout_active()) {
          noah::log(TAG, L"trigger ignored: lockout is active (%ls); run noah-unlock set again", noah::read_state_string(L"LockoutReason").c_str());
          Sleep(5000);  // Sunshine signals every 500 ms; do not fill the log
          continue;
        }
        if (noah::read_state_dword(L"Configured", 0) == 0) {
          noah::log(TAG, L"trigger ignored: no credential stored");
          Sleep(5000);
          continue;
        }
        noah::log(TAG, L"trigger: offering the stream credential");
        pending_ = true;
        notify_changed();
        // Give LogonUI time to use it before another trigger is considered.
        if (WaitForSingleObject(handles[0], 3000) == WAIT_OBJECT_0) {
          return;
        }
      }
    }

    std::atomic<long> refs_ {1};  ///< COM reference count.
    CRITICAL_SECTION lock_;  ///< Guards events_, context_ and cred_.
    CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus_ {CPUS_LOGON};  ///< Scenario.
    ICredentialProviderEvents *events_ {nullptr};  ///< LogonUI's callback.
    UINT_PTR context_ {0};  ///< Advise context.
    credential_t *cred_ {nullptr};  ///< The credential, created on first request.
    std::atomic<bool> pending_ {false};  ///< A trigger arrived and the credential is offered.
    HANDLE trigger_ {nullptr};  ///< The trigger event.
    HANDLE stop_ {nullptr};  ///< Stops the thread.
    HANDLE refresh_ {nullptr};  ///< Asks the thread to call CredentialsChanged.
    HANDLE thread_ {nullptr};  ///< The trigger thread.
  };

  credential_t::credential_t(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, provider_t *owner):
      cpus_(cpus),
      owner_(owner) {
    ++g_refs;
  }

  credential_t::~credential_t() {
    --g_refs;
  }

  HRESULT credential_t::GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE *response, CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION *cs, PWSTR *status_text, CREDENTIAL_PROVIDER_STATUS_ICON *status_icon) {
    if (!response || !cs) {
      return E_POINTER;
    }
    if (status_text) {
      *status_text = nullptr;
    }
    if (status_icon) {
      *status_icon = CPSI_NONE;
    }
    *response = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
    ZeroMemory(cs, sizeof(*cs));

    // At most one attempt per trigger.
    if (!owner_->take_pending()) {
      noah::log(TAG, L"GetSerialization: no pending trigger; nothing submitted");
      return S_OK;
    }
    if (noah::lockout_active()) {
      noah::log(TAG, L"GetSerialization: lockout active; nothing submitted");
      owner_->request_refresh();
      return S_OK;
    }

    std::wstring user;
    std::wstring password;
    const DWORD err = noah::load_secret(user, password);
    if (err != ERROR_SUCCESS) {
      noah::log(TAG, L"GetSerialization: cannot load the stored credential (error %lu)", err);
      owner_->request_refresh();
      return S_OK;
    }

    wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    std::wstring domain = GetComputerNameW(computer, &n) ? std::wstring {computer, n} : std::wstring {L"."};

    // Protect the password for the logon package, as the Microsoft samples do; plain also works.
    std::wstring packed_pw = password;
    {
      DWORD cch = 0;
      CredProtectW(FALSE, password.data(), static_cast<DWORD>(password.size() + 1), nullptr, &cch, nullptr);
      if (cch > 0) {
        std::wstring prot(cch, L'\0');
        CRED_PROTECTION_TYPE type;
        if (CredProtectW(FALSE, password.data(), static_cast<DWORD>(password.size() + 1), prot.data(), &cch, &type)) {
          SecureZeroMemory(packed_pw.data(), packed_pw.size() * sizeof(wchar_t));
          prot.resize(wcsnlen(prot.c_str(), prot.size()));
          packed_pw = prot;
        }
        SecureZeroMemory(prot.data(), prot.size() * sizeof(wchar_t));
      }
    }

    ULONG package = 0;
    HRESULT hr = negotiate_package(&package);
    if (SUCCEEDED(hr)) {
      hr = pack_logon(cpus_, domain, user, packed_pw, &cs->rgbSerialization, &cs->cbSerialization);
    }
    SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    SecureZeroMemory(packed_pw.data(), packed_pw.size() * sizeof(wchar_t));
    if (FAILED(hr)) {
      noah::log(TAG, L"GetSerialization: cannot build the logon (0x%08lx)", static_cast<unsigned long>(hr));
      owner_->request_refresh();
      return S_OK;
    }
    cs->ulAuthenticationPackage = package;
    cs->clsidCredentialProvider = noah::PROVIDER_CLSID;
    *response = CPGSR_RETURN_CREDENTIAL_FINISHED;
    const DWORD unconfirmed = noah::add_unconfirmed();
    if (unconfirmed >= noah::MAX_UNCONFIRMED) {
      // Results were not reported for several attempts: stop after this one.
      noah::set_lockout(true, L"too many attempts without a reported result");
    }
    noah::log(TAG, L"GetSerialization: submitted the stored credential (%ls, attempt %lu without a result)", cpus_ == CPUS_UNLOCK_WORKSTATION ? L"unlock" : L"logon", unconfirmed);
    return S_OK;
  }

  HRESULT credential_t::ReportResult(NTSTATUS status, NTSTATUS substatus, PWSTR *status_text, CREDENTIAL_PROVIDER_STATUS_ICON *status_icon) {
    if (status_text) {
      *status_text = nullptr;
    }
    if (status_icon) {
      *status_icon = CPSI_NONE;
    }
    noah::clear_unconfirmed();
    if (status == STATUS_OK) {
      noah::log(TAG, L"ReportResult: success");
    } else {
      noah::set_lockout(true, L"a logon attempt failed");
      owner_->request_refresh();
      noah::log(TAG, L"ReportResult: failed (status 0x%08lx, substatus 0x%08lx); automatic attempts stopped until noah-unlock set", static_cast<unsigned long>(status), static_cast<unsigned long>(substatus));
    }
    return S_OK;
  }

  /**
   * @brief Class factory for the provider.
   */
  class factory_t final: public IClassFactory {
  public:
    IFACEMETHODIMP_(ULONG)

    AddRef() override {
      return 2;
    }

    IFACEMETHODIMP_(ULONG)

    Release() override {
      return 1;
    }

    IFACEMETHODIMP QueryInterface(REFIID riid, void **ppv) override {
      if (!ppv) {
        return E_POINTER;
      }
      if (riid == IID_IUnknown || riid == IID_IClassFactory) {
        *ppv = static_cast<IClassFactory *>(this);
        return S_OK;
      }
      *ppv = nullptr;
      return E_NOINTERFACE;
    }

    IFACEMETHODIMP CreateInstance(IUnknown *outer, REFIID riid, void **ppv) override {
      if (!ppv) {
        return E_POINTER;
      }
      *ppv = nullptr;
      if (outer) {
        return CLASS_E_NOAGGREGATION;
      }
      auto *p = new (std::nothrow) provider_t();
      if (!p) {
        return E_OUTOFMEMORY;
      }
      const HRESULT hr = p->QueryInterface(riid, ppv);
      p->Release();
      return hr;
    }

    IFACEMETHODIMP LockServer(BOOL lock) override {
      if (lock) {
        ++g_refs;
      } else {
        --g_refs;
      }
      return S_OK;
    }
  };

  factory_t g_factory;  ///< The only class factory.

}  // namespace

/**
 * @brief DLL entry point.
 *
 * @param module This DLL.
 * @param reason Reason.
 * @return TRUE.
 */
extern "C" BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_module = module;
    DisableThreadLibraryCalls(module);
  }
  return TRUE;
}

/**
 * @brief COM: whether the DLL can be unloaded.
 *
 * @return S_OK if no object is alive.
 */
extern "C" HRESULT __stdcall NoahDllCanUnloadNow() {
  return g_refs.load() == 0 ? S_OK : S_FALSE;
}

/**
 * @brief COM: return the class factory.
 *
 * @param clsid Requested class.
 * @param riid Requested interface.
 * @param ppv Result.
 * @return HRESULT.
 */
extern "C" HRESULT __stdcall NoahDllGetClassObject(REFCLSID clsid, REFIID riid, void **ppv) {
  if (!ppv) {
    return E_POINTER;
  }
  *ppv = nullptr;
  if (clsid != noah::PROVIDER_CLSID) {
    return CLASS_E_CLASSNOTAVAILABLE;
  }
  return g_factory.QueryInterface(riid, ppv);
}
