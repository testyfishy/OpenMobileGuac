#pragma once

#include <map>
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
    // Guacamole: base URL (e.g. https://server.hamster-shiner.ts.net:8459/guacamole/)
    // DirectVnc: host:port (e.g. 192.168.1.50:5900 or my-pc.ts.net:5900)
    std::string address;
    std::string username;
    std::string password; // Stored DPAPI-encrypted on disk, plaintext only in memory
    bool rememberPassword = true;
    std::string lastConnectionId;
    std::string lastDataSource;
};

struct AppPreferences {
    bool speedMode = true;           // Default optimized for speed; 1-click toggle to Quality
    int casSharpness = 1;            // 0 = Off, 1 = Crisp (0.55), 2 = Max (0.90)
    bool captureKeyboard = false;    // Optional WH_KEYBOARD_LL capture for Alt+Tab / Win / Ctrl+W
    bool scaleFit = true;            // true = Fit aspect ratio, false = 1:1 native pixels
    bool syncClipboard = true;
    int windowWidth = 1280;
    int windowHeight = 820;
};

class ConfigStore {
public:
    static std::wstring defaultPortablePath();

    bool load(const std::wstring& path);
    bool save(const std::wstring& path) const;

    const std::wstring& activePath() const noexcept { return activePath_; }
    bool isPortableLocation() const noexcept { return portableLocation_; }

    std::vector<ServerProfile>& profiles() noexcept { return profiles_; }
    const std::vector<ServerProfile>& profiles() const noexcept { return profiles_; }
    ServerProfile* findProfile(std::string_view id);
    void upsertProfile(const ServerProfile& p);
    bool removeProfile(std::string_view id);

    AppPreferences& prefs() noexcept { return prefs_; }
    const AppPreferences& prefs() const noexcept { return prefs_; }

    // TLS SHA-256 leaf cert pin store (key = "host:port")
    enum class PinStatus { Unknown, Match, Mismatch };
    PinStatus checkTlsPin(std::string_view hostKey, std::string_view sha256Hex) const;
    void trustTlsPin(std::string_view hostKey, std::string_view sha256Hex);
    std::optional<std::string> getTlsPin(std::string_view hostKey) const;

private:
    std::wstring activePath_;
    bool portableLocation_ = true;
    std::vector<ServerProfile> profiles_;
    AppPreferences prefs_;
    std::map<std::string, std::string, std::less<>> tlsPins_;
};

} // namespace omg
