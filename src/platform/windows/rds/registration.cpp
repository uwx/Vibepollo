/**
 * @file src/platform/windows/rds/registration.cpp
 * @brief Installs the Remote Desktop protocol provider that Windows Sessions need.
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

// platform includes
#include <winsock2.h>
#include <Windows.h>
#include <AclAPI.h>
#include <sddl.h>
#include <ShlObj.h>
#include <WtsApi32.h>

// lib includes
#include <boost/algorithm/string/predicate.hpp>
#include <virtual_display/rds/provider_protocol.h>

// local includes
#include "registration.h"
#include "src/crypto.h"
#include "src/logging.h"
#include "src/platform/windows/misc.h"
#include "src/platform/windows/utf_utils.h"
#include "src/utility.h"

namespace platf::rds {
  namespace fs = std::filesystem;
  using namespace std::literals;

  namespace {
    // virtual_display::rds::kProviderClsid as text
    constexpr wchar_t clsid_text[] = L"{E99FA5E4-A1C9-4495-8BF0-D0972D58E841}";
    constexpr wchar_t clsid_key[] = LR"(SOFTWARE\Classes\CLSID\{E99FA5E4-A1C9-4495-8BF0-D0972D58E841})";
    constexpr wchar_t server_key[] = LR"(SOFTWARE\Classes\CLSID\{E99FA5E4-A1C9-4495-8BF0-D0972D58E841}\InprocServer32)";
    constexpr wchar_t listener_key[] = LR"(SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\Vibepollo)";
    constexpr wchar_t provider_prefix[] = L"VibepolloRdsProvider-";
    constexpr auto service_timeout = 60s;

    struct service_handle_deleter_t {
      void operator()(const SC_HANDLE handle) const {
        CloseServiceHandle(handle);
      }
    };

    using service_handle_t = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, service_handle_deleter_t>;

    [[noreturn]] void throw_win32(const char *what, const LSTATUS error) {
      throw std::system_error {static_cast<int>(error), std::system_category(), what};
    }

    fs::path provider_directory() {
      std::wstring path(32768, L'\0');
      const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
      if (!length || length == path.size()) {
        throw_win32("GetModuleFileName", GetLastError());
      }
      path.resize(length);
      return fs::path {path}.parent_path() / L"drivers" / L"sunshine" / L"rds";
    }

    std::optional<std::wstring> read_text(const wchar_t *key, const wchar_t *value) {
      DWORD size {};
      if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS) {
        return std::nullopt;
      }
      std::wstring text(size / sizeof(wchar_t), L'\0');
      if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, text.data(), &size) != ERROR_SUCCESS) {
        return std::nullopt;
      }
      text.resize(wcslen(text.c_str()));
      return text;
    }

    bool key_exists(const wchar_t *key) {
      HKEY handle {};
      if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_QUERY_VALUE, &handle) != ERROR_SUCCESS) {
        return false;
      }
      RegCloseKey(handle);
      return true;
    }

    void write_value(const wchar_t *key, const wchar_t *value, const DWORD type, const void *data, const std::size_t size) {
      const auto status = RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, value, type, data, static_cast<DWORD>(size));
      if (status != ERROR_SUCCESS) {
        throw_win32("RegSetKeyValue", status);
      }
    }

    // Returns whether the value had to be changed.
    bool ensure_text(const wchar_t *key, const wchar_t *value, const std::wstring &text) {
      if (read_text(key, value) == text) {
        return false;
      }
      write_value(key, value, REG_SZ, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
      return true;
    }

    bool ensure_number(const wchar_t *key, const wchar_t *value, const DWORD number) {
      DWORD current {};
      DWORD size {sizeof(current)};
      if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_DWORD, nullptr, &current, &size) == ERROR_SUCCESS && current == number) {
        return false;
      }
      write_value(key, value, REG_DWORD, &number, sizeof(number));
      return true;
    }

    void delete_tree(const wchar_t *key) {
      const auto status = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);
      if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) {
        throw_win32("RegDeleteTree", status);
      }
    }

    enum class owner_e {
      nobody,
      us,
      another_program,
    };

    owner_e registration_owner(const fs::path &active_directory) {
      const auto server = read_text(server_key, nullptr);
      if (!server) {
        return key_exists(clsid_key) ? owner_e::another_program : owner_e::nobody;
      }
      const fs::path path {*server};
      if (!boost::istarts_with(path.filename().wstring(), provider_prefix)) {
        return owner_e::another_program;
      }
      // An absent DLL is not evidence that a different installation is ours.
      return boost::iequals(path.parent_path().wstring(), active_directory.wstring()) ?
               owner_e::us :
               owner_e::another_program;
    }

    // Each version gets its own file name, because the one TermService has loaded cannot be replaced.
    fs::path install_provider(const fs::path &directory) {
      std::ifstream file {directory / L"VibepolloRdsProvider.dll", std::ios::binary};
      const std::string content {std::istreambuf_iterator {file}, {}};
      if (content.empty()) {
        throw std::runtime_error {"The Remote Desktop provider file is missing. Reinstall Vibepollo"};
      }
      const auto hash = util::hex_vec(crypto::hash(content), true).substr(0, 16);
      const auto active = directory / L"active";
      const auto target = active / (provider_prefix + utf_utils::from_utf8(hash) + L".dll");
      fs::create_directories(active);
      if (!fs::exists(target)) {
        // A partial copy must never be found under the final name.
        const auto temporary = active / L"incoming.tmp";
        fs::copy_file(directory / L"VibepolloRdsProvider.dll", temporary, fs::copy_options::overwrite_existing);
        fs::rename(temporary, target);
      }
      return target;
    }

    void remove_providers(const fs::path &active_directory, const fs::path &keep, const bool on_reboot) {
      std::error_code error;
      for (const auto &entry : fs::directory_iterator {active_directory, error}) {
        const auto filename = entry.path().filename().wstring();
        const std::wstring_view name {filename};
        const std::wstring_view prefix {provider_prefix};
        if (!name.starts_with(prefix) || name.size() != prefix.size() + 16 + 4 ||
            !name.ends_with(L".dll") ||
            !std::all_of(name.begin() + prefix.size(), name.begin() + prefix.size() + 16,
                         [](const wchar_t character) { return std::iswxdigit(character) != 0; })) {
          continue;
        }
        if (entry.path() == keep || DeleteFileW(entry.path().c_str()) || !on_reboot) {
          continue;
        }
        (void) MoveFileExW(entry.path().c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
      }
      if (on_reboot && !RemoveDirectoryW(active_directory.c_str()) && GetLastError() == ERROR_DIR_NOT_EMPTY) {
        (void) MoveFileExW(active_directory.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
      }
    }

    // The provider runs as NETWORK SERVICE, which may not write to our other logs.
    void create_log_directory() {
      PWSTR program_data {};
      if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &program_data))) {
        return;
      }
      const auto root = fs::path {program_data} / L"Vibepollo";
      CoTaskMemFree(program_data);

      const auto create = [](const fs::path &path, const wchar_t *sddl) {
        PSECURITY_DESCRIPTOR descriptor {};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &descriptor, nullptr)) {
          return;
        }
        SECURITY_ATTRIBUTES attributes {sizeof(attributes), descriptor, FALSE};
        if (!CreateDirectoryW(path.c_str(), &attributes) && GetLastError() != ERROR_ALREADY_EXISTS) {
          BOOST_LOG(warning) << "Cannot create "sv << utf_utils::to_utf8(path.wstring()) << ", error "sv << GetLastError();
        }
        LocalFree(descriptor);
      };
      // The same protection the service gives these two (tools/sunshinesvc.cpp).
      constexpr wchar_t administrators_only[] = L"O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
      create(root, administrators_only);
      create(root / L"Logs", administrators_only);
      create(root / L"Logs" / L"rds", L"O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1301bf;;;NS)");
    }

    service_handle_t open_service(const SC_HANDLE manager, const wchar_t *name) {
      service_handle_t service {OpenServiceW(manager, name, SERVICE_QUERY_STATUS | SERVICE_START | SERVICE_STOP)};
      if (!service) {
        throw_win32("OpenService", GetLastError());
      }
      return service;
    }

    SERVICE_STATUS_PROCESS query(const service_handle_t &service) {
      SERVICE_STATUS_PROCESS status {};
      DWORD size {};
      if (!QueryServiceStatusEx(service.get(), SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE *>(&status), sizeof(status), &size)) {
        throw_win32("QueryServiceStatusEx", GetLastError());
      }
      return status;
    }

    void stop(const service_handle_t &service) {
      const auto before = query(service);
      if (before.dwCurrentState == SERVICE_STOPPED) {
        return;
      }
      SERVICE_STATUS status {};
      if (!ControlService(service.get(), SERVICE_CONTROL_STOP, &status) && GetLastError() != ERROR_SERVICE_NOT_ACTIVE && GetLastError() != ERROR_SERVICE_CANNOT_ACCEPT_CTRL) {
        throw_win32("ControlService", GetLastError());
      }
      const auto deadline = std::chrono::steady_clock::now() + service_timeout;
      for (;;) {
        const auto now = query(service);
        // Windows restarts TermService on demand, sometimes before the stop is visible.
        if (now.dwCurrentState == SERVICE_STOPPED || (now.dwProcessId && now.dwProcessId != before.dwProcessId)) {
          return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
          throw std::runtime_error {"Remote Desktop Services did not stop in time. Restart Windows to finish"};
        }
        std::this_thread::sleep_for(200ms);
      }
    }

    void start(const service_handle_t &service) {
      if (!StartServiceW(service.get(), 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) {
        throw_win32("StartService", GetLastError());
      }
    }

    bool remote_user_connected() {
      WTS_SESSION_INFOW *sessions {};
      DWORD count {};
      if (!WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &sessions, &count)) {
        return true;
      }
      const auto console = WTSGetActiveConsoleSessionId();
      bool found = false;
      for (DWORD i = 0; i < count; ++i) {
        found |= sessions[i].State == WTSActive && sessions[i].SessionId != console;
      }
      WTSFreeMemory(sessions);
      return found;
    }


    std::uint64_t to_ticks(const FILETIME &time) {
      return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    }

    std::uint64_t last_written(const wchar_t *key) {
      HKEY handle {};
      if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, key, 0, KEY_QUERY_VALUE, &handle) != ERROR_SUCCESS) {
        return 0;
      }
      FILETIME time {};
      (void) RegQueryInfoKeyW(handle, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &time);
      RegCloseKey(handle);
      return to_ticks(time);
    }

    // TermService reads the registration only when it starts.
    bool started_before_registration(const DWORD process_id) {
      const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
      if (!process) {
        return false;
      }
      FILETIME created {};
      FILETIME unused {};
      const bool known = GetProcessTimes(process, &created, &unused, &unused, &unused);
      CloseHandle(process);
      return known && to_ticks(created) < std::max(last_written(server_key), last_written(listener_key));
    }

    void restart_term_service() {
      const service_handle_t manager {OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
      if (!manager) {
        throw_win32("OpenSCManager", GetLastError());
      }
      const auto redirector = open_service(manager.get(), L"UmRdpService");  // depends on TermService
      const auto term_service = open_service(manager.get(), L"TermService");
      const bool redirector_ran = query(redirector).dwCurrentState != SERVICE_STOPPED;
      BOOST_LOG(info) << "Restarting Remote Desktop Services."sv;
      try {
        stop(redirector);
        stop(term_service);
        start(term_service);
        if (redirector_ran) {
          start(redirector);
        }
      } catch (...) {
        // Preserve the original failure while making a best effort to restore
        // both services if any step after the first stop failed.
        try { start(term_service); } catch (const std::exception &e) {
          BOOST_LOG(error) << "Could not restore Remote Desktop Services: "sv << e.what();
        }
        if (redirector_ran) {
          try { start(redirector); } catch (const std::exception &e) {
            BOOST_LOG(error) << "Could not restore Remote Desktop Services UserMode Port Redirector: "sv << e.what();
          }
        }
        throw;
      }
    }

    DWORD term_service_process() {
      const service_handle_t manager {OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
      return manager ? query(open_service(manager.get(), L"TermService")).dwProcessId : 0;
    }

    /**
     * @return What is still missing, or nullopt when the provider matches the setting.
     */
    std::optional<std::string> apply(const bool enabled) {
      const auto directory = provider_directory();
      const auto active = directory / L"active";
      const auto owner = registration_owner(active);
      // The listener has an independent registry identity. Never overwrite or
      // delete a same-named listener unless its values identify this provider.
      const bool listener_exists = key_exists(listener_key);
      const bool listener_ours = listener_exists &&
        read_text(listener_key, L"LoadableProtocol_Object") == std::optional<std::wstring> {clsid_text} &&
        read_text(listener_key, L"Comment") == std::optional<std::wstring> {L"Vibepollo Windows Session listener"};
      if (listener_exists && (!listener_ours || owner != owner_e::us)) {
        return "Another program already uses the Windows Session listener name";
      }
 
      bool restart = false;
      if (enabled) {
        if (owner == owner_e::another_program) {
          return "Another program already uses the Remote Desktop provider slot";
        }
        const auto provider = install_provider(directory);
        create_log_directory();
        bool changed = ensure_text(server_key, nullptr, provider.wstring());
        changed |= ensure_text(server_key, L"ThreadingModel", L"Both");
        changed |= ensure_text(listener_key, L"LoadableProtocol_Object", clsid_text);
        changed |= ensure_text(listener_key, L"Comment", L"Vibepollo Windows Session listener");
        changed |= ensure_number(listener_key, L"fEnableWinStation", 1);
        const auto process_id = term_service_process();
        restart = changed || !process_id || started_before_registration(process_id);
        if (!restart) {
          remove_providers(active, provider, false);
        }
      } else {
        if (owner == owner_e::us) {
          if (listener_ours) delete_tree(listener_key);
          delete_tree(clsid_key);
          restart = true;
        }
      }

      const bool must_wait = restart && remote_user_connected();
      if (restart && !must_wait) {
        restart_term_service();
      }
      if (!enabled && owner == owner_e::us) {
        // Also while waiting: nothing would find the copies again without the registration, and
        // the one that is still loaded goes away when Windows restarts.
        remove_providers(active, {}, true);
      }
      if (must_wait) {
        return "Restart Windows or sign out remote users to finish";
      }
      return std::nullopt;
    }

    struct state_t {
      std::mutex mutex;
      std::condition_variable idle;
      std::optional<bool> wanted;
      bool running {};
      std::optional<std::string> problem;
    };

    // Never destroyed: the worker thread is detached.
    state_t &state() {
      static auto *instance = new state_t;
      return *instance;
    }

    std::optional<std::string> try_apply(const bool enabled) {
      try {
        auto problem = apply(enabled);
        if (problem) {
          BOOST_LOG(warning) << "Windows Session setup is incomplete: "sv << *problem;
        }
        return problem;
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Windows Session setup failed: "sv << e.what();
        return "Windows Session setup failed: "s + e.what();
      }
    }

    void work() {
      auto &shared = state();
      std::unique_lock lock {shared.mutex};
      while (shared.wanted) {
        const bool enabled = *std::exchange(shared.wanted, std::nullopt);
        lock.unlock();
        auto problem = try_apply(enabled);
        lock.lock();
        shared.problem = std::move(problem);
      }
      shared.running = false;
      shared.idle.notify_all();
    }
  }  // namespace

  void reconcile(const bool enabled) {
    if (!is_running_as_system()) {
      return;  // Windows Session needs the service anyway
    }
    auto &shared = state();
    std::lock_guard lock {shared.mutex};
    shared.wanted = enabled;
    if (!shared.running) {
      shared.running = true;
      std::thread {work}.detach();
    }
  }

  void finish_reconcile() {
    auto &shared = state();
    std::unique_lock lock {shared.mutex};
    shared.wanted.reset();
    shared.idle.wait(lock, [&]() {
      return !shared.running;
    });
  }

  std::optional<std::string> registration_problem() {
    auto &shared = state();
    std::lock_guard lock {shared.mutex};
    if (shared.running) {
      return "Windows Session is still being set up. Try again in a moment";
    }
    return shared.problem;
  }

  int unregister() {
    return try_apply(false) ? 1 : 0;
  }
}  // namespace platf::rds
