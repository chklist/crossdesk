#include "shared_identity.h"

#include <algorithm>
#include <cstring>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <system_error>

#include "private_file.h"
#include "unattended_config.h"

namespace crossdesk {
namespace {
using Json = nlohmann::json;
constexpr wchar_t kSnapshot[] = L"shared-identity.json";
constexpr wchar_t kGuiOwner[] = L"gui-owner.json";

struct Handle {
  HANDLE value = INVALID_HANDLE_VALUE;
  ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
void Require(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}
void RequireMachineDirectory(bool create) {
  std::string diagnostic;
  if (!RepairUnattendedDirectory(create, &diagnostic))
    throw std::runtime_error("Cannot prepare machine identity directory: " + diagnostic);
}
[[noreturn]] void ThrowIoError(DWORD code, const char* operation) {
  throw std::system_error(static_cast<int>(code), std::system_category(), operation);
}
uint64_t Created(HANDLE process) {
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return 0;
  return (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}
std::wstring ProcessPath(HANDLE process) {
  wchar_t path[32768]{};
  DWORD count = 32768;
  if (!QueryFullProcessImageNameW(process, 0, path, &count)) return {};
  return {path, count};
}
std::string Read(const std::filesystem::path& path, DWORD limit = 256 * 1024) {
  const DWORD sharing = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  const auto root = UnattendedDataPath();
  std::string diagnostic;
  Handle file{path.parent_path() == root
      ? unattended_detail::OpenPrivateMachineFile(root, path, GENERIC_READ,
            sharing, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, &diagnostic)
      : CreateFileW(path.c_str(), GENERIC_READ, sharing, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
  if (file.value == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    const auto name = path.filename().string();
    if (!diagnostic.empty()) {
      const auto recovery = path.filename() == kSnapshot
          ? ". Restore the machine identity from a trusted backup." : "";
      throw std::runtime_error(name + ": " + diagnostic + recovery);
    }
    throw std::system_error(static_cast<int>(code), std::system_category(),
                            "Cannot open " + name);
  }
  BY_HANDLE_FILE_INFORMATION info{};
  Require(GetFileInformationByHandle(file.value, &info) &&
      !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) &&
      info.nNumberOfLinks == 1 && !info.nFileSizeHigh && info.nFileSizeLow <= limit,
      "Invalid shared identity file");
  std::string value(info.nFileSizeLow, '\0');
  DWORD read = 0;
  if (!ReadFile(file.value, value.data(), static_cast<DWORD>(value.size()), &read, nullptr))
    ThrowIoError(GetLastError(), "Cannot read shared identity data");
  Require(read == value.size(), "Incomplete shared identity data");
  return value;
}
Json Document(const std::filesystem::path& path) {
  auto document = Json::parse(Read(path), nullptr, false);
  Require(document.is_object(), "Invalid shared identity document");
  return document;
}
Json PrivateDocument(const std::filesystem::path& path) {
  auto document = Json::parse(private_file::Read(path), nullptr, false);
  Require(document.is_object(), "Invalid private identity document");
  return document;
}
void WriteMachine(const wchar_t* name, const std::string& contents) {
  const auto root = UnattendedDataPath();
  if (!unattended_detail::WritePrivateMachineFile(root, root / name, contents))
    ThrowIoError(GetLastError(), "Cannot persist machine identity");
}
HANDLE Lock(const wchar_t* name) {
  const auto root = UnattendedDataPath();
  return unattended_detail::OpenPrivateMachineFile(root,
      root / name, GENERIC_READ | GENERIC_WRITE, 0, OPEN_ALWAYS);
}
std::string Hex(const std::string& bytes) {
  constexpr char digits[] = "0123456789abcdef";
  std::string result;
  for (unsigned char byte : bytes) { result += digits[byte >> 4]; result += digits[byte & 15]; }
  return result;
}
std::string Unhex(const std::string& text) {
  Require(text.size() % 2 == 0, "Invalid identity cache encoding");
  const auto nibble = [](char c) -> unsigned {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    throw std::runtime_error("Invalid identity cache encoding");
  };
  std::string bytes;
  for (size_t i = 0; i < text.size(); i += 2)
    bytes += static_cast<char>((nibble(text[i]) << 4) | nibble(text[i + 1]));
  return bytes;
}
void ValidateLanIdentity(const Json& lan) {
  Require(lan.is_object(), "Missing shared LAN identity");
  const auto identity_json = lan.at("identity_json").get<std::string>();
  const auto parsed = Json::parse(identity_json, nullptr, false);
  Require(parsed.is_object() && parsed.value("version", 0) == 1 &&
              parsed.contains("device_id") && parsed.at("device_id").is_string(),
          "Invalid shared LAN identity store");
  const auto id = parsed.at("device_id").get<std::string>();
  Require(Unhex(id).size() == 16, "Invalid shared LAN device id");
  const auto cert = lan.at("certificate_pem").get<std::string>();
  const auto key = lan.at("private_key_pem").get<std::string>();
  Require(!cert.empty() && !key.empty(), "Invalid shared LAN certificate");
  if (lan.contains("password_key_hex") && !lan.at("password_key_hex").is_null()) {
    Require(Unhex(lan.at("password_key_hex").get<std::string>()).size() == 32,
            "Invalid shared LAN password key");
  }
}
void ValidateTrustedDevices(const Json& devices) {
  Require(devices.at("version") == 2 && !devices.contains("private_key") &&
          devices.at("devices").is_array() && devices.at("devices").size() <= 128,
          "Invalid shared trusted device store");
  std::set<std::string> keys;
  for (const auto& device : devices.at("devices")) {
    const auto key = device.at("public_key").get<std::string>();
    Require(Unhex(key).size() == 32 && keys.insert(key).second,
            "Invalid shared trusted device key");
    for (const char* field : {"name", "device_id"}) {
      const auto label = device.at(field).get<std::string>();
      Require(label.size() <= 128 && std::none_of(label.begin(), label.end(),
                  [](unsigned char c) { return c < 32 || c == 127; }),
              "Invalid shared trusted device label");
    }
  }
}
Json Snapshot() {
  std::string diagnostic;
  if (!PrepareUnattendedDirectory(false, &diagnostic))
    throw std::runtime_error("Machine identity directory is not private: " + diagnostic);
  auto data = Document(UnattendedDataPath() / kSnapshot);
  Require(data.at("version") == 2 && data.at("host_config").is_string(),
          "Unsupported shared identity version; re-enable unattended startup");
  ValidateLanIdentity(data.at("lan"));
  Require(Unhex(data.at("trust_private_key").get<std::string>()).size() == 32,
          "Invalid shared device identity key");
  ValidateTrustedDevices(data.at("trusted_devices"));
  return data;
}
bool SameOwner(const Json& owner) {
  return owner.value("pid", 0u) == GetCurrentProcessId() &&
         owner.value("created", uint64_t{0}) == Created(GetCurrentProcess());
}
void RemoveGuiOwner() {
  try {
    if (SameOwner(Document(UnattendedDataPath() / kGuiOwner)))
      DeleteFileW((UnattendedDataPath() / kGuiOwner).c_str());
  } catch (...) {}
}
}  // namespace

SharedHostIdentity::SharedHostIdentity(std::filesystem::path cache,
    std::filesystem::path trusted, std::filesystem::path lan, HANDLE lease, bool gui)
    : cache_(std::move(cache)), trusted_(std::move(trusted)),
      lan_(std::move(lan)), lease_(lease), gui_(gui) {}

SharedHostIdentity::~SharedHostIdentity() {
  if (gui_) RemoveGuiOwner();
  if (lease_ != INVALID_HANDLE_VALUE) CloseHandle(lease_);
}

bool SharedHostIdentity::Configured() {
  const auto path = UnattendedDataPath() / kSnapshot;
  const DWORD attributes = GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES;
}

bool SharedHostIdentity::GuiPresent() {
  try {
    if (!PrepareUnattendedDirectory(false)) return false;
    const auto owner = Document(UnattendedDataPath() / kGuiOwner);
    Handle process{OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                FALSE, owner.at("pid").get<DWORD>())};
    if (!process.value || WaitForSingleObject(process.value, 0) != WAIT_TIMEOUT ||
        !Created(process.value) || Created(process.value) != owner.at("created")) return false;
    DWORD session = 0;
    return ProcessIdToSessionId(owner.at("pid").get<DWORD>(), &session) && session != 0 &&
        session == owner.at("session").get<DWORD>() &&
        std::filesystem::path(ProcessPath(process.value)).u8string() == owner.at("executable");
  } catch (...) { return false; }
}

std::unique_ptr<SharedHostIdentity> SharedHostIdentity::AttachGui(
    const std::filesystem::path& cache, const std::filesystem::path& trusted,
    const std::filesystem::path& lan, bool import_existing,
    std::string& error, bool& retryable) {
  error.clear();
  retryable = false;
  Handle claim;
  bool reserved = false;
  try {
    Require(IsAdministratorProcess() && !IsLocalSystemProcess(), "Shared GUI identity requires an administrator");
    RequireMachineDirectory(true);
    claim.value = Lock(L"gui-claim.lock");
    if (claim.value == INVALID_HANDLE_VALUE)
      ThrowIoError(GetLastError(), "Cannot acquire the GUI attachment lock");
    Require(!GuiPresent(), "Another GUI is already using this machine identity");
    DWORD session = 0;
    Require(ProcessIdToSessionId(GetCurrentProcessId(), &session) && session != 0,
            "A GUI identity requires an interactive session");
    WriteMachine(kGuiOwner, Json{{"pid", GetCurrentProcessId()}, {"created", Created(GetCurrentProcess())},
        {"session", session}, {"executable", std::filesystem::path(ProcessPath(GetCurrentProcess())).u8string()}}.dump());
    reserved = true;
    // The GUI imports a profile, but never acquires the host's network lease.
    // Keeping the lease in SYSTEM is what preserves LAN host availability across console login.
    auto result = std::unique_ptr<SharedHostIdentity>(
        new SharedHostIdentity(cache, trusted, lan, INVALID_HANDLE_VALUE, true));
    if (import_existing) result->Import();
    else result->host_config_ = Snapshot().at("host_config").get<std::string>();
    return result;
  } catch (const std::system_error& failure) {
    const auto code = failure.code();
    retryable = code.category() == std::system_category() &&
        (code.value() == ERROR_SHARING_VIOLATION || code.value() == ERROR_LOCK_VIOLATION ||
         code.value() == ERROR_USER_MAPPED_FILE || code.value() == ERROR_BUSY);
    error = failure.what();
  } catch (const std::exception& failure) {
    error = failure.what();
  }
  if (reserved) RemoveGuiOwner();
  return nullptr;
}

std::unique_ptr<SharedHostIdentity> SharedHostIdentity::AcquireHost(std::string& error) {
  error.clear();
  try {
    Require(IsLocalSystemProcess(), "Machine identity requires SYSTEM");
    RequireMachineDirectory(false);
    HANDLE lease = Lock(L"identity-owner.lock");
    Require(lease != INVALID_HANDLE_VALUE, "Machine identity is already in use");
    const auto cache = UnattendedDataPath() / L"host";
    auto result = std::unique_ptr<SharedHostIdentity>(
        new SharedHostIdentity(cache, cache / L"trusted-devices", cache / L"lan", lease, false));
    result->Import();
    private_file::Write(cache / "config.ini", result->host_config_);
    return result;
  } catch (const std::exception& failure) { error = failure.what(); return nullptr; }
}

void SharedHostIdentity::Import() {
  const auto data = Snapshot();
  private_file::EnsureDirectory(cache_, gui_);
  private_file::EnsureDirectory(trusted_);
  private_file::EnsureDirectory(lan_);
  Json identity{{"version", 1}};
  if (std::filesystem::exists(trusted_ / "identity.json"))
    identity = PrivateDocument(trusted_ / "identity.json");
  else if (std::filesystem::exists(cache_ / "identity.json"))
    identity = PrivateDocument(cache_ / "identity.json");
  Require(identity.is_object() && identity.value("version", 0) == 1,
          "Invalid existing device identity store");
  identity["trust_private_key"] = data.at("trust_private_key");
  private_file::Write(trusted_ / "identity.json", identity.dump());
  private_file::Write(trusted_ / "devices.json", data.at("trusted_devices").dump());
  const auto& lan = data.at("lan");
  private_file::Write(lan_ / "certificate.pem", lan.at("certificate_pem").get<std::string>());
  private_file::Write(lan_ / "private-key.pem", lan.at("private_key_pem").get<std::string>());
  if (lan.contains("password_key_hex") && !lan.at("password_key_hex").is_null()) {
    private_file::Write(lan_ / "password-key", Unhex(lan.at("password_key_hex").get<std::string>()));
  }
  private_file::Write(lan_ / "identity.json", lan.at("identity_json").get<std::string>());
  host_config_ = data.at("host_config").get<std::string>();
}

bool SharedHostIdentity::Publish(const std::string& host_config, std::string& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  error.clear();
  try {
    Require(!gui_ && lease_ != INVALID_HANDLE_VALUE, "Machine identity lease is unavailable");
    const auto identity = PrivateDocument(
        std::filesystem::exists(trusted_ / "identity.json")
            ? trusted_ / "identity.json" : cache_ / "identity.json");
    const auto key = identity.at("trust_private_key").get<std::string>();
    Require(Unhex(key).size() == 32, "Invalid device identity key");
    const auto devices = PrivateDocument(trusted_ / "devices.json");
    ValidateTrustedDevices(devices);
    Json lan_payload{
        {"identity_json", private_file::Read(lan_ / "identity.json")},
        {"certificate_pem", private_file::Read(lan_ / "certificate.pem")},
        {"private_key_pem", private_file::Read(lan_ / "private-key.pem")},
    };
    if (std::filesystem::exists(lan_ / "password-key")) {
      lan_payload["password_key_hex"] = Hex(private_file::Read(lan_ / "password-key"));
    }
    ValidateLanIdentity(lan_payload);
    const auto& configuration = host_config.empty() ? host_config_ : host_config;
    Require(!configuration.empty(), "Shared host configuration is missing");
    Json snapshot{{"version", 2}, {"lan", std::move(lan_payload)},
                  {"trust_private_key", key}, {"trusted_devices", devices},
                  {"host_config", configuration}};
    const auto contents = snapshot.dump();
    Require(contents.size() <= 256 * 1024, "Shared identity is too large");
    WriteMachine(kSnapshot, contents);
    host_config_ = configuration;
    return true;
  } catch (const std::exception& failure) { error = failure.what(); return false; }
}

bool SharedHostIdentity::Prepare(const std::filesystem::path& trusted,
    const std::filesystem::path& lan, const std::string& host_config, std::string& error) {
  error.clear();
  try {
    Require(IsAdministratorProcess() || IsLocalSystemProcess(),
            "Shared machine identity requires administrator privileges");
    RequireMachineDirectory(true);
    if (Configured()) {
      try {
        Snapshot();
        return true;
      } catch (const std::exception&) {
        // Legacy v1 or incompatible snapshot: fall through to publish a fresh v2 snapshot.
      }
    }
    Require(!GuiPresent(), "Enable shared startup from the running GUI settings");
    HANDLE lease = Lock(L"identity-owner.lock");
    Require(lease != INVALID_HANDLE_VALUE, "Machine identity is already in use");
    SharedHostIdentity snapshot(trusted.parent_path(), trusted, lan, lease, false);
    return snapshot.Publish(host_config, error);
  } catch (const std::exception& failure) { error = failure.what(); return false; }
}

}  // namespace crossdesk
