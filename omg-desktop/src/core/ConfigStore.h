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
    std::string password; // Stored OS-encrypted on disk, plaintext only in memory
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
    static std::string defaultPortablePath();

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

private:
    mutable std::recursive_mutex mu_;
    std::string activePath_;
    bool portableLocation_ = true;
    std::vector<ServerProfile> profiles_;
    AppPreferences prefs_;
    std::map<std::string, std::string, std::less<>> tlsPins_;
};

} // namespace omg
