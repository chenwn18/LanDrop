#pragma once

#include <filesystem>
#include <string>

#include "common.h"

namespace landrop {

namespace fs = std::filesystem;

struct AppSettings {
    fs::path receiveDirectory;
    bool allowIncoming = true;
    // FTP defaults: enabled at application start, follows the receive
    // directory, anonymous read/write, unprivileged port 2121.
    fs::path ftpRoot;
    uint16_t ftpPort = kDefaultFtpPort;
    std::string ftpUsername;
    std::string ftpPassword;
    // Set when settings.ini cannot be read in full, or contains an ftp_user
    // or ftp_password value that cannot be represented (not UTF-8, longer
    // than 256 bytes, or a password without a username). Starting FTP with
    // only part of a credential pair would silently turn a protected server
    // into an anonymous or empty-password one, so callers must refuse to
    // start it until the configuration is corrected.
    bool ftpCredentialsInvalid = false;
};

class SettingsStore {
public:
    static fs::path settingsPath();
    static AppSettings load();
    static bool save(const AppSettings& settings, std::string& error);

    // Explicit-path variants used by tests and tools that must not touch the
    // real configuration directory. `loadFrom` also writes the migrated
    // defaults to `primaryPath` when no primary settings file exists.
    static AppSettings loadFrom(const fs::path& primaryPath,
                                const fs::path& legacyPath,
                                const fs::path& defaultReceiveDirectory);
    static bool saveTo(const fs::path& path, const AppSettings& settings,
                       std::string& error);
};

}  // namespace landrop
