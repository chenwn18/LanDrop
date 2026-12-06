#include "settings.h"

#include <sstream>

#include "platform.h"
#include "util.h"

namespace landrop {
namespace {

bool parseEnabled(const std::string& value, bool& enabled) {
    const std::string normalized = toLowerAscii(trim(value));
    if (normalized == "1" || normalized == "true" || normalized == "yes" ||
        normalized == "on") {
        enabled = true;
        return true;
    }
    if (normalized == "0" || normalized == "false" || normalized == "no" ||
        normalized == "off") {
        enabled = false;
        return true;
    }
    return false;
}

}  // namespace

fs::path SettingsStore::settingsPath() {
    return platform::configDirectory() / pathFromUtf8("settings.ini");
}

AppSettings SettingsStore::load() {
    return loadFrom(
        settingsPath(),
        platform::userConfigDirectory() / pathFromUtf8("settings.ini"),
        platform::defaultReceiveDirectory());
}

AppSettings SettingsStore::loadFrom(const fs::path& primaryPath,
                                    const fs::path& legacyPath,
                                    const fs::path& defaultReceiveDirectory) {
    AppSettings settings;
    settings.receiveDirectory = defaultReceiveDirectory;
    settings.allowIncoming = true;

    std::error_code primaryStatusError;
    // A status error (for example, an inaccessible parent directory) is not
    // proof that the file is absent. Treat it as present so FTP stays closed
    // instead of falling back to anonymous defaults.
    const bool primaryOnDisk =
        fs::exists(primaryPath, primaryStatusError) ||
        static_cast<bool>(primaryStatusError);
    FileReader reader;
    std::string error;
    const bool primaryOpened = reader.open(primaryPath, error);
    if (primaryOnDisk && !primaryOpened) {
        // The file exists but cannot be opened (permissions, sharing
        // violation, or a directory). Never replace a configuration we
        // could not read; run with defaults for this session, but keep FTP
        // closed because we cannot know whether credentials were configured.
        settings.ftpCredentialsInvalid = true;
        return settings;
    }
    bool needsSave = !primaryOnDisk && !primaryOpened;
    bool legacyOnDisk = false;
    if (!primaryOpened) {
        // Older builds stored settings under the per-user config directory.
        // Load once from there and write a copy next to the executable.
        if (legacyPath != primaryPath) {
            std::error_code legacyStatusError;
            legacyOnDisk =
                fs::exists(legacyPath, legacyStatusError) ||
                static_cast<bool>(legacyStatusError);
            (void)reader.open(legacyPath, error);
        }
    }
    const bool legacySource = !primaryOpened && reader.isOpen();
    if (!primaryOpened && !reader.isOpen() && legacyOnDisk) {
        // Do not replace an unreadable legacy configuration with anonymous
        // defaults; keep FTP closed until the user fixes the file.
        settings.ftpCredentialsInvalid = true;
        needsSave = false;
    }

    std::string contents;
    if (reader.isOpen()) {
        if (reader.size() > 64 * 1024) {
            // Do not overwrite a file we cannot safely parse, and do not
            // start FTP without knowing whether credentials are present.
            settings.ftpCredentialsInvalid = true;
            return settings;
        }
        if (reader.size() == 0) {
            // A zero-byte file is indistinguishable from a first-run stub;
            // replace it with the defaults below instead of leaving the app
            // without a usable configuration file.
            needsSave = true;
        } else {
            contents.assign(static_cast<std::size_t>(reader.size()), '\0');
            std::size_t obtained = 0;
            if (!reader.read(contents.data(), contents.size(), obtained,
                             error) ||
                obtained != contents.size()) {
                settings.ftpCredentialsInvalid = true;
                return settings;
            }
        }
    }

    std::istringstream stream(contents);
    std::string line;
    while (std::getline(stream, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        line = trim(line);
        if (line.empty() || line.front() == '#' || line.front() == ';') {
            continue;
        }
        const std::size_t equals = line.find('=');
        if (equals == std::string::npos) {
            continue;
        }
        const std::string key = toLowerAscii(trim(line.substr(0, equals)));
        const std::string value = trim(line.substr(equals + 1));
        if (key == "receive_dir" && !value.empty() &&
            isValidUtf8(value)) {
            fs::path candidate = pathFromUtf8(value);
            if (candidate.is_absolute()) {
                settings.receiveDirectory = candidate;
            }
        } else if (key == "allow_incoming") {
            // The pre-portable per-user file predates the current meaning of
            // this switch. Start the first portable run from the built-in
            // default (receiving enabled) instead of migrating an old opt-out;
            // subsequent changes are stored in the portable settings file.
            if (!legacySource) {
                bool enabled = settings.allowIncoming;
                if (parseEnabled(value, enabled)) {
                    settings.allowIncoming = enabled;
                }
            }
        } else if (key == "ftp_root" && !value.empty() &&
                   isValidUtf8(value)) {
            fs::path candidate = expandUserPath(pathFromUtf8(value));
            if (candidate.is_absolute()) {
                settings.ftpRoot = candidate;
            }
        } else if (key == "ftp_port") {
            unsigned int port = 0;
            bool valid = !value.empty();
            for (char c : value) {
                if (c < '0' || c > '9') {
                    valid = false;
                    break;
                }
                port = port * 10 + static_cast<unsigned int>(c - '0');
                if (port > 65535) {
                    valid = false;
                    break;
                }
            }
            if (valid && port != 0) {
                settings.ftpPort = static_cast<uint16_t>(port);
            }
        } else if (key == "ftp_user") {
            if (isValidUtf8(value) && value.size() <= 256) {
                settings.ftpUsername = value;
            } else {
                // Never let a partially readable credential line turn the
                // server anonymous; the controller refuses to start FTP.
                settings.ftpCredentialsInvalid = true;
            }
        } else if (key == "ftp_password") {
            if (isValidUtf8(value) && value.size() <= 256) {
                settings.ftpPassword = value;
            } else {
                settings.ftpCredentialsInvalid = true;
            }
        }
    }
    if (!settings.ftpPassword.empty() && settings.ftpUsername.empty()) {
        // A password without a username is not a supported protection mode;
        // treating it as anonymous would silently expose the share.
        settings.ftpCredentialsInvalid = true;
    }
    if (needsSave && !settings.ftpCredentialsInvalid) {
        std::string saveError;
        (void)SettingsStore::saveTo(primaryPath, settings, saveError);
    }
    return settings;
}

bool SettingsStore::save(const AppSettings& settings, std::string& error) {
    return saveTo(settingsPath(), settings, error);
}

bool SettingsStore::saveTo(const fs::path& path, const AppSettings& settings,
                           std::string& error) {
    if (settings.receiveDirectory.empty()) {
        error = "接收目录为空";
        return false;
    }
    const std::string directory = genericPathToUtf8(settings.receiveDirectory);
    if (!isValidUtf8(directory) ||
        directory.find('\n') != std::string::npos ||
        directory.find('\r') != std::string::npos) {
        error = "接收目录包含无法保存的字符";
        return false;
    }
    std::string ftpRootText;
    if (!settings.ftpRoot.empty()) {
        ftpRootText = genericPathToUtf8(settings.ftpRoot);
        if (!isValidUtf8(ftpRootText) ||
            ftpRootText.find('\n') != std::string::npos ||
            ftpRootText.find('\r') != std::string::npos) {
            error = "FTP 根目录包含无法保存的字符";
            return false;
        }
    }
    auto validCredential = [](const std::string& text) {
        return isValidUtf8(text) && text.size() <= 256 &&
               text.find('\n') == std::string::npos &&
               text.find('\r') == std::string::npos &&
               text.find('\0') == std::string::npos;
    };
    if (!validCredential(settings.ftpUsername) ||
        !validCredential(settings.ftpPassword)) {
        error = "FTP 用户名或密码无效（必须是 UTF-8 且不超过 256 字节）";
        return false;
    }
    if (!settings.ftpPassword.empty() && settings.ftpUsername.empty()) {
        error = "设置 FTP 密码时必须同时设置用户名";
        return false;
    }
    std::ostringstream stream;
    stream << "# LanDrop settings\n";
    stream << "receive_dir=" << directory << "\n";
    stream << "allow_incoming=" << (settings.allowIncoming ? "1" : "0")
           << "\n";
    if (!ftpRootText.empty()) {
        stream << "ftp_root=" << ftpRootText << "\n";
    }
    stream << "ftp_port=" << settings.ftpPort << "\n";
    if (!settings.ftpUsername.empty()) {
        stream << "ftp_user=" << settings.ftpUsername << "\n";
    }
    if (!settings.ftpPassword.empty()) {
        stream << "ftp_password=" << settings.ftpPassword << "\n";
    }
    const std::string contents = stream.str();
    // settings.ini can contain the FTP password in plain text. Create the
    // replacement with owner-only permissions so another local account cannot
    // read it, including when replacing an older world-readable file.
    if (!writeFileAtomic(path, contents.data(), contents.size(), error, 0600)) {
        return false;
    }
    platform::restrictFileToCurrentUser(path);
    return true;
}

}  // namespace landrop
