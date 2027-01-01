#include "core/ConfigStore.h"

#include "core/Crypto.h"
#include "core/Json.h"
#include "core/Utf8.h"

#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#else
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#endif

#include <algorithm>

namespace omg {

namespace {

constexpr size_t kMaxConfigBytes = 8u * 1024u * 1024u;

#ifdef _WIN32
std::string portableBaseDirectory()
{
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) return ".";
    std::wstring path(buf, len);
    const size_t slash = path.find_last_of(L"\\/");
    return toUtf8((slash != std::wstring::npos) ? path.substr(0, slash) : L".");
}

std::string fallbackConfigPath()
{
    wchar_t* localAppData = nullptr;
    std::wstring base = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        base = localAppData;
        CoTaskMemFree(localAppData);
    }
    std::wstring dir = base + L"\\OpenMobileGuac";
    CreateDirectoryW(dir.c_str(), nullptr);
    return toUtf8(dir + L"\\omg-desktop.json");
}

bool canWriteToDirectory(const std::string& dir)
{
    const std::wstring probe = toWide(dir) + L"\\.omg-write-probe.tmp";
    HANDLE h = CreateFileW(
        probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

bool readFileUtf8(const std::string& path, std::string& out, bool& exists)
{
    exists = false;
    HANDLE h = CreateFileW(
        toWide(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    exists = true;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || static_cast<size_t>(sz.QuadPart) > kMaxConfigBytes) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD readBytes = 0;
    const BOOL ok = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &readBytes, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    out.resize(readBytes);
    return true;
}

bool writeFileAtomic(const std::string& path, const std::string& content)
{
    const std::wstring wPath = toWide(path);
    const std::wstring tmpPath = wPath + L".tmp";
    HANDLE h = CreateFileW(
        tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || written != content.size()) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    if (!MoveFileExW(tmpPath.c_str(), wPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}
#else
std::string portableBaseDirectory()
{
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string exe(size, '\0');
    if (_NSGetExecutablePath(exe.data(), &size) != 0) return ".";
    if (!exe.empty() && exe.back() == '\0') exe.pop_back();
    const size_t appPos = exe.find(".app/Contents/MacOS/");
    if (appPos != std::string::npos) {
        const size_t slash = exe.rfind('/', appPos);
        if (slash != std::string::npos) return exe.substr(0, slash);
    }
    const size_t slash = exe.rfind('/');
    return (slash != std::string::npos) ? exe.substr(0, slash) : ".";
}

std::string fallbackConfigPath()
{
    const char* home = std::getenv("HOME");
    const std::string base = home ? std::string(home) : ".";
    const std::string appSupport = base + "/Library/Application Support";
    const std::string dir = appSupport + "/OpenMobileGuac";
    mkdir(appSupport.c_str(), 0700);
    mkdir(dir.c_str(), 0700);
    return dir + "/omg-desktop.json";
}

bool canWriteToDirectory(const std::string& dir)
{
    return access(dir.c_str(), W_OK) == 0;
}

bool readFileUtf8(const std::string& path, std::string& out, bool& exists)
{
    exists = false;
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) return true;
    exists = true;
    if (st.st_size <= 0 || static_cast<size_t>(st.st_size) > kMaxConfigBytes) return false;
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    out.resize(static_cast<size_t>(st.st_size));
    size_t total = 0;
    while (total < out.size()) {
        const ssize_t n = ::read(fd, out.data() + total, out.size() - total);
        if (n <= 0) break;
        total += static_cast<size_t>(n);
    }
    ::close(fd);
    out.resize(total);
    return true;
}

bool writeFileAtomic(const std::string& path, const std::string& content)
{
    const std::string tmp = path + ".tmp";
    // Atomic 0600 creation avoids TOCTOU world-readable exposure
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n <= 0) {
            ::close(fd);
            ::unlink(tmp.c_str());
            return false;
        }
        written += static_cast<size_t>(n);
    }
    ::fsync(fd);
    ::close(fd);
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        return false;
    }
    return true;
}
#endif

} // namespace

std::string ConfigStore::defaultPortablePath()
{
    const std::string dir = portableBaseDirectory();
    if (canWriteToDirectory(dir)) {
#ifdef _WIN32
        return dir + "\\omg-desktop.json";
#else
        return dir + "/omg-desktop.json";
#endif
    }
    return fallbackConfigPath();
}

std::string ConfigStore::activePath() const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    return activePath_;
}

bool ConfigStore::isPortableLocation() const noexcept
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    return portableLocation_;
}

bool ConfigStore::load(const std::string& utf8Path)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    activePath_ = utf8Path;
    portableLocation_ = (utf8Path.rfind(portableBaseDirectory(), 0) == 0);
    profiles_.clear();
    tlsPins_.clear();
    prefs_ = AppPreferences{};

    std::string raw;
    bool exists = false;
    if (!readFileUtf8(utf8Path, raw, exists)) return false;
    if (!exists) return true;

    const auto rootOpt = parseJson(raw);
    if (!rootOpt || !rootOpt->isObject()) return false;
    const JsonValue& root = *rootOpt;

    if (const JsonValue* prefsObj = root.find("preferences"); prefsObj && prefsObj->isObject()) {
        prefs_.speedMode = prefsObj->getBool("speedMode", true);
        prefs_.casSharpness = std::clamp(prefsObj->getInt("casSharpness", 1), 0, 2);
        prefs_.captureKeyboard = prefsObj->getBool("captureKeyboard", false);
        prefs_.scaleFit = prefsObj->getBool("scaleFit", true);
        prefs_.syncClipboard = prefsObj->getBool("syncClipboard", true);
        prefs_.macSwapCmdCtrl = prefsObj->getBool("macSwapCmdCtrl", true);
        prefs_.windowWidth = std::clamp(prefsObj->getInt("windowWidth", 1120), 640, 7680);
        prefs_.windowHeight = std::clamp(prefsObj->getInt("windowHeight", 720), 480, 4320);
    }

    if (const JsonValue* arr = root.find("profiles"); arr && arr->isArray()) {
        for (const JsonValue& item : arr->asArray()) {
            if (!item.isObject()) continue;
            ServerProfile p;
            p.id = item.getString("id");
            p.kind = (item.getString("kind") == "vnc") ? ProfileKind::DirectVnc : ProfileKind::Guacamole;
            p.name = item.getString("name");
            p.address = item.getString("address");
            p.username = item.getString("username");
            p.rememberPassword = item.getBool("rememberPassword", true);
            p.lastConnectionId = item.getString("lastConnectionId");
            p.lastDataSource = item.getString("lastDataSource");
            std::string enc = item.getString("passwordProtected");
            if (enc.empty()) enc = item.getString("passwordDpapi");
            if (!enc.empty()) {
                if (auto dec = unprotectSecretFromBase64(enc)) {
                    p.password = std::move(*dec);
                }
            }
            if (!p.id.empty() && !p.address.empty()) {
                profiles_.push_back(std::move(p));
            }
        }
    }

    if (const JsonValue* pins = root.find("tlsPins"); pins && pins->isObject()) {
        for (const auto& [k, v] : pins->asObject()) {
            if (v.isString() && !v.asString().empty()) {
                tlsPins_[k] = v.asString();
            }
        }
    }
    return true;
}

bool ConfigStore::save(const std::string& utf8Path) const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    JsonValue::Object root;
    root["version"] = 1;

    JsonValue::Object prefsObj;
    prefsObj["speedMode"] = prefs_.speedMode;
    prefsObj["casSharpness"] = prefs_.casSharpness;
    prefsObj["captureKeyboard"] = prefs_.captureKeyboard;
    prefsObj["scaleFit"] = prefs_.scaleFit;
    prefsObj["syncClipboard"] = prefs_.syncClipboard;
    prefsObj["macSwapCmdCtrl"] = prefs_.macSwapCmdCtrl;
    prefsObj["windowWidth"] = prefs_.windowWidth;
    prefsObj["windowHeight"] = prefs_.windowHeight;
    root["preferences"] = JsonValue(std::move(prefsObj));

    JsonValue::Array arr;
    for (const ServerProfile& p : profiles_) {
        JsonValue::Object item;
        item["id"] = p.id;
        item["kind"] = (p.kind == ProfileKind::DirectVnc) ? "vnc" : "guacamole";
        item["name"] = p.name;
        item["address"] = p.address;
        item["username"] = p.username;
        item["rememberPassword"] = p.rememberPassword;
        item["lastConnectionId"] = p.lastConnectionId;
        item["lastDataSource"] = p.lastDataSource;
        if (p.rememberPassword && !p.password.empty()) {
            if (auto enc = protectSecretToBase64(p.password)) {
                item["passwordProtected"] = std::move(*enc);
            }
        }
        arr.push_back(JsonValue(std::move(item)));
    }
    root["profiles"] = JsonValue(std::move(arr));

    JsonValue::Object pins;
    for (const auto& [k, v] : tlsPins_) {
        pins[k] = v;
    }
    root["tlsPins"] = JsonValue(std::move(pins));

    const std::string json = serializeJson(JsonValue(std::move(root)), true) + "\n";
    return writeFileAtomic(utf8Path, json);
}

ServerProfile* ConfigStore::findProfile(std::string_view id)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    for (ServerProfile& p : profiles_) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

void ConfigStore::upsertProfile(const ServerProfile& p)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    if (ServerProfile* existing = findProfile(p.id)) {
        *existing = p;
        return;
    }
    profiles_.push_back(p);
}

bool ConfigStore::removeProfile(std::string_view id)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const auto it = std::remove_if(
        profiles_.begin(), profiles_.end(), [&](const ServerProfile& p) { return p.id == id; });
    if (it == profiles_.end()) return false;
    profiles_.erase(it, profiles_.end());
    return true;
}

ConfigStore::PinStatus ConfigStore::checkTlsPin(std::string_view hostKey, std::string_view sha256Hex) const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const auto it = tlsPins_.find(hostKey);
    if (it == tlsPins_.end()) return PinStatus::Unknown;
    return (it->second == sha256Hex) ? PinStatus::Match : PinStatus::Mismatch;
}

void ConfigStore::trustTlsPin(std::string_view hostKey, std::string_view sha256Hex)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    tlsPins_[std::string(hostKey)] = std::string(sha256Hex);
}

std::optional<std::string> ConfigStore::getTlsPin(std::string_view hostKey) const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const auto it = tlsPins_.find(hostKey);
    if (it == tlsPins_.end()) return std::nullopt;
    return it->second;
}

} // namespace omg
