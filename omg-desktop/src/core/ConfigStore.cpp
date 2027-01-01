#include "core/ConfigStore.h"

#include "core/Crypto.h"
#include "core/DiagnosticLog.h"
#include "core/Json.h"
#include "core/SecureString.h"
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
#include <iterator>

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

std::string fallbackConfigPath(bool createDir)
{
    wchar_t* localAppData = nullptr;
    std::wstring base = L".";
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData) {
        base = localAppData;
        CoTaskMemFree(localAppData);
    }
    std::wstring dir = base + L"\\OpenMobileGuac";
    if (createDir) {
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    return toUtf8(dir + L"\\omg-desktop.json");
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

std::string fallbackConfigPath(bool createDir)
{
    const char* home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        return {};
    }
    const std::string appSupport = std::string(home) + "/Library/Application Support";
    const std::string dir = appSupport + "/OpenMobileGuac";
    if (createDir) {
        mkdir(appSupport.c_str(), 0700);
        mkdir(dir.c_str(), 0700);
    }
    return dir + "/omg-desktop.json";
}

std::string legacyMacMasterKeyPath()
{
    const char* home = std::getenv("HOME");
    if (!home || home[0] == '\0') {
        return {};
    }
    return std::string(home) + "/Library/Application Support/OpenMobileGuac/.master.key";
}

bool readFileUtf8(const std::string& path, std::string& out, bool& exists)
{
    exists = false;
    if (path.empty()) return true;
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

using RememberedParamsMap = std::map<
    std::string,
    std::map<std::string, std::map<std::string, std::string>, std::less<>>,
    std::less<>>;

void parseConfigRoot(
    const JsonValue& root,
    bool fromEncryptedVault,
    AppPreferences& prefs,
    std::vector<ServerProfile>& profiles,
    std::map<std::string, std::string, std::less<>>& tlsPins,
    RememberedParamsMap& rememberedParams)
{
    if (const JsonValue* prefsObj = root.find("preferences"); prefsObj && prefsObj->isObject()) {
        prefs.speedMode = prefsObj->getBool("speedMode", true);
        prefs.casSharpness = std::clamp(prefsObj->getInt("casSharpness", 1), 0, 2);
        prefs.captureKeyboard = prefsObj->getBool("captureKeyboard", false);
        prefs.scaleFit = prefsObj->getBool("scaleFit", true);
        prefs.syncClipboard = prefsObj->getBool("syncClipboard", true);
        prefs.macSwapCmdCtrl = prefsObj->getBool("macSwapCmdCtrl", true);
        prefs.windowWidth = std::clamp(prefsObj->getInt("windowWidth", 1120), 640, 7680);
        prefs.windowHeight = std::clamp(prefsObj->getInt("windowHeight", 720), 480, 4320);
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

            if (fromEncryptedVault) {
                std::string pw = item.getString("password");
                if (!pw.empty()) {
                    p.password = std::move(pw);
                }
            }
            if (p.password.empty()) {
                std::string enc = item.getString("passwordProtected");
                if (enc.empty()) enc = item.getString("passwordDpapi");
                if (!enc.empty()) {
                    if (auto dec = unprotectSecretFromBase64(enc)) {
                        p.password = std::move(*dec);
                    }
                }
            }
            if (!p.id.empty() && !p.address.empty()) {
                profiles.push_back(std::move(p));
            }
        }
    }

    if (const JsonValue* pins = root.find("tlsPins"); pins && pins->isObject()) {
        for (const auto& [k, v] : pins->asObject()) {
            if (v.isString() && !v.asString().empty()) {
                tlsPins[k] = v.asString();
            }
        }
    }

    const JsonValue* remNode = fromEncryptedVault
        ? root.find("rememberedParams")
        : root.find("rememberedParamsProtected");
    if (!remNode && fromEncryptedVault) {
        remNode = root.find("rememberedParamsProtected");
    }
    const bool decryptRemValues = !fromEncryptedVault || (remNode == root.find("rememberedParamsProtected"));

    if (remNode && remNode->isObject()) {
        for (const auto& [profId, connsVal] : remNode->asObject()) {
            if (!connsVal.isObject() || profId.empty()) continue;
            for (const auto& [connId, paramsVal] : connsVal.asObject()) {
                if (!paramsVal.isObject() || connId.empty()) continue;
                std::map<std::string, std::string> entry;
                for (const auto& [paramName, paramVal] : paramsVal.asObject()) {
                    if (!paramVal.isString() || paramName.empty()) continue;
                    if (decryptRemValues) {
                        if (auto dec = unprotectSecretFromBase64(paramVal.asString())) {
                            entry[paramName] = std::move(*dec);
                        }
                    } else {
                        entry[paramName] = paramVal.asString();
                    }
                }
                if (!entry.empty()) {
                    rememberedParams[profId][connId] = std::move(entry);
                }
            }
        }
    }
}

JsonValue buildConfigJson(
    bool forEncryptedVault,
    const AppPreferences& prefs,
    const std::vector<ServerProfile>& profiles,
    const std::map<std::string, std::string, std::less<>>& tlsPins,
    const RememberedParamsMap& rememberedParams)
{
    JsonValue::Object root;
    root["version"] = forEncryptedVault ? 2 : 1;

    JsonValue::Object prefsObj;
    prefsObj["speedMode"] = prefs.speedMode;
    prefsObj["casSharpness"] = prefs.casSharpness;
    prefsObj["captureKeyboard"] = prefs.captureKeyboard;
    prefsObj["scaleFit"] = prefs.scaleFit;
    prefsObj["syncClipboard"] = prefs.syncClipboard;
    prefsObj["macSwapCmdCtrl"] = prefs.macSwapCmdCtrl;
    prefsObj["windowWidth"] = prefs.windowWidth;
    prefsObj["windowHeight"] = prefs.windowHeight;
    root["preferences"] = JsonValue(std::move(prefsObj));

    JsonValue::Array arr;
    for (const ServerProfile& p : profiles) {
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
            if (forEncryptedVault) {
                item["password"] = p.password;
            } else if (auto enc = protectSecretToBase64(p.password)) {
                item["passwordProtected"] = std::move(*enc);
            }
        }
        arr.push_back(JsonValue(std::move(item)));
    }
    root["profiles"] = JsonValue(std::move(arr));

    JsonValue::Object pins;
    for (const auto& [k, v] : tlsPins) {
        pins[k] = v;
    }
    root["tlsPins"] = JsonValue(std::move(pins));

    if (!rememberedParams.empty()) {
        JsonValue::Object remRoot;
        for (const auto& [profId, conns] : rememberedParams) {
            JsonValue::Object connObj;
            for (const auto& [connId, params] : conns) {
                JsonValue::Object paramObj;
                for (const auto& [k, v] : params) {
                    if (forEncryptedVault) {
                        paramObj[k] = v;
                    } else if (auto enc = protectSecretToBase64(v)) {
                        paramObj[k] = std::move(*enc);
                    }
                }
                if (!paramObj.empty()) {
                    connObj[connId] = JsonValue(std::move(paramObj));
                }
            }
            if (!connObj.empty()) {
                remRoot[profId] = JsonValue(std::move(connObj));
            }
        }
        if (!remRoot.empty()) {
            root[forEncryptedVault ? "rememberedParams" : "rememberedParamsProtected"] =
                JsonValue(std::move(remRoot));
        }
    }

    return JsonValue(std::move(root));
}

} // namespace

ConfigStore::~ConfigStore()
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    wipeAllSecretsLocked();
}

void ConfigStore::wipeAllSecretsLocked() noexcept
{
    for (ServerProfile& p : profiles_) {
        secureWipeString(p.password);
    }
    for (auto& [profId, conns] : rememberedParams_) {
        for (auto& [connId, params] : conns) {
            for (auto& [k, v] : params) {
                secureWipeString(v);
            }
        }
    }
}

std::string ConfigStore::defaultPortablePath()
{
    return fallbackConfigPath(/*createDir=*/false);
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

bool ConfigStore::usingOsVault() const noexcept
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    return usingOsVault_;
}

std::string ConfigStore::storageLabel() const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    if (usingOsVault_) {
#ifdef _WIN32
        return "Windows Encrypted Vault (DPAPI)";
#else
        return "macOS Encrypted Vault (Keychain)";
#endif
    }
    return activePath_;
}

bool ConfigStore::loadVault()
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    wipeAllSecretsLocked();
    usingOsVault_ = true;
    portableLocation_ = false;
    activePath_.clear();
    profiles_.clear();
    tlsPins_.clear();
    rememberedParams_.clear();
    prefs_ = AppPreferences{};

    // 1. Primary path: load encrypted OS vault blob
    std::vector<uint8_t> blob;
    if (loadOsVaultBlob(blob)) {
        auto jsonOpt = openVaultBlob(blob.data(), blob.size());
        if (!jsonOpt) {
            diagLog().error("vault", "Failed to decrypt OS vault blob; refusing to overwrite vault");
            return false;
        }
        const auto rootOpt = parseJson(*jsonOpt);
        secureWipeString(*jsonOpt);
        if (!rootOpt || !rootOpt->isObject()) {
            diagLog().error("vault", "Decrypted OS vault JSON is malformed");
            return false;
        }
        parseConfigRoot(*rootOpt, /*fromEncryptedVault=*/true, prefs_, profiles_, tlsPins_, rememberedParams_);
        diagLog().info("vault", "Loaded encrypted OS vault");
        return true;
    }

    // 2. One-time legacy migration: check old omg-desktop.json beside exe and in AppData/AppSupport
    std::vector<std::string> legacyCandidates;
    const std::string baseDir = portableBaseDirectory();
#ifdef _WIN32
    legacyCandidates.push_back(baseDir + "\\omg-desktop.json");
#else
    legacyCandidates.push_back(baseDir + "/omg-desktop.json");
#endif
    const std::string appDataPath = fallbackConfigPath(/*createDir=*/false);
    if (!appDataPath.empty()
        && std::find(legacyCandidates.begin(), legacyCandidates.end(), appDataPath) == legacyCandidates.end()) {
        legacyCandidates.push_back(appDataPath);
    }

    for (const std::string& legacyPath : legacyCandidates) {
        std::string raw;
        bool exists = false;
        if (!readFileUtf8(legacyPath, raw, exists) || !exists) {
            continue;
        }
        const auto rootOpt = parseJson(raw);
        secureWipeString(raw);
        if (!rootOpt || !rootOpt->isObject()) {
            continue;
        }

        parseConfigRoot(*rootOpt, /*fromEncryptedVault=*/false, prefs_, profiles_, tlsPins_, rememberedParams_);

        // Persist to OS vault and verify decrypt round-trip BEFORE deleting legacy file.
        if (saveVault()) {
            std::vector<uint8_t> verifyBlob;
            bool verified = false;
            if (loadOsVaultBlob(verifyBlob)) {
                if (auto verifyJson = openVaultBlob(verifyBlob.data(), verifyBlob.size())) {
                    const auto verifyParsed = parseJson(*verifyJson);
                    secureWipeString(*verifyJson);
                    verified = verifyParsed.has_value() && verifyParsed->isObject();
                }
            }
            if (verified) {
                (void)secureDeleteFile(legacyPath);
#ifndef _WIN32
                const std::string legacyKey = legacyMacMasterKeyPath();
                if (!legacyKey.empty()) {
                    (void)secureDeleteFile(legacyKey);
                }
#endif
                diagLog().info("vault", "Migrated legacy config into encrypted OS vault and securely deleted legacy file");
            } else {
                diagLog().warn("vault", "Vault migration verification failed; keeping legacy config file intact");
            }
        } else {
            diagLog().warn("vault", "Could not save migrated config to OS vault; keeping legacy config file intact");
        }
        return true;
    }

    // 3. Fresh install: empty vault ready to save on first change
    diagLog().info("vault", "Initialized fresh encrypted OS vault");
    return true;
}

bool ConfigStore::saveVault() const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const JsonValue root = buildConfigJson(
        /*forEncryptedVault=*/true, prefs_, profiles_, tlsPins_, rememberedParams_);
    std::string json = serializeJson(root, /*pretty=*/false);
    auto sealed = sealVaultBlob(json);
    secureWipeString(json);
    if (!sealed) {
        diagLog().error("vault", "Failed to seal encrypted OS vault blob");
        return false;
    }
    if (!saveOsVaultBlob(sealed->data(), sealed->size())) {
        diagLog().error("vault", "Failed to persist encrypted OS vault blob");
        return false;
    }
    return true;
}

bool ConfigStore::saveActive() const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    if (usingOsVault_) {
        return saveVault();
    }
    if (!activePath_.empty()) {
        return save(activePath_);
    }
    return false;
}

bool ConfigStore::load(const std::string& utf8Path)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    wipeAllSecretsLocked();
    usingOsVault_ = false;
    activePath_ = utf8Path;
    portableLocation_ = (utf8Path.rfind(portableBaseDirectory(), 0) == 0);
    profiles_.clear();
    tlsPins_.clear();
    rememberedParams_.clear();
    prefs_ = AppPreferences{};

    std::string raw;
    bool exists = false;
    if (!readFileUtf8(utf8Path, raw, exists)) return false;
    if (!exists) return true;

    const auto rootOpt = parseJson(raw);
    secureWipeString(raw);
    if (!rootOpt || !rootOpt->isObject()) return false;

    parseConfigRoot(*rootOpt, /*fromEncryptedVault=*/false, prefs_, profiles_, tlsPins_, rememberedParams_);
    return true;
}

bool ConfigStore::save(const std::string& utf8Path) const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const JsonValue root = buildConfigJson(
        /*forEncryptedVault=*/false, prefs_, profiles_, tlsPins_, rememberedParams_);
    std::string json = serializeJson(root, /*pretty=*/true) + "\n";
    const bool ok = writeFileAtomic(utf8Path, json);
    secureWipeString(json);
    return ok;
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
        secureWipeString(existing->password);
        *existing = p;
        return;
    }
    profiles_.push_back(p);
}

bool ConfigStore::removeProfile(std::string_view id)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    bool found = false;
    for (auto it = profiles_.begin(); it != profiles_.end();) {
        if (it->id == id) {
            secureWipeString(it->password);
            it = profiles_.erase(it);
            found = true;
        } else {
            ++it;
        }
    }
    if (const auto remIt = rememberedParams_.find(id); remIt != rememberedParams_.end()) {
        for (auto& [connId, params] : remIt->second) {
            for (auto& [k, v] : params) {
                secureWipeString(v);
            }
        }
        rememberedParams_.erase(remIt);
    }
    return found;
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

std::map<std::string, std::string> ConfigStore::getRememberedParams(
    std::string_view profileId, std::string_view connId) const
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const auto pit = rememberedParams_.find(profileId);
    if (pit == rememberedParams_.end()) return {};
    const auto cit = pit->second.find(connId);
    if (cit == pit->second.end()) return {};
    return cit->second;
}

void ConfigStore::setRememberedParams(
    std::string_view profileId,
    std::string_view connId,
    const std::map<std::string, std::string>& params)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    if (profileId.empty() || connId.empty()) return;
    if (params.empty()) {
        clearRememberedParams(profileId, connId);
        return;
    }
    auto& connMap = rememberedParams_[std::string(profileId)];
    if (const auto cit = connMap.find(connId); cit != connMap.end()) {
        for (auto& [k, v] : cit->second) {
            secureWipeString(v);
        }
        cit->second = params;
    } else {
        connMap.emplace(std::string(connId), params);
    }
}

void ConfigStore::clearRememberedParams(std::string_view profileId, std::string_view connId)
{
    std::lock_guard<std::recursive_mutex> lock(mu_);
    const auto pit = rememberedParams_.find(profileId);
    if (pit == rememberedParams_.end()) return;
    const auto cit = pit->second.find(connId);
    if (cit == pit->second.end()) return;
    for (auto& [k, v] : cit->second) {
        secureWipeString(v);
    }
    pit->second.erase(cit);
    if (pit->second.empty()) {
        rememberedParams_.erase(pit);
    }
}

} // namespace omg
