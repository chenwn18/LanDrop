#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace landrop {
namespace fs = std::filesystem;

namespace platform {

// Process-wide network initialization (Winsock on Windows).  Safe to call more
// than once from the application bootstrap.
bool initializeNetwork(std::string& error);
void shutdownNetwork();

// Directory containing the running executable, or empty when it cannot be
// determined.  LanDrop keeps settings.ini and landrop.log here when writable.
fs::path executableDirectory();
// Directory used for settings.ini and landrop.log.  Prefers the executable
// directory (portable layout), then falls back to the per-user config
// directory when the executable directory is read-only (e.g. installed under
// /usr/local/bin or Program Files).
fs::path configDirectory();
// Per-user configuration directory used as the fallback and for migrating
// settings written by older LanDrop versions.
fs::path userConfigDirectory();
fs::path defaultReceiveDirectory();
// True for Windows reparse points (including junctions) and symlinks. Used to
// prevent recursive folder loops and reparse-point escapes.
bool isReparsePoint(const fs::path& path);
// Error text safe for the UTF-8 UI/protocol on every platform. In particular,
// avoid std::error_code::message() on Windows, which is returned in the active
// ANSI code page.
std::string errorCodeMessage(const std::error_code& error);
std::string hostName();
std::vector<std::string> localIpv4Addresses();
std::vector<std::string> broadcastAddresses();

// Windows filesystems are case-insensitive for the whole Unicode range.
// Returns an uppercase UTF-8 form suitable only for comparison/hashing, never
// for display or file access. On POSIX the input is returned unchanged.
std::string caseFoldForComparison(const std::string& utf8);

bool openInFileManager(const fs::path& path, std::string& error);
void sleepMilliseconds(int milliseconds);
// Best-effort protection for a file that may contain credentials. POSIX uses
// owner-only permissions; Windows replaces the DACL with one ACE for the
// current user. Filesystems without ACL support are left unchanged.
void restrictFileToCurrentUser(const fs::path& path);

#ifdef _WIN32
std::string wideToUtf8(const std::wstring& value);
std::wstring utf8ToWide(const std::string& value);
std::string win32ErrorMessage(unsigned long code);
#endif

}  // namespace platform

class FileReader {
public:
    FileReader();
    ~FileReader();
    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;
    FileReader(FileReader&& other) noexcept;
    FileReader& operator=(FileReader&& other) noexcept;

    bool open(const fs::path& path, std::string& error);
    bool seek(uint64_t offset, std::string& error);
    bool read(void* buffer, std::size_t size, std::size_t& bytesRead,
              std::string& error);
    void close();
    bool isOpen() const { return handleIsValid(); }
    uint64_t size() const { return size_; }
    // Native descriptor/handle for zero-copy send paths (Linux sendfile).
    // The value is only valid while the reader is open.
    std::intptr_t nativeHandle() const { return handle_; }

private:
    bool handleIsValid() const;
    std::intptr_t handle_;
    uint64_t size_;
};

class FileWriter {
public:
    FileWriter();
    ~FileWriter();
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;
    FileWriter(FileWriter&& other) noexcept;
    FileWriter& operator=(FileWriter&& other) noexcept;

    // Opens (or creates) the file and positions it at `offset`, truncating any
    // bytes beyond that offset.  Resuming therefore starts from a known-good
    // prefix.
    // `permissions` is applied on POSIX; Windows inherits the destination
    // ACL. Settings use 0600 because the file may contain a plaintext
    // password.
    bool openAt(const fs::path& path, uint64_t offset, std::string& error,
                unsigned permissions = 0666);
    bool writeAll(const void* buffer, std::size_t size, std::string& error);
    bool sync(std::string& error);
    void close();
    bool isOpen() const { return handleIsValid(); }

private:
    bool handleIsValid() const;
    std::intptr_t handle_;
};

bool fileExists(const fs::path& path);
bool directoryExists(const fs::path& path);
bool ensureDirectories(const fs::path& path, std::string& error);
bool atomicReplaceFile(const fs::path& source, const fs::path& destination,
                       std::string& error);
// Best-effort durability for a newly created directory entry (POSIX). This
// is a no-op on Windows, where the file-system journal covers the name.
void syncParentDirectory(const fs::path& path);
bool removeFileIfExists(const fs::path& path, std::string& error);
bool writeFileAtomic(const fs::path& path, const void* data, std::size_t size,
                     std::string& error, unsigned permissions = 0666);

}  // namespace landrop
