#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "common.h"

namespace landrop {

class CoreState;
class Socket;

struct FtpServerOptions {
    // 0 asks the OS for an ephemeral port. The production UI uses
    // kDefaultFtpPort and the server walks forward when it is occupied.
    uint16_t port = kDefaultFtpPort;
    // Empty means "follow the current LanDrop receive directory".
    std::filesystem::path root;
    // Empty username means anonymous read/write access. When a username is
    // configured, both fields must match before any file command is allowed.
    std::string username;
    std::string password;
    // Control-connection idle timeout. The production default is five
    // minutes; tests shorten it to exercise the interaction between transfer
    // progress and the idle timer without waiting for minutes.
    int idleTimeoutMs = 5 * 60 * 1000;
    // Tests and filesystems without sendfile() support can force the
    // buffered read()/send() fallback.
    bool useSendfile = true;
    // Upper bound on entries collected for one directory listing. It keeps a
    // huge directory from consuming unbounded memory before the 16 MiB
    // listing-size check runs. Tests lower it.
    std::size_t maxListingEntries = 200000;
};

// A small, focused FTP server (RFC 959 plus the extensions Windows Explorer,
// FileZilla, curl and lftp expect).  It deliberately has no dependency on a
// third-party FTP library: the embeddable C/C++ servers available today are
// either Unix-only, unmaintained, GPL/commercial dual-licensed, or lack the
// 64-bit/UTF-8/Win7 support this project needs.
class FtpServer {
public:
    FtpServer(CoreState& state, FtpServerOptions options);
    ~FtpServer();

    FtpServer(const FtpServer&) = delete;
    FtpServer& operator=(const FtpServer&) = delete;

    // Non-fatal for AppController: the caller logs the error and keeps the
    // peer-to-peer service running.
    bool start(std::string& error);
    void stop();

    bool running() const { return running_.load(); }
    uint16_t port() const { return port_.load(); }
    // Non-fatal explanation when the configured port could not be used and
    // the server started on a nearby port instead.
    const std::string& startupNotice() const { return startupNotice_; }

private:
    class Session;

    bool resolveRoot(std::filesystem::path& root, std::string& error) const;
    void acceptLoop();
    void sessionFinished();

    CoreState& state_;
    FtpServerOptions options_;
    std::unique_ptr<Socket> listener_;
    std::thread acceptThread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<uint16_t> port_{0};
    std::string startupNotice_;
    std::atomic<int> activeSessions_{0};
    std::mutex sessionsMutex_;
    std::condition_variable sessionsCondition_;
};

}  // namespace landrop
