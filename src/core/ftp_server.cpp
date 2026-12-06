#include "ftp_server.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <exception>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/sendfile.h>
#endif

#include "platform.h"
#include "socket.h"
#include "state.h"
#include "util.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace landrop {
namespace {

constexpr int kControlTimeoutMs = 1000;
constexpr int kDataTimeoutMs = 30 * 1000;
constexpr int kDataAcceptTimeoutMs = 30 * 1000;
constexpr std::size_t kIoBufferSize = 1024 * 1024;
constexpr std::size_t kMaxCommandLine = 8192;
constexpr std::size_t kMaxSessions = 16;
constexpr std::size_t kMaxListingBytes = 16 * 1024 * 1024;
constexpr int kMaxAuthFailures = 5;
// Enough to survive a crowded development machine without silently grabbing
// an unrelated high port.  2121 therefore scans 2121-2220.
constexpr int kPortScanAttempts = 100;
constexpr char kCacheDirectoryName[] = ".landrop-parts";

bool isPortPermissionError(int code) {
#ifdef _WIN32
    return code == WSAEACCES;
#else
    return code == EACCES || code == EPERM;
#endif
}

std::string privilegedPortHint(uint16_t port) {
    if (port >= 1024) {
        return {};
    }
#ifdef _WIN32
    return "；1024 以下的端口在 Windows 上可能被系统保留或需要管理员权限";
#else
    return "；Linux 下 1024 以下的端口需要 root 或 CAP_NET_BIND_SERVICE 权限"
           "（可执行 sudo setcap cap_net_bind_service=+ep <可执行文件>）";
#endif
}

std::string portRangeText(uint16_t first, uint16_t last) {
    if (last <= first) {
        return std::to_string(first);
    }
    return std::to_string(first) + "-" + std::to_string(last);
}

std::string toUpperAscii(std::string value) {
    for (char& c : value) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return value;
}

std::string commandName(const std::string& line) {
    const std::size_t space = line.find(' ');
    return toUpperAscii(line.substr(0, space));
}

std::string commandArgument(const std::string& line) {
    const std::size_t space = line.find(' ');
    return space == std::string::npos ? std::string() : line.substr(space + 1);
}

bool parseUint64Text(const std::string& text, uint64_t& value) {
    if (text.empty()) {
        return false;
    }
    uint64_t result = 0;
    for (char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (result > (UINT64_MAX - digit) / 10) {
            return false;
        }
        result = result * 10 + digit;
    }
    value = result;
    return true;
}

bool constantTimeEquals(const std::string& left, const std::string& right) {
    const std::size_t length = std::max(left.size(), right.size());
    unsigned int difference = left.size() != right.size() ? 1U : 0U;
    for (std::size_t i = 0; i < length; ++i) {
        const unsigned char a =
            i < left.size() ? static_cast<unsigned char>(left[i]) : 0;
        const unsigned char b =
            i < right.size() ? static_cast<unsigned char>(right[i]) : 0;
        difference |= static_cast<unsigned int>(a ^ b);
    }
    return difference == 0;
}

// Windows FTP clients that do not negotiate UTF-8 send paths in the active
// ANSI code page.  Convert those bytes before turning them into a fs::path.
std::string normalizePathArgument(const std::string& argument) {
#ifdef _WIN32
    if (!isValidUtf8(argument)) {
        const int length = MultiByteToWideChar(
            CP_ACP, 0, argument.data(), static_cast<int>(argument.size()),
            nullptr, 0);
        if (length > 0) {
            std::wstring wide(static_cast<std::size_t>(length), L'\0');
            MultiByteToWideChar(CP_ACP, 0, argument.data(),
                                static_cast<int>(argument.size()), wide.data(),
                                length);
            return platform::wideToUtf8(wide);
        }
    }
#endif
    return argument;
}

bool modificationTime(const fs::path& path, std::time_t& value) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.native().c_str(), GetFileExInfoStandard,
                              &data)) {
        return false;
    }
    ULARGE_INTEGER ticks{};
    ticks.LowPart = data.ftLastWriteTime.dwLowDateTime;
    ticks.HighPart = data.ftLastWriteTime.dwHighDateTime;
    constexpr uint64_t kUnixEpochTicks = 116444736000000000ULL;
    if (ticks.QuadPart < kUnixEpochTicks) {
        value = 0;
    } else {
        value = static_cast<std::time_t>(
            (ticks.QuadPart - kUnixEpochTicks) / 10000000ULL);
    }
    return true;
#else
    struct stat info {};
    if (stat(path.c_str(), &info) != 0) {
        return false;
    }
    value = info.st_mtime;
    return true;
#endif
}

std::string formatUtcTimestamp(std::time_t value) {
    std::tm broken{};
#ifdef _WIN32
    if (gmtime_s(&broken, &value) != 0) {
        return "19700101000000";
    }
#else
    if (gmtime_r(&value, &broken) == nullptr) {
        return "19700101000000";
    }
#endif
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%04d%02d%02d%02d%02d%02d",
                  broken.tm_year + 1900, broken.tm_mon + 1, broken.tm_mday,
                  broken.tm_hour, broken.tm_min, broken.tm_sec);
    return buffer;
}

std::string formatListTimestamp(std::time_t value) {
    std::tm broken{};
#ifdef _WIN32
    if (localtime_s(&broken, &value) != 0) {
        return "Jan  1 00:00";
    }
#else
    if (localtime_r(&value, &broken) == nullptr) {
        return "Jan  1 00:00";
    }
#endif
    static const char* const kMonths[] = {"Jan", "Feb", "Mar", "Apr",
                                          "May", "Jun", "Jul", "Aug",
                                          "Sep", "Oct", "Nov", "Dec"};
    const int month = broken.tm_mon >= 0 && broken.tm_mon < 12
                          ? broken.tm_mon
                          : 0;
    const std::time_t now = std::time(nullptr);
    constexpr double kSixMonths = 180.0 * 24.0 * 60.0 * 60.0;
    char buffer[32]{};
    if (value > now + 3600 ||
        std::difftime(now, value) > kSixMonths) {
        std::snprintf(buffer, sizeof(buffer), "%s %2d  %04d", kMonths[month],
                      broken.tm_mday, broken.tm_year + 1900);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%s %2d %02d:%02d",
                      kMonths[month], broken.tm_mday, broken.tm_hour,
                      broken.tm_min);
    }
    return buffer;
}

bool isWithinRoot(const fs::path& root, const fs::path& target) {
    auto rootPart = root.begin();
    auto targetPart = target.begin();
    for (; rootPart != root.end(); ++rootPart, ++targetPart) {
        if (targetPart == target.end()) {
            return false;
        }
        const std::string a = caseFoldForPathComparison(pathToUtf8(*rootPart));
        const std::string b =
            caseFoldForPathComparison(pathToUtf8(*targetPart));
        if (a != b) {
            return false;
        }
    }
    return true;
}

// The resume cache must stay inaccessible through every alias a filesystem
// may accept. Case-insensitive POSIX mounts (userspace FUSE, some SMB/NTFS
// mounts) resolve ".LANDROP-PARTS" to ".landrop-parts", and dot-stripping
// mounts may accept a trailing dot or space. Reserve those spellings on every
// platform; only the exact cache name is ever used internally.
bool reservedCacheComponent(const std::string& component) {
    std::string folded = toLowerAscii(component);
    while (!folded.empty() &&
           (folded.back() == '.' || folded.back() == ' ')) {
        folded.pop_back();
    }
    return folded == kCacheDirectoryName;
}

// True when `target` (already known to be within `root`) names the cache
// directory itself or anything below it.
bool isCachePath(const fs::path& root, const fs::path& target) {
    auto rootPart = root.begin();
    auto targetPart = target.begin();
    for (; rootPart != root.end(); ++rootPart, ++targetPart) {
        if (targetPart == target.end()) {
            return false;
        }
    }
    if (targetPart == target.end()) {
        return false;
    }
    return reservedCacheComponent(pathToUtf8(*targetPart));
}

std::string quotedFtpPath(std::string path) {
    std::string escaped;
    escaped.reserve(path.size() + 8);
    for (char c : path) {
        if (c == '"') {
            escaped += '"';
        }
        escaped += c;
    }
    return escaped;
}

}  // namespace

class FtpServer::Session {
public:
    Session(FtpServer& server, std::unique_ptr<Socket> control)
        : server_(server),
          control_(std::move(control)),
          remote_(control_->remoteAddress()),
          local_(control_->localAddress()) {
        ioBuffer_.resize(kIoBufferSize);
        lastActivity_ = std::chrono::steady_clock::now();
    }

    void run() {
#ifndef _WIN32
        // sendfile(2) has no MSG_NOSIGNAL equivalent. A client that closes
        // the data connection while a download is in flight can make
        // sendfile() raise SIGPIPE, whose default action terminates the
        // entire application. Session threads are dedicated to one client,
        // so block SIGPIPE for the lifetime of this thread; a pending signal
        // is discarded when the thread exits.
        sigset_t blockedSignals;
        sigemptyset(&blockedSignals);
        sigaddset(&blockedSignals, SIGPIPE);
        if (pthread_sigmask(SIG_BLOCK, &blockedSignals, nullptr) != 0) {
            server_.state_.log(
                LogLevel::Warning,
                "FTP 会话线程无法屏蔽 SIGPIPE，客户端异常断开可能导致进程退出");
        }
#endif
        server_.state_.log(LogLevel::Info,
                           "FTP 客户端已连接: " + displayPeer());
        reply(220, "LanDrop FTP server ready.");
        std::string line;
        while (!server_.stop_.load() && !quit_) {
            if (!pending_.empty()) {
                line = std::move(pending_.front());
                pending_.pop_front();
            } else {
                const LineStatus status = readLine(kControlTimeoutMs, line);
                if (status == LineStatus::Timeout) {
                    if (idleMilliseconds() > server_.options_.idleTimeoutMs) {
                        reply(421, "Idle timeout; closing control connection.");
                        break;
                    }
                    continue;
                }
                if (status == LineStatus::Closed ||
                    status == LineStatus::Aborted) {
                    break;
                }
                if (status == LineStatus::TooLong) {
                    reply(500, "Command line too long.");
                    continue;
                }
                if (status == LineStatus::Error) {
                    break;
                }
            }
            lastActivity_ = std::chrono::steady_clock::now();
            if (line.empty()) {
                reply(500, "Empty command.");
                continue;
            }
            handleCommand(line);
        }
        passive_.reset();
        control_->close();
        server_.state_.log(LogLevel::Info,
                           "FTP 客户端已断开: " + displayPeer());
    }

private:
    enum class LineStatus { Line, Timeout, Closed, TooLong, Aborted, Error };

    struct ResolvedPath {
        fs::path local;
        std::string virtualPath;
    };

    struct ListingEntry {
        std::string name;
        bool directory = false;
        uint64_t size = 0;
        std::time_t modified = 0;
    };

    std::string displayPeer() const {
        return remote_.empty() ? std::string("unknown") : remote_;
    }

    bool anonymousSession() const {
        return server_.options_.username.empty();
    }

    // Anonymous read access is always available.  Write operations follow
    // the same "allow other devices to send files" switch as LanDrop's
    // peer-to-peer receiver, so disabling incoming transfers also prevents
    // an unauthenticated FTP client from modifying the share.  Explicitly
    // configured credentials remain a full-access opt-in.
    bool writeAllowed() const {
        return !anonymousSession() || server_.state_.allowIncoming();
    }

    int idleMilliseconds() const {
        const auto elapsed = std::chrono::steady_clock::now() - lastActivity_;
        return static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed)
                .count());
    }

    bool replyRaw(const std::string& text) {
        if (!control_->sendAll(text.data(), text.size(), 10000,
                               &server_.stop_, replyError_)) {
            if (!server_.stop_.load()) {
                server_.state_.log(LogLevel::Warning,
                                   "FTP 回复失败: " + replyError_);
            }
            quit_ = true;
            return false;
        }
        return true;
    }

    bool reply(int code, const std::string& text) {
        char prefix[8]{};
        std::snprintf(prefix, sizeof(prefix), "%d ", code);
        // Never let a filename or an OS error message inject a second
        // protocol line into the control channel.
        std::string safe = text;
        for (char& c : safe) {
            if (c == '\r' || c == '\n') {
                c = ' ';
            }
        }
        return replyRaw(std::string(prefix) + safe + "\r\n");
    }

    LineStatus readLine(int timeoutMs, std::string& line) {
        for (;;) {
            const std::size_t newline = lineBuffer_.find('\n');
            if (newline != std::string::npos) {
                line = lineBuffer_.substr(0, newline);
                lineBuffer_.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                if (line.size() > kMaxCommandLine) {
                    return LineStatus::TooLong;
                }
                return LineStatus::Line;
            }
            if (lineBuffer_.size() > kMaxCommandLine) {
                lineBuffer_.clear();
                return LineStatus::TooLong;
            }
            char chunk[4096];
            std::size_t received = 0;
            const Socket::RecvStatus status = control_->recvSome(
                chunk, sizeof(chunk), received, timeoutMs, &server_.stop_,
                readError_);
            if (status == Socket::RecvStatus::Data) {
                lineBuffer_.append(chunk, received);
                continue;
            }
            if (status == Socket::RecvStatus::Timeout) {
                return LineStatus::Timeout;
            }
            if (status == Socket::RecvStatus::Closed) {
                return LineStatus::Closed;
            }
            if (status == Socket::RecvStatus::Aborted) {
                return LineStatus::Aborted;
            }
            server_.state_.log(LogLevel::Warning,
                               "FTP 控制连接读取失败: " + readError_);
            return LineStatus::Error;
        }
    }

    void handleCommand(const std::string& line) {
        const std::string command = commandName(line);
        const std::string argument = commandArgument(line);

        // Commands allowed before authentication.
        if (command == "USER") {
            handleUser(argument);
            return;
        }
        if (command == "PASS") {
            handlePass(argument);
            return;
        }
        if (command == "QUIT") {
            reply(221, "Goodbye.");
            quit_ = true;
            return;
        }
        if (command == "FEAT") {
            handleFeat();
            return;
        }
        if (command == "SYST") {
            reply(215, "UNIX Type: L8");
            return;
        }
        if (command == "OPTS") {
            handleOpts(argument);
            return;
        }
        if (command == "NOOP") {
            reply(200, "NOOP ok.");
            return;
        }
        if (command == "HELP") {
            reply(214, "LanDrop FTP server. Commands: USER PASS PWD CWD CDUP "
                       "TYPE PASV EPSV PORT EPRT LIST NLST MLSD MLST RETR STOR "
                       "APPE SIZE MDTM REST DELE MKD RMD RNFR RNTO QUIT.");
            return;
        }
        if (command == "AUTH") {
            reply(502, "AUTH is not supported; use plain FTP on a trusted "
                       "LAN.");
            return;
        }
        if (command == "PBSZ" || command == "PROT") {
            reply(503, "Not using TLS.");
            return;
        }
        if (command == "CLNT") {
            reply(200, "CLNT ok.");
            return;
        }
        if (command == "ACCT" || command == "ALLO") {
            reply(202, "Command not needed.");
            return;
        }
        if (command == "SMNT" || command == "REIN" || command == "SITE") {
            reply(502, "Command not implemented.");
            return;
        }

        if (!loggedIn_) {
            reply(530, "Please log in first.");
            return;
        }

        const bool modifiesFiles =
            command == "STOR" || command == "APPE" || command == "DELE" ||
            command == "MKD" || command == "XMKD" || command == "RMD" ||
            command == "XRMD" || command == "RNFR" || command == "RNTO";
        if (modifiesFiles && !writeAllowed()) {
            reply(550, "Anonymous write access is disabled while receiving "
                       "is off.");
            return;
        }

        if (command == "PWD" || command == "XPWD") {
            reply(257, "\"" + quotedFtpPath(cwd_) +
                           "\" is the current directory.");
        } else if (command == "CWD" || command == "XCWD") {
            handleCwd(argument);
        } else if (command == "CDUP" || command == "XCUP") {
            handleCwd("..");
        } else if (command == "TYPE") {
            handleType(argument);
        } else if (command == "MODE") {
            if (toUpperAscii(trim(argument)) == "S") {
                reply(200, "Stream mode.");
            } else {
                reply(504, "Only stream mode is supported.");
            }
        } else if (command == "STRU") {
            if (toUpperAscii(trim(argument)) == "F") {
                reply(200, "File structure.");
            } else {
                reply(504, "Only file structure is supported.");
            }
        } else if (command == "PASV") {
            handlePasv(false);
        } else if (command == "EPSV") {
            if (toUpperAscii(trim(argument)) == "ALL") {
                // RFC 2428: EPSV ALL is a client promise, not a request for
                // a passive port, so it must not open a listener.
                reply(200, "EPSV ALL ok.");
            } else {
                handlePasv(true);
            }
        } else if (command == "PORT") {
            handlePort(argument);
        } else if (command == "EPRT") {
            handleEprt(argument);
        } else if (command == "LIST") {
            handleListing(argument, ListingMode::List);
        } else if (command == "NLST") {
            handleListing(argument, ListingMode::Names);
        } else if (command == "MLSD") {
            handleListing(argument, ListingMode::Machine);
        } else if (command == "MLST") {
            handleMlst(argument);
        } else if (command == "RETR") {
            handleRetr(argument);
        } else if (command == "STOR") {
            handleStor(argument, false);
        } else if (command == "APPE") {
            handleStor(argument, true);
        } else if (command == "SIZE") {
            handleSize(argument);
        } else if (command == "MDTM") {
            handleMdtm(argument);
        } else if (command == "REST") {
            handleRest(argument);
        } else if (command == "DELE") {
            handleDele(argument);
        } else if (command == "MKD" || command == "XMKD") {
            handleMkd(argument);
        } else if (command == "RMD" || command == "XRMD") {
            handleRmd(argument);
        } else if (command == "RNFR") {
            handleRnfr(argument);
        } else if (command == "RNTO") {
            handleRnto(argument);
        } else if (command == "ABOR") {
            reply(226, "No transfer in progress.");
        } else if (command == "STAT") {
            reply(211, "LanDrop FTP server is ready.");
        } else {
            reply(502, "Command not implemented.");
        }
    }

    void handleUser(const std::string& argument) {
        const std::string user = trim(normalizePathArgument(argument));
        if (user.empty()) {
            reply(501, "USER requires a name.");
            return;
        }
        user_ = user;
        userSeen_ = true;
        loggedIn_ = false;
        reply(331, "Password required.");
    }

    void handlePass(const std::string& argument) {
        if (!userSeen_) {
            reply(503, "Send USER first.");
            return;
        }
        bool accepted = false;
        if (server_.options_.username.empty()) {
            // Anonymous mode: any password is accepted, matching the
            // convention used by browsers and Windows Explorer.
            accepted = true;
        } else {
            const bool userMatches =
                constantTimeEquals(user_, server_.options_.username);
            const bool passwordMatches = constantTimeEquals(
                normalizePathArgument(argument), server_.options_.password);
            accepted = userMatches && passwordMatches;
        }
        if (!accepted) {
            ++authFailures_;
            server_.state_.log(LogLevel::Warning,
                               "FTP 登录失败: " + displayPeer() + " 用户 " +
                                   user_);
            if (!server_.stop_.load()) {
                platform::sleepMilliseconds(500);
            }
            if (authFailures_ >= kMaxAuthFailures) {
                reply(421, "Too many failed login attempts.");
                quit_ = true;
                return;
            }
            reply(530, "Login incorrect.");
            return;
        }
        authFailures_ = 0;
        loggedIn_ = true;
        cwd_ = "/";
        reply(230, "Login successful.");
    }

    void handleFeat() {
        replyRaw("211-Features:\r\n"
                 " UTF8\r\n"
                 " SIZE\r\n"
                 " MDTM\r\n"
                 " REST STREAM\r\n"
                 " TVFS\r\n"
                 " EPSV\r\n"
                 " PASV\r\n"
                 " MLST type*;size*;modify*;\r\n"
                 "211 End\r\n");
    }

    void handleOpts(const std::string& argument) {
        const std::string value = toUpperAscii(trim(argument));
        if (value == "UTF8 ON" || value == "UTF8") {
            reply(200, "UTF8 mode enabled.");
            return;
        }
        if (value.rfind("MLST", 0) == 0) {
            reply(200, "MLST options accepted.");
            return;
        }
        reply(501, "Unsupported OPTS parameter.");
    }

    void handleType(const std::string& argument) {
        const std::string value = toUpperAscii(trim(argument));
        // TYPE A is accepted for compatibility, but every transfer preserves
        // bytes exactly (binary).  This avoids newline corruption when a
        // client uses the wrong mode for a file.
        if (value == "I" || value == "L" || value == "L 8" ||
            value == "A" || value == "A N") {
            reply(200, "Type set.");
        } else {
            reply(504, "Unsupported TYPE.");
        }
    }

    bool resolvePath(const std::string& input, bool allowMissing,
                     bool allowRoot, bool allowParentAtRoot,
                     ResolvedPath& resolved, std::string& error) {
        fs::path root;
        if (!server_.resolveRoot(root, error)) {
            return false;
        }
        const std::string argument = normalizePathArgument(input);
        std::string combined;
        if (argument.empty()) {
            combined = cwd_;
        } else if (argument.front() == '/') {
            combined = argument;
        } else if (cwd_ == "/") {
            combined = "/" + argument;
        } else {
            combined = cwd_ + "/" + argument;
        }

        std::vector<std::string> parts;
        std::size_t start = 0;
        while (start <= combined.size()) {
            const std::size_t slash = combined.find('/', start);
            const std::size_t end =
                slash == std::string::npos ? combined.size() : slash;
            const std::string component = combined.substr(start, end - start);
            if (!component.empty() && component != ".") {
                if (component == "..") {
                    if (parts.empty()) {
                        if (!allowParentAtRoot) {
                            error = "path escapes the FTP root";
                            return false;
                        }
                    } else {
                        parts.pop_back();
                    }
                } else {
                    std::string componentError;
                    if (!validateComponent(component, componentError)) {
                        error = componentError;
                        return false;
                    }
                    parts.push_back(component);
                }
            }
            if (slash == std::string::npos) {
                break;
            }
            start = slash + 1;
        }

        std::string virtualPath = "/";
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if (i != 0) {
                virtualPath += '/';
            }
            virtualPath += parts[i];
        }
        if (virtualPath == "/" && !allowRoot) {
            error = "the FTP root itself is not a valid target";
            return false;
        }

        fs::path local = root;
        for (const std::string& part : parts) {
            local /= pathFromUtf8(part);
        }

#ifdef _WIN32
        // libstdc++'s weakly_canonical does not necessarily resolve every
        // junction.  Reject reparse points explicitly so a junction inside the
        // FTP root cannot redirect a write outside it.
        fs::path walk = root;
        for (const std::string& part : parts) {
            walk /= pathFromUtf8(part);
            std::error_code reparseError;
            const fs::file_status status = fs::symlink_status(walk, reparseError);
            if (!reparseError && fs::exists(status) &&
                platform::isReparsePoint(walk)) {
                error = "path contains a Windows reparse point";
                return false;
            }
        }
#endif

        std::error_code ec;
        const fs::path canonical = fs::weakly_canonical(local, ec);
        if (ec) {
            error = "cannot resolve path: " + platform::errorCodeMessage(ec);
            return false;
        }
        if (!isWithinRoot(root, canonical)) {
            error = "path escapes the FTP root";
            return false;
        }
        // The component check above rejects the literal name, but case
        // aliases (Windows, case-insensitive POSIX mounts) and 8.3 short
        // names only become visible after canonicalization. Reject anything
        // that resolves into the cache.
        if (isCachePath(root, canonical)) {
            error = "the LanDrop cache directory is not accessible over FTP";
            return false;
        }
        if (!allowMissing) {
            const fs::file_status status = fs::symlink_status(canonical, ec);
            if (ec || !fs::exists(status)) {
                error = "path does not exist";
                return false;
            }
        }

        resolved.local = local;
        resolved.virtualPath = virtualPath;
        return true;
    }

    bool validateComponent(const std::string& component,
                           std::string& error) const {
        if (component.empty() || component.size() > 255) {
            error = "invalid path component";
            return false;
        }
        // Fold on case-insensitive filesystems: on Windows, .LANDROP-PARTS
        // and 8.3 aliases name the same directory as .landrop-parts. The
        // same reservation is applied on POSIX so a case-insensitive mount
        // cannot expose the cache.
        if (reservedCacheComponent(component)) {
            error = "the LanDrop cache directory is not accessible over FTP";
            return false;
        }
        if (!isValidUtf8(component)) {
            error = "path is not valid UTF-8";
            return false;
        }
        for (unsigned char c : component) {
            if (c < 0x20 || c == 0x7f || c == '\\') {
                error = "path contains an invalid character";
                return false;
            }
        }
#ifdef _WIN32
        if (!isSafeWindowsComponent(component)) {
            error = "path contains a name Windows cannot address";
            return false;
        }
#endif
        return true;
    }

    void handleCwd(const std::string& argument) {
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, false, true, true, target, error)) {
            server_.state_.log(LogLevel::Warning,
                               "FTP CWD 拒绝: " + error);
            reply(550, "Directory not found.");
            return;
        }
        std::error_code ec;
        if (!fs::is_directory(target.local, ec)) {
            reply(550, "Not a directory.");
            return;
        }
        cwd_ = target.virtualPath;
        reply(250, "Directory changed.");
    }

    void handlePasv(bool extended) {
        passive_.reset();
        uint16_t boundPort = 0;
        std::string error;
        passive_ = Socket::createListener(0, boundPort, error);
        if (!passive_) {
            server_.state_.log(LogLevel::Warning,
                               "FTP 被动端口创建失败: " + error);
            reply(425, "Cannot open a passive data port.");
            return;
        }
        activeMode_ = false;
        if (extended) {
            reply(229, "Entering Extended Passive Mode (|||" +
                           std::to_string(boundPort) + "|).");
            return;
        }
        std::string address = local_;
        if (address.empty()) {
            address = "127.0.0.1";
        }
        for (char& c : address) {
            if (c == '.') {
                c = ',';
            }
        }
        const uint16_t high = static_cast<uint16_t>(boundPort / 256);
        const uint16_t low = static_cast<uint16_t>(boundPort % 256);
        reply(227, "Entering Passive Mode (" + address + "," +
                       std::to_string(high) + "," + std::to_string(low) +
                       ").");
    }

    bool parsePortAddress(const std::string& argument, std::string& host,
                          uint16_t& port) {
        std::vector<int> values;
        std::size_t start = 0;
        while (start <= argument.size()) {
            const std::size_t comma = argument.find(',', start);
            const std::string piece =
                argument.substr(start, comma == std::string::npos
                                           ? std::string::npos
                                           : comma - start);
            int value = 0;
            if (piece.empty()) {
                return false;
            }
            for (char c : piece) {
                if (c < '0' || c > '9') {
                    return false;
                }
                value = value * 10 + (c - '0');
                if (value > 255) {
                    return false;
                }
            }
            values.push_back(value);
            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
        if (values.size() != 6) {
            return false;
        }
        host = std::to_string(values[0]) + "." + std::to_string(values[1]) +
               "." + std::to_string(values[2]) + "." +
               std::to_string(values[3]);
        const int portValue = values[4] * 256 + values[5];
        if (portValue <= 0 || portValue > 65535) {
            return false;
        }
        port = static_cast<uint16_t>(portValue);
        return true;
    }

    void handlePort(const std::string& argument) {
        std::string host;
        uint16_t port = 0;
        if (!parsePortAddress(argument, host, port)) {
            reply(501, "Invalid PORT syntax.");
            return;
        }
        if (!remote_.empty() && host != remote_) {
            reply(501, "PORT address must match the control connection.");
            return;
        }
        activeHost_ = host;
        activePort_ = port;
        activeMode_ = true;
        passive_.reset();
        reply(200, "PORT command successful.");
    }

    void handleEprt(const std::string& argument) {
        if (argument.size() < 5 || argument.front() != '|') {
            reply(501, "Invalid EPRT syntax.");
            return;
        }
        const std::size_t first = argument.find('|', 1);
        if (first == std::string::npos) {
            reply(501, "Invalid EPRT syntax.");
            return;
        }
        const std::string family = argument.substr(1, first - 1);
        const std::size_t second = argument.find('|', first + 1);
        if (second == std::string::npos) {
            reply(501, "Invalid EPRT syntax.");
            return;
        }
        const std::string host = argument.substr(first + 1, second - first - 1);
        const std::size_t third = argument.find('|', second + 1);
        if (third == std::string::npos || third == second + 1) {
            reply(501, "Invalid EPRT syntax.");
            return;
        }
        const std::string portText =
            argument.substr(second + 1, third - second - 1);
        uint64_t portValue = 0;
        if (family != "1" || !parseUint64Text(portText, portValue) ||
            portValue == 0 || portValue > 65535) {
            reply(522, "Only IPv4 is supported.");
            return;
        }
        if (!remote_.empty() && host != remote_) {
            reply(501, "EPRT address must match the control connection.");
            return;
        }
        activeHost_ = host;
        activePort_ = static_cast<uint16_t>(portValue);
        activeMode_ = true;
        passive_.reset();
        reply(200, "EPRT command successful.");
    }

    // RFC 959 expects the preliminary 150 reply before the server opens the
    // data connection. Some clients wait for 150 before connecting to a
    // passive port, so the transfer handlers check this first and only then
    // call openDataConnection().
    bool dataModeSelected() const { return passive_ != nullptr || activeMode_; }

    std::unique_ptr<Socket> openDataConnection(std::string& error) {
        if (passive_) {
            bool timedOut = false;
            bool aborted = false;
            std::unique_ptr<Socket> data = passive_->acceptConnection(
                kDataAcceptTimeoutMs, &server_.stop_, timedOut, aborted, error);
            passive_.reset();
            if (!data) {
                if (timedOut) {
                    error = "data connection timed out";
                } else if (aborted) {
                    error = "server stopping";
                }
                return nullptr;
            }
            // The passive listener is reachable by anyone on the LAN.  Only
            // accept the host that owns the control connection.
            if (!remote_.empty() && !data->remoteAddress().empty() &&
                data->remoteAddress() != remote_) {
                data->close();
                error = "data connection came from an unexpected host";
                return nullptr;
            }
            return data;
        }
        if (activeMode_) {
            activeMode_ = false;
            auto data = std::make_unique<Socket>();
            if (!data->connectTo(activeHost_, activePort_, kDataAcceptTimeoutMs,
                                 &server_.stop_, error)) {
                return nullptr;
            }
            return data;
        }
        error = "use PASV or PORT first";
        return nullptr;
    }

    // Returns true when a client ABOR/QUIT or a control-channel failure was
    // noticed.  Other commands received during a transfer are queued.
    bool pollControlDuringTransfer() {
        for (;;) {
            std::string line;
            const LineStatus status = readLine(0, line);
            if (status == LineStatus::Timeout) {
                return false;
            }
            if (status == LineStatus::Closed ||
                status == LineStatus::Aborted ||
                status == LineStatus::Error) {
                clientAborted_ = true;
                return true;
            }
            if (status == LineStatus::TooLong) {
                continue;
            }
            const std::string command = commandName(line);
            if (command == "ABOR") {
                clientAborted_ = true;
                return true;
            }
            if (command == "QUIT") {
                clientAborted_ = true;
                quit_ = true;
                return true;
            }
            if (pending_.size() < 32) {
                pending_.push_back(line);
            }
        }
    }

    // Waits for the data socket to become writable while continuing to
    // service the control connection. sendfile()/send() can otherwise block
    // for the full data timeout when the client stops reading, delaying ABOR
    // (and a dropped control connection) by up to 30 seconds.
    bool waitForDataWritable(Socket& data, std::string& error) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kDataTimeoutMs);
        for (;;) {
            if (server_.stop_.load()) {
                error = "server stopping";
                return false;
            }
            if (pollControlDuringTransfer()) {
                error = "transfer aborted";
                return false;
            }
            bool aborted = false;
            std::string waitError;
            if (data.waitWritable(250, &server_.stop_, aborted, waitError)) {
                return true;
            }
            if (aborted) {
                error = waitError.empty() ? "operation cancelled" : waitError;
                return false;
            }
            if (!waitError.empty() && waitError != "网络操作超时") {
                error = waitError;
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                error = "data connection stalled";
                return false;
            }
        }
    }

    bool streamDownload(FileReader& reader, Socket& data, uint64_t offset,
                        uint64_t length, std::string& error) {
        if (!reader.seek(offset, error)) {
            return false;
        }
        uint64_t remaining = length;
#if defined(__linux__)
        // Linux: try sendfile() first.  It moves file pages straight to the
        // socket without a user-space copy and is materially faster than
        // read()+send() on loopback and fast LAN links.
        off_t fileOffset = static_cast<off_t>(offset);
        bool fallback = !server_.options_.useSendfile;
        while (!fallback && remaining > 0) {
            if (server_.stop_.load()) {
                error = "server stopping";
                return false;
            }
            if (pollControlDuringTransfer()) {
                error = "transfer aborted";
                return false;
            }
            const std::size_t chunk = static_cast<std::size_t>(
                std::min<uint64_t>(remaining, kIoBufferSize));
            const ssize_t sent =
                ::sendfile(data.native(), static_cast<int>(reader.nativeHandle()),
                           &fileOffset, chunk);
            if (sent > 0) {
                remaining -= static_cast<uint64_t>(sent);
                lastActivity_ = std::chrono::steady_clock::now();
                continue;
            }
            if (sent == 0) {
                error = "source file ended before the advertised size";
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!waitForDataWritable(data, error)) {
                    return false;
                }
                continue;
            }
            const int sendfileError = errno;
            if (sendfileError == ENOSYS || sendfileError == EINVAL ||
                sendfileError == EXDEV
#ifdef EOPNOTSUPP
                || sendfileError == EOPNOTSUPP
#endif
            ) {
                fallback = true;
                break;
            }
            error = "sendfile failed: " +
                    std::string(std::strerror(sendfileError));
            return false;
        }
        if (!fallback) {
            return true;
        }
        // sendfile() may have already delivered part of the file.  Continue
        // from exactly where it stopped.
        if (!reader.seek(offset + (length - remaining), error)) {
            return false;
        }
#endif

        auto lastProgress = std::chrono::steady_clock::now();
        while (remaining > 0) {
            if (server_.stop_.load()) {
                error = "server stopping";
                return false;
            }
            if (pollControlDuringTransfer()) {
                error = "transfer aborted";
                return false;
            }
            const std::size_t request = static_cast<std::size_t>(
                std::min<uint64_t>(remaining, ioBuffer_.size()));
            std::size_t obtained = 0;
            if (!reader.read(ioBuffer_.data(), request, obtained, error)) {
                return false;
            }
            if (obtained == 0) {
                error = "source file ended before the advertised size";
                return false;
            }
            std::size_t sent = 0;
            while (sent < obtained) {
                if (server_.stop_.load()) {
                    error = "server stopping";
                    return false;
                }
                if (pollControlDuringTransfer()) {
                    error = "transfer aborted";
                    return false;
                }
                std::size_t chunk = 0;
                const Socket::SendStatus status = data.sendSome(
                    ioBuffer_.data() + sent, obtained - sent, chunk, 250,
                    &server_.stop_, error);
                if (status == Socket::SendStatus::Data) {
                    sent += chunk;
                    lastProgress = std::chrono::steady_clock::now();
                    lastActivity_ = lastProgress;
                    continue;
                }
                if (status == Socket::SendStatus::Timeout) {
                    if (std::chrono::steady_clock::now() - lastProgress >
                        std::chrono::milliseconds(kDataTimeoutMs)) {
                        error = "data connection stalled";
                        return false;
                    }
                    continue;
                }
                if (status == Socket::SendStatus::Aborted &&
                    error.empty()) {
                    error = "server stopping";
                }
                return false;
            }
            remaining -= obtained;
        }
        return true;
    }

    bool receiveUpload(const ResolvedPath& target, uint64_t offset,
                       bool append, std::string& error) {
        std::error_code ec;
        if (fs::is_directory(target.local, ec)) {
            error = "target is a directory";
            reply(550, "Target is a directory.");
            return false;
        }
        uint64_t existingSize = 0;
        const bool exists = fs::exists(target.local, ec);
        if (ec) {
            error = "cannot inspect target: " + platform::errorCodeMessage(ec);
            reply(550, "Cannot create the file.");
            return false;
        }
        if (exists) {
            if (!fs::is_regular_file(target.local, ec)) {
                error = "target is not a regular file";
                reply(550, "Target is not a regular file.");
                return false;
            }
            existingSize = static_cast<uint64_t>(fs::file_size(target.local, ec));
            if (ec) {
                error = "cannot read target size: " +
                        platform::errorCodeMessage(ec);
                reply(550, "Cannot read target size.");
                return false;
            }
        }
        const uint64_t start = append ? existingSize : offset;
        if (start > existingSize) {
            error = "restart offset is beyond the existing file";
            reply(554, "Restart offset is beyond the existing file.");
            return false;
        }

        if (!dataModeSelected()) {
            reply(425, "Use PASV or PORT first.");
            return false;
        }
        if (!reply(150, "Opening BINARY mode data connection.")) {
            return false;
        }
        std::unique_ptr<Socket> data = openDataConnection(error);
        if (!data) {
            reply(425, "Cannot open data connection.");
            return false;
        }
        FileWriter writer;
        if (!writer.openAt(target.local, start, error)) {
            data.reset();
            reply(550, "Cannot create the file.");
            return false;
        }

        const auto started = std::chrono::steady_clock::now();
        auto lastProgress = started;
        uint64_t receivedTotal = 0;
        bool failed = false;
        for (;;) {
            if (server_.stop_.load()) {
                error = "server stopping";
                failed = true;
                break;
            }
            if (pollControlDuringTransfer()) {
                error = "transfer aborted";
                failed = true;
                break;
            }
            std::size_t received = 0;
            const Socket::RecvStatus status = data->recvSome(
                ioBuffer_.data(), ioBuffer_.size(), received, kControlTimeoutMs,
                &server_.stop_, error);
            if (status == Socket::RecvStatus::Data) {
                if (!writer.writeAll(ioBuffer_.data(), received, error)) {
                    failed = true;
                    break;
                }
                receivedTotal += received;
                lastProgress = std::chrono::steady_clock::now();
                lastActivity_ = lastProgress;
                continue;
            }
            if (status == Socket::RecvStatus::Closed) {
                break;
            }
            if (status == Socket::RecvStatus::Timeout) {
                const auto stalled = std::chrono::steady_clock::now() -
                                     lastProgress;
                if (stalled >
                    std::chrono::milliseconds(kDataAcceptTimeoutMs)) {
                    error = "data connection stalled";
                    failed = true;
                    break;
                }
                continue;
            }
            if (status == Socket::RecvStatus::Aborted) {
                error = "server stopping";
                failed = true;
                break;
            }
            failed = true;
            break;
        }
        data.reset();

        if (!failed) {
            if (!writer.sync(error)) {
                failed = true;
            }
        }
        writer.close();
        if (!failed && !exists) {
            // fsync(file) does not guarantee a newly created directory entry
            // on POSIX; flush the parent so 226 also covers the name.
            syncParentDirectory(target.local);
        }

        if (failed) {
            if (clientAborted_) {
                reply(426, "Transfer aborted.");
                if (!quit_) {
                    reply(226, "ABOR command successful.");
                }
            } else {
                reply(426, "Transfer failed: " + error);
            }
            return false;
        }

        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          started)
                .count();
        const double rate = seconds > 0.0 ? receivedTotal / seconds : 0.0;
        server_.state_.log(
            LogLevel::Info,
            "FTP 上传完成: " + target.virtualPath + "（" +
                formatBytes(receivedTotal) + "，" + formatRate(rate) + "）");
        reply(226, "Transfer complete.");
        return true;
    }

    void handleRetr(const std::string& argument) {
        clientAborted_ = false;
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, false, false, false, target, error)) {
            server_.state_.log(LogLevel::Warning, "FTP RETR 拒绝: " + error);
            reply(550, "File not found.");
            return;
        }
        std::error_code ec;
        if (!fs::is_regular_file(target.local, ec)) {
            reply(550, "Not a regular file.");
            return;
        }
        FileReader reader;
        if (!reader.open(target.local, error)) {
            server_.state_.log(LogLevel::Warning, "FTP RETR 打开失败: " + error);
            reply(550, "Cannot open file.");
            return;
        }
        const uint64_t size = reader.size();
        const uint64_t offset = hasRestart_ ? restartOffset_ : 0;
        hasRestart_ = false;
        restartOffset_ = 0;
        if (offset > size) {
            reply(554, "Restart offset is beyond the file size.");
            return;
        }
        if (!dataModeSelected()) {
            reply(425, "Use PASV or PORT first.");
            return;
        }
        if (!reply(150, "Opening BINARY mode data connection for " +
                            std::to_string(size - offset) + " bytes.")) {
            return;
        }
        std::unique_ptr<Socket> data = openDataConnection(error);
        if (!data) {
            reply(425, "Cannot open data connection.");
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        if (!streamDownload(reader, *data, offset, size - offset, error)) {
            data.reset();
            if (clientAborted_) {
                reply(426, "Transfer aborted.");
                if (!quit_) {
                    reply(226, "ABOR command successful.");
                }
            } else {
                server_.state_.log(LogLevel::Warning,
                                   "FTP RETR 失败: " + error);
                reply(426, "Transfer failed.");
            }
            return;
        }
        data.reset();
        const double seconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          started)
                .count();
        const double rate =
            seconds > 0.0 ? static_cast<double>(size - offset) / seconds : 0.0;
        server_.state_.log(
            LogLevel::Info,
            "FTP 下载完成: " + target.virtualPath + "（" +
                formatBytes(size - offset) + "，" + formatRate(rate) + "）");
        reply(226, "Transfer complete.");
    }

    // Command-line FTP clients such as `ftp.exe` and /usr/bin/ftp use the
    // local path as the remote name when `put`/`send` is called without a
    // remote name (`send /home/me/file.zip` sends
    // `STOR /home/me/file.zip`). That hierarchy normally does not exist on
    // the server. Rather than failing with 550, store the file by its
    // basename in the current directory, which is what `put file.zip` would
    // have done. A trailing slash still names a directory and is rejected.
    bool redirectMissingUploadParent(ResolvedPath& target,
                                     const std::string& argument) {
        const std::string normalized = normalizePathArgument(argument);
        if (normalized.empty() || normalized.back() == '/') {
            return false;
        }
        const std::size_t slash = target.virtualPath.find_last_of('/');
        if (slash == std::string::npos ||
            slash + 1 >= target.virtualPath.size()) {
            return false;
        }
        const std::string name = target.virtualPath.substr(slash + 1);
        ResolvedPath fallback;
        std::string fallbackError;
        if (!resolvePath(name, true, false, false, fallback, fallbackError)) {
            return false;
        }
        std::error_code ec;
        const fs::path fallbackParent = fallback.local.parent_path();
        if (!fallbackParent.empty() &&
            !fs::is_directory(fallbackParent, ec)) {
            return false;
        }
        server_.state_.log(
            LogLevel::Warning,
            "FTP 上传目标目录不存在，按文件名存放到当前目录: " +
                target.virtualPath + " -> " + fallback.virtualPath);
        target = fallback;
        return true;
    }

    void handleStor(const std::string& argument, bool append) {
        clientAborted_ = false;
        const std::string normalized = normalizePathArgument(argument);
        const bool namesDirectory =
            !normalized.empty() && normalized.back() == '/';
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, true, false, false, target, error)) {
            server_.state_.log(LogLevel::Warning, "FTP STOR 拒绝: " + error);
            reply(550, "Cannot create the file.");
            return;
        }
        if (namesDirectory) {
            reply(550, "Cannot create the file.");
            return;
        }
        const uint64_t offset =
            (!append && hasRestart_) ? restartOffset_ : 0;
        hasRestart_ = false;
        restartOffset_ = 0;
        // FileWriter would fail only after the data connection is already
        // open, so inspect the parent first. When only the parent hierarchy
        // is missing (the command-line client case above), fall back to the
        // current directory instead of refusing the upload.
        std::error_code ec;
        const fs::path parent = target.local.parent_path();
        if (!parent.empty() && !fs::is_directory(parent, ec)) {
            const bool parentExists = fs::exists(parent, ec);
            if (parentExists || !redirectMissingUploadParent(target, argument)) {
                reply(550, "Parent directory does not exist.");
                return;
            }
        }
        if (!receiveUpload(target, offset, append, error)) {
            if (!clientAborted_ && !server_.stop_.load()) {
                server_.state_.log(LogLevel::Warning,
                                   "FTP STOR 失败: " + error);
            }
        }
    }

    void handleSize(const std::string& argument) {
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, false, false, false, target, error)) {
            reply(550, "File not found.");
            return;
        }
        std::error_code ec;
        if (!fs::is_regular_file(target.local, ec)) {
            reply(550, "Not a regular file.");
            return;
        }
        const std::uintmax_t size = fs::file_size(target.local, ec);
        if (ec) {
            reply(550, "Cannot read file size.");
            return;
        }
        reply(213, std::to_string(static_cast<uint64_t>(size)));
    }

    void handleMdtm(const std::string& argument) {
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, false, false, false, target, error)) {
            reply(550, "File not found.");
            return;
        }
        std::time_t modified = 0;
        if (!modificationTime(target.local, modified)) {
            reply(550, "Cannot read modification time.");
            return;
        }
        reply(213, formatUtcTimestamp(modified));
    }

    void handleRest(const std::string& argument) {
        uint64_t offset = 0;
        if (!parseUint64Text(trim(argument), offset) ||
            offset > static_cast<uint64_t>(INT64_MAX)) {
            reply(501, "Invalid REST offset.");
            return;
        }
        restartOffset_ = offset;
        hasRestart_ = true;
        reply(350, "Restart position accepted (" + std::to_string(offset) +
                       ").");
    }

    void handleDele(const std::string& argument) {
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, false, false, false, target, error)) {
            reply(550, "File not found.");
            return;
        }
        std::error_code ec;
        if (fs::is_directory(target.local, ec)) {
            reply(550, "Use RMD for directories.");
            return;
        }
        if (!fs::remove(target.local, ec) || ec) {
            reply(550, "Cannot delete the file.");
            return;
        }
        reply(250, "File deleted.");
    }

    void handleMkd(const std::string& argument) {
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, true, false, false, target, error)) {
            reply(550, "Cannot create the directory.");
            return;
        }
        std::error_code ec;
        if (!fs::create_directory(target.local, ec) || ec) {
            reply(550, "Cannot create the directory.");
            return;
        }
        reply(257, "\"" + quotedFtpPath(target.virtualPath) + "\" created.");
    }

    void handleRmd(const std::string& argument) {
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, false, false, false, target, error)) {
            reply(550, "Directory not found.");
            return;
        }
        std::error_code ec;
        if (!fs::is_directory(target.local, ec)) {
            reply(550, "Not a directory.");
            return;
        }
        if (!fs::remove(target.local, ec) || ec) {
            reply(550, "Cannot remove the directory (it may not be empty).");
            return;
        }
        reply(250, "Directory removed.");
    }

    void handleRnfr(const std::string& argument) {
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, false, false, false, target, error)) {
            reply(550, "Path not found.");
            return;
        }
        renameFrom_ = target.local;
        renameFromVirtual_ = target.virtualPath;
        hasRenameFrom_ = true;
        reply(350, "Ready for RNTO.");
    }

    void handleRnto(const std::string& argument) {
        if (!hasRenameFrom_) {
            reply(503, "Send RNFR first.");
            return;
        }
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, true, false, false, target, error)) {
            reply(550, "Cannot rename to that path.");
            return;
        }
        std::error_code ec;
        if (fs::exists(target.local, ec) && !ec &&
            !fs::equivalent(renameFrom_, target.local, ec)) {
            reply(550, "Rename target already exists.");
            return;
        }
        ec.clear();
        fs::rename(renameFrom_, target.local, ec);
        hasRenameFrom_ = false;
        if (ec) {
            server_.state_.log(LogLevel::Warning,
                               "FTP RNTO 失败: " +
                                   platform::errorCodeMessage(ec));
            reply(550, "Rename failed.");
            return;
        }
        server_.state_.log(LogLevel::Info,
                           "FTP 重命名: " + renameFromVirtual_ + " -> " +
                               target.virtualPath);
        reply(250, "Rename successful.");
    }

    enum class ListingMode { List, Names, Machine };

    bool collectEntries(const ResolvedPath& target, bool requireDirectory,
                        std::vector<ListingEntry>& entries,
                        std::string& error) {
        std::error_code ec;
        const bool isDirectory = fs::is_directory(target.local, ec);
        if (ec) {
            error = "cannot inspect path";
            return false;
        }
        if (!isDirectory && requireDirectory) {
            error = "not a directory";
            return false;
        }
        bool tooManyEntries = false;
        auto addEntry = [&](const fs::directory_entry& entry) {
            if (entries.size() >= server_.options_.maxListingEntries) {
                tooManyEntries = true;
                return;
            }
            std::string name = pathToUtf8(entry.path().filename());
            if (name.empty() || !isValidUtf8(name)) {
                return;
            }
            for (unsigned char c : name) {
                if (c < 0x20 || c == 0x7f) {
                    // Such names cannot be addressed through FTP either,
                    // because validateComponent rejects control characters.
                    return;
                }
            }
            if (reservedCacheComponent(name)) {
                return;
            }
            ListingEntry item;
            item.name = name;
            item.directory = entry.is_directory(ec);
            if (ec) {
                ec.clear();
                item.directory = false;
            }
            if (!item.directory) {
                const std::uintmax_t size = entry.file_size(ec);
                if (!ec) {
                    item.size = static_cast<uint64_t>(size);
                }
                ec.clear();
            }
            std::time_t modified = 0;
            if (modificationTime(entry.path(), modified)) {
                item.modified = modified;
            }
            entries.push_back(std::move(item));
        };

        if (isDirectory) {
            fs::directory_iterator iterator(
                target.local, fs::directory_options::skip_permission_denied,
                ec);
            if (ec) {
                error = "cannot read directory";
                return false;
            }
            for (const fs::directory_entry& entry : iterator) {
                addEntry(entry);
                if (tooManyEntries) {
                    break;
                }
            }
        } else {
            addEntry(fs::directory_entry(target.local));
        }
        if (tooManyEntries) {
            error = "directory listing exceeds the entry limit";
            return false;
        }
        std::sort(entries.begin(), entries.end(),
                  [](const ListingEntry& a, const ListingEntry& b) {
                      return a.name < b.name;
                  });
        return true;
    }

    void handleListing(const std::string& argument, ListingMode mode) {
        clientAborted_ = false;
        // Reject a listing with no data connection before resolving the path
        // or walking a potentially huge directory.
        if (!dataModeSelected()) {
            reply(425, "Use PASV or PORT first.");
            return;
        }
        std::string pathArgument = argument;
        if (!pathArgument.empty() && pathArgument.front() == '-') {
            const std::size_t space = pathArgument.find(' ');
            pathArgument = space == std::string::npos
                               ? std::string()
                               : trim(pathArgument.substr(space + 1));
        }
        ResolvedPath target;
        std::string error;
        if (!resolvePath(pathArgument, false, true, true, target, error)) {
            reply(550, "Path not found.");
            return;
        }
        std::error_code ec;
        if (!fs::exists(target.local, ec)) {
            reply(550, "Path not found.");
            return;
        }
        std::vector<ListingEntry> entries;
        if (!collectEntries(target, mode == ListingMode::Machine, entries,
                            error)) {
            reply(550, "Cannot list directory.");
            return;
        }

        std::string output;
        for (const ListingEntry& entry : entries) {
            if (output.size() > kMaxListingBytes) {
                reply(550, "Directory listing is too large.");
                return;
            }
            if (mode == ListingMode::Names) {
                output += entry.name;
                output += "\r\n";
                continue;
            }
            if (mode == ListingMode::Machine) {
                output += entry.directory ? "type=dir;" : "type=file;";
                if (!entry.directory) {
                    output += "size=" + std::to_string(entry.size) + ";";
                }
                output += "modify=" + formatUtcTimestamp(entry.modified) + "; ";
                output += entry.name;
                output += "\r\n";
                continue;
            }
            char prefix[128]{};
            std::snprintf(prefix, sizeof(prefix), "%s 1 ftp ftp %12llu %s ",
                          entry.directory ? "drwxr-xr-x" : "-rw-r--r--",
                          static_cast<unsigned long long>(entry.size),
                          formatListTimestamp(entry.modified).c_str());
            output += prefix;
            output += entry.name;
            output += "\r\n";
        }

        if (!reply(150, "Opening data connection for directory listing.")) {
            return;
        }
        std::unique_ptr<Socket> data = openDataConnection(error);
        if (!data) {
            reply(425, "Cannot open data connection.");
            return;
        }
        if (!data->sendAll(output.data(), output.size(), kDataTimeoutMs,
                           &server_.stop_, error)) {
            data.reset();
            reply(426, "Directory listing failed.");
            return;
        }
        data.reset();
        lastActivity_ = std::chrono::steady_clock::now();
        reply(226, "Directory listing complete.");
    }

    void handleMlst(const std::string& argument) {
        ResolvedPath target;
        std::string error;
        if (!resolvePath(argument, false, true, true, target, error)) {
            reply(550, "Path not found.");
            return;
        }
        std::error_code ec;
        const bool isDirectory = fs::is_directory(target.local, ec);
        if (ec) {
            reply(550, "Path not found.");
            return;
        }
        std::time_t modified = 0;
        (void)modificationTime(target.local, modified);
        std::string facts = isDirectory ? "type=dir;" : "type=file;";
        if (!isDirectory) {
            const std::uintmax_t size = fs::file_size(target.local, ec);
            if (!ec) {
                facts +=
                    "size=" + std::to_string(static_cast<uint64_t>(size)) + ";";
            }
            ec.clear();
        }
        facts += "modify=" + formatUtcTimestamp(modified) + "; ";
        replyRaw("250-Listing " + target.virtualPath + "\r\n " + facts +
                 target.virtualPath + "\r\n250 End\r\n");
    }

    FtpServer& server_;
    std::unique_ptr<Socket> control_;
    std::string remote_;
    std::string local_;
    std::string cwd_ = "/";
    bool loggedIn_ = false;
    bool userSeen_ = false;
    std::string user_;
    int authFailures_ = 0;
    std::unique_ptr<Socket> passive_;
    bool activeMode_ = false;
    std::string activeHost_;
    uint16_t activePort_ = 0;
    bool hasRestart_ = false;
    uint64_t restartOffset_ = 0;
    bool hasRenameFrom_ = false;
    fs::path renameFrom_;
    std::string renameFromVirtual_;
    std::string lineBuffer_;
    std::deque<std::string> pending_;
    std::vector<uint8_t> ioBuffer_;
    std::chrono::steady_clock::time_point lastActivity_;
    bool quit_ = false;
    bool clientAborted_ = false;
    std::string replyError_;
    std::string readError_;
};

FtpServer::FtpServer(CoreState& state, FtpServerOptions options)
    : state_(state), options_(std::move(options)) {}

FtpServer::~FtpServer() { stop(); }

bool FtpServer::resolveRoot(fs::path& root, std::string& error) const {
    root = options_.root.empty() ? state_.receiveDirectory() : options_.root;
    if (root.empty()) {
        error = "FTP 根目录为空";
        return false;
    }
    std::error_code ec;
    root = fs::absolute(expandUserPath(root), ec);
    if (ec) {
        error = "无法解析 FTP 根目录: " + platform::errorCodeMessage(ec);
        return false;
    }
    root = root.lexically_normal();
    if (!ensureDirectories(root, error)) {
        return false;
    }
    const fs::path canonical = fs::weakly_canonical(root, ec);
    if (!ec) {
        root = canonical;
    }
    return true;
}

bool FtpServer::start(std::string& error) {
    if (running_.load()) {
        return true;
    }
    // If a previous accept thread ended after an exception, running_ is
    // already false but the std::thread is still joinable. Joining here
    // avoids move-assigning over a joinable thread (std::terminate).
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    listener_.reset();
    startupNotice_.clear();
    fs::path root;
    if (!resolveRoot(root, error)) {
        return false;
    }

    const uint16_t requested = options_.port;
    uint16_t boundPort = 0;
    uint16_t lastCandidate = requested;
    std::string firstError;
    std::string lastError;
    int firstErrorCode = 0;
    int lastErrorCode = 0;
    bool fellBackFromPrivileged = false;

    auto tryPort = [&](uint16_t candidate, std::string& attemptError,
                       int& attemptCode) {
        int code = 0;
        std::string listenError;
        listener_ = Socket::createListener(candidate, boundPort, listenError,
                                           &code);
        if (listener_) {
            return true;
        }
        attemptError = std::move(listenError);
        attemptCode = code;
        return false;
    };

    if (requested == 0) {
        // Port 0 asks the OS for an ephemeral port (used by tests and by
        // embedders that only need loopback reachability).
        if (!tryPort(0, lastError, lastErrorCode)) {
            error = lastError.empty() ? "无法监听 FTP 端口" : lastError;
            return false;
        }
    } else if (!tryPort(requested, firstError, firstErrorCode)) {
        // Keep the original failure as the fallback error in case there is
        // no room above the requested port (for example port 65535).
        lastError = firstError;
        lastErrorCode = firstErrorCode;
        if (requested < 1024) {
            // Do not walk into adjacent privileged service ports (22=ssh,
            // 23=telnet, 25=smtp, ...).  If the explicitly configured low
            // port is unavailable, jump straight to LanDrop's normal
            // unprivileged range and explain the change in the log.
            fellBackFromPrivileged = true;
            for (int attempt = 0; attempt < kPortScanAttempts; ++attempt) {
                const uint32_t candidate =
                    static_cast<uint32_t>(kDefaultFtpPort) + attempt;
                if (candidate > 65535) {
                    break;
                }
                lastCandidate = static_cast<uint16_t>(candidate);
                if (tryPort(lastCandidate, lastError, lastErrorCode)) {
                    break;
                }
            }
        } else {
            // Normal case: 2121 occupied -> 2122, 2123, ...
            for (int attempt = 1; attempt < kPortScanAttempts; ++attempt) {
                const uint32_t candidate =
                    static_cast<uint32_t>(requested) + attempt;
                if (candidate > 65535) {
                    break;
                }
                lastCandidate = static_cast<uint16_t>(candidate);
                if (tryPort(lastCandidate, lastError, lastErrorCode)) {
                    break;
                }
            }
        }
    }
    if (!listener_) {
        if (requested == 0) {
            error = lastError.empty() ? "无法监听 FTP 端口" : lastError;
            return false;
        }
        if (fellBackFromPrivileged) {
            error = "无法监听 FTP 端口 " + std::to_string(requested) + "（" +
                    firstError + "）";
            if (isPortPermissionError(firstErrorCode)) {
                error += privilegedPortHint(requested);
            }
            error += "；备用端口 " +
                     portRangeText(kDefaultFtpPort, lastCandidate) +
                     " 也不可用（" + lastError + "）";
        } else {
            error = "无法监听 FTP 端口 " +
                    portRangeText(requested, lastCandidate) + ": " +
                    lastError;
            if (isPortPermissionError(lastErrorCode)) {
                error += privilegedPortHint(requested);
            }
        }
        return false;
    }

    if (requested != 0 && boundPort != requested) {
        startupNotice_ = "配置的 FTP 端口 " + std::to_string(requested) +
                         " 不可用（" + firstError + "）";
        if (fellBackFromPrivileged &&
            isPortPermissionError(firstErrorCode)) {
            startupNotice_ += privilegedPortHint(requested);
        }
        startupNotice_ += "；已自动改用端口 " + std::to_string(boundPort);
    }

    port_.store(boundPort);
    stop_.store(false);
    running_.store(true);
    try {
        acceptThread_ = std::thread([this]() {
            try {
                acceptLoop();
            } catch (const std::exception& exception) {
                state_.log(LogLevel::Error,
                           std::string("FTP 监听线程异常: ") +
                               exception.what());
                running_.store(false);
                state_.setFtpState(false, 0);
            } catch (...) {
                state_.log(LogLevel::Error, "FTP 监听线程发生未知异常");
                running_.store(false);
                state_.setFtpState(false, 0);
            }
        });
    } catch (const std::exception& exception) {
        running_.store(false);
        port_.store(0);
        listener_.reset();
        startupNotice_.clear();
        error = std::string("无法创建 FTP 监听线程: ") + exception.what();
        return false;
    }
    if (options_.username.empty()) {
        if (state_.allowIncoming()) {
            state_.log(
                LogLevel::Warning,
                "FTP 匿名读写已启用：任何能访问本机 FTP 端口的设备都可以"
                "读取、上传、覆盖或删除共享目录中的文件；可在 settings.ini "
                "配置 ftp_user/ftp_password，或关闭“允许其他设备发送文件”"
                "以禁用匿名写入");
        } else {
            state_.log(
                LogLevel::Info,
                "FTP 匿名只读已启用：接收开关已关闭，匿名客户端只能下载，"
                "不能上传、删除或重命名文件");
        }
    }
    return true;
}

void FtpServer::stop() {
    const bool wasRunning = running_.exchange(false);
    stop_.store(true);
    if (acceptThread_.joinable()) {
        acceptThread_.join();
    }
    {
        std::unique_lock<std::mutex> lock(sessionsMutex_);
        sessionsCondition_.wait(lock, [this]() {
            return activeSessions_.load() == 0;
        });
    }
    listener_.reset();
    port_.store(0);
    if (wasRunning) {
        state_.log(LogLevel::Info, "FTP 服务器已停止");
    }
}

void FtpServer::acceptLoop() {
    while (!stop_.load()) {
        bool timedOut = false;
        bool aborted = false;
        std::string error;
        std::unique_ptr<Socket> control = listener_->acceptConnection(
            kControlTimeoutMs / 2, &stop_, timedOut, aborted, error);
        if (!control) {
            if (stop_.load() || aborted) {
                break;
            }
            if (timedOut) {
                continue;
            }
            state_.log(LogLevel::Warning, "FTP 接受连接失败: " + error);
            platform::sleepMilliseconds(200);
            continue;
        }
        if (activeSessions_.load() >= static_cast<int>(kMaxSessions)) {
            const char* busy = "421 Too many connections.\r\n";
            control->sendAll(busy, std::strlen(busy), 500, &stop_, error);
            continue;
        }
        activeSessions_.fetch_add(1);
        try {
            std::thread([this, connection = std::move(control)]() mutable {
                try {
                    Session session(*this, std::move(connection));
                    session.run();
                } catch (const std::exception& exception) {
                    state_.log(LogLevel::Error,
                               std::string("FTP 会话异常: ") + exception.what());
                } catch (...) {
                    state_.log(LogLevel::Error, "FTP 会话发生未知异常");
                }
                sessionFinished();
            }).detach();
        } catch (const std::exception& exception) {
            activeSessions_.fetch_sub(1);
            state_.log(LogLevel::Warning,
                       std::string("无法创建 FTP 会话线程: ") +
                           exception.what());
        }
    }
}

void FtpServer::sessionFinished() {
    // Notify while holding the mutex.  stop() waits on the same mutex, so it
    // cannot destroy the condition variable between our decrement and the
    // notify; the session thread performs no member access after this call.
    std::lock_guard<std::mutex> lock(sessionsMutex_);
    activeSessions_.fetch_sub(1);
    sessionsCondition_.notify_all();
}

}  // namespace landrop
