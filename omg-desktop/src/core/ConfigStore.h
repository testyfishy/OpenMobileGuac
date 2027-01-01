#pragma once

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace omg {

enum class ProfileKind {
    Guacamole,
    DirectVnc,
};

struct ServerProfile {
    std::string id;
    ProfileKind kind = ProfileKind::Guacamole;
    std::string name;
    std::string address;
    std::string username;
    std::string password; // Stored OS-encrypted in vault, plaintext only in memory
    bool rememberPassword = true;
    std::string lastConnectionId;
    std::string lastDataSource;
};

struct AppPreferences {
    bool speedMode = true;
    int casSharpness = 1; // 0 = Off, 1 = Crisp (0.55), 2 = Max (0.90)
    bool captureKeyboard = false;
    bool scaleFit = true;
    bool syncClipboard = true;
    bool macSwapCmdCtrl = true;
    int windowWidth = 1120;
    int windowHeight = 720;
};

class ConfigStore {
public:
    ConfigStore() = default;
    ~ConfigStore();

    static std::string defaultPortablePath();

    // Zero-sidecar encrypted OS vault storage (primary path for the desktop app).
    bool loadVault();
    bool saveVault() const;
    bool saveActive() const;
    std::string storageLabel() const;
    bool usingOsVault() const noexcept;

    // Explicit file-path load/save (retained for unit tests and explicit import/export).
    bool load(const std::string& utf8Path);
    bool save(const std::string& utf8Path) const;

    std::string activePath() const;
    bool isPortableLocation() const noexcept;

    // UI-thread accessors (synchronized internally for cross-thread TLS pin / save safety)
    std::vector<ServerProfile>& profiles() noexcept { return profiles_; }
    const std::vector<ServerProfile>& profiles() const noexcept { return profiles_; }
    ServerProfile* findProfile(std::string_view id);
    void upsertProfile(const ServerProfile& p);
    bool removeProfile(std::string_view id);

    AppPreferences& prefs() noexcept { return prefs_; }
    const AppPreferences& prefs() const noexcept { return prefs_; }

    enum class PinStatus { Unknown, Match, Mismatch };
    PinStatus checkTlsPin(std::string_view hostKey, std::string_view sha256Hex) const;
    void trustTlsPin(std::string_view hostKey, std::string_view sha256Hex);
    std::optional<std::string> getTlsPin(std::string_view hostKey) const;

    // Per-connection remembered Guacamole `required` parameters (stored encrypted in vault).
    std::map<std::string, std::string> getRememberedParams(
        std::string_view profileId, std::string_view connId) const;
    void setRememberedParams(
        std::string_view profileId,
        std::string_view connId,
        const std::map<std::string, std::string>& params);
    void clearRememberedParams(std::string_view profileId, std::string_view connId);

private:
    void wipeAllSecretsLocked() noexcept;

    mutable std::recursive_mutex mu_;
    std::string activePath_;
    bool portableLocation_ = false;
    bool usingOsVault_ = true;
    std::vector<ServerProfile> profiles_;
    AppPreferences prefs_;
    std::map<std::string, std::string, std::less<>> tlsPins_;
    // profileId -> connId -> (paramName -> paramValue)
    std::map<
        std::string,
        std::map<std::string, std::map<std::string, std::string>, std::less<>>,
        std::less<>>
        rememberedParams_;
};

} // namespace omg
