#include "core/ConfigStore.h"

#include "core/Crypto.h"
#include "core/Json.h"
#include "core/Utf8.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace omg {

namespace {

std::wstring exeDirectory()
{
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0 || len >= std::size(buf)) {
        return L".";
    }
    std::wstring path(buf, len);
    const size_t slash = path.find_last_of(L"\\/");
    return (slash != std::wstring::npos) ? path.substr(0, slash) : L".";
}

std::wstring fallbackAppDataPath()
{
    wchar_t* localAppData = nullptr;
    std::wstring base = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        base = localAppData;
        CoTaskMemFree(localAppData);
    }
    std::wstring dir = base + L"\\OpenMobileGuac";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\omg-desktop.json";
}

bool canWriteToDirectory(const std::wstring& dir)
{
    const std::wstring probe = dir + L"\\.omg-write-probe.tmp";
    HANDLE h = CreateFileW(
        probe.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(h);
    return true;
}

bool writeFileAtomic(const std::wstring& path, const std::string& content)
{
    const std::wstring tmpPath = path + L".tmp";
    HANDLE h = CreateFileW(
        tmpPath.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    const BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);

    if (!ok || written != content.size()) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    if (!MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

} // namespace

std::wstring ConfigStore::defaultPortablePath()
{
    const std::wstring dir = exeDirectory();
    if (canWriteToDirectory(dir)) {
        return dir + L"\\omg-desktop.json";
    }
    return fallbackAppDataPath();
}

bool ConfigStore::load(const std::wstring& path)
{
    activePath_ = path;
    portableLocation_ = (path.rfind(exeDirectory(), 0) == 0);
    profiles_.clear();
    tlsPins_.clear();
    prefs_ = AppPreferences{};

    HANDLE h = CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return true; // Fresh portable start
    }

    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }

    std::string raw(static_cast<size_t>(sz.QuadPart), '\0');
    DWORD readBytes = 0;
    const BOOL ok = ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &readBytes, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    raw.resize(readBytes);

    const auto rootOpt = parseJson(raw);
    if (!rootOpt || !rootOpt->isObject()) {
        return false;
    }
    const JsonValue& root = *rootOpt;

    if (const JsonValue* prefsObj = root.find("preferences"); prefsObj && prefsObj->isObject()) {
        prefs_.speedMode = prefsObj->getBool("speedMode", true);
        prefs_.casSharpness = std::clamp(prefsObj->getInt("casSharpness", 1), 0, 2);
        prefs_.captureKeyboard = prefsObj->getBool("captureKeyboard", false);
        prefs_.scaleFit = prefsObj->getBool("scaleFit", true);
        prefs_.syncClipboard = prefsObj->getBool("syncClipboard", true);
        prefs_.windowWidth = std::clamp(prefsObj->getInt("windowWidth", 1280), 640, 7680);
        prefs_.windowHeight = std::clamp(prefsObj->getInt("windowHeight", 820), 480, 4320);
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
            const std::string enc = item.getString("passwordDpapi");
            if (!enc.empty()) {
                if (auto dec = dpapiDecryptFromBase64(enc)) {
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

bool ConfigStore::save(const std::wstring& path) const
{
    JsonValue::Object root;
    root["version"] = 1;

    JsonValue::Object prefsObj;
    prefsObj["speedMode"] = prefs_.speedMode;
    prefsObj["casSharpness"] = prefs_.casSharpness;
    prefsObj["captureKeyboard"] = prefs_.captureKeyboard;
    prefsObj["scaleFit"] = prefs_.scaleFit;
    prefsObj["syncClipboard"] = prefs_.syncClipboard;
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
            if (auto enc = dpapiEncryptToBase64(p.password)) {
                item["passwordDpapi"] = std::move(*enc);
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
    return writeFileAtomic(path, json);
}

ServerProfile* ConfigStore::findProfile(std::string_view id)
{
    for (ServerProfile& p : profiles_) {
        if (p.id == id) return &p;
    }
    return nullptr;
}

void ConfigStore::upsertProfile(const ServerProfile& p)
{
    if (ServerProfile* existing = findProfile(p.id)) {
        *existing = p;
        return;
    }
    profiles_.push_back(p);
}

bool ConfigStore::removeProfile(std::string_view id)
{
    const auto it = std::remove_if(
        profiles_.begin(), profiles_.end(), [&](const ServerProfile& p) { return p.id == id; });
    if (it == profiles_.end()) return false;
    profiles_.erase(it, profiles_.end());
    return true;
}

ConfigStore::PinStatus ConfigStore::checkTlsPin(std::string_view hostKey, std::string_view sha256Hex) const
{
    const auto it = tlsPins_.find(hostKey);
    if (it == tlsPins_.end()) return PinStatus::Unknown;
    return (it->second == sha256Hex) ? PinStatus::Match : PinStatus::Mismatch;
}

void ConfigStore::trustTlsPin(std::string_view hostKey, std::string_view sha256Hex)
{
    tlsPins_[std::string(hostKey)] = std::string(sha256Hex);
}

std::optional<std::string> ConfigStore::getTlsPin(std::string_view hostKey) const
{
    const auto it = tlsPins_.find(hostKey);
    if (it == tlsPins_.end()) return std::nullopt;
    return it->second;
}

} // namespace omg
