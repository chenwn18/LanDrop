#include "test_ftp.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/app_controller.h"
#include "core/common.h"
#include "core/ftp_server.h"
#include "core/platform.h"
#include "core/settings.h"
#include "core/sha256.h"
#include "core/socket.h"
#include "core/state.h"
#include "core/util.h"

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace landrop;

namespace landrop_test {
namespace {

void expect(bool condition, const std::string& message, int& checks,
            int& failures) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "[FAIL] " << message << "\n";
    }
}

std::string patternData(std::size_t size, uint32_t seed) {
    std::string data(size, '\0');
    uint32_t state = seed;
    for (char& byte : data) {
        state = state * 1664525u + 1013904223u;
        byte = static_cast<char>((state >> 24) & 0xffu);
    }
    return data;
}

std::string readFile(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input),
                       std::istreambuf_iterator<char>());
}

class FtpClient {
public:
    ~FtpClient() { socket_.reset(); }

    bool connectTo(uint16_t port, std::string& error) {
        socket_ = std::make_unique<Socket>();
        if (!socket_->connectTo("127.0.0.1", port, 5000, nullptr, error)) {
            socket_.reset();
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 220) {
            error = "unexpected greeting: " + text;
            return false;
        }
        return true;
    }

    bool login(std::string& error) {
        return command("USER anonymous", 331, error) &&
               command("PASS landrop@example.com", 230, error);
    }

    bool command(const std::string& command, int expected,
                 std::string& error) {
        std::string text;
        return commandText(command, expected, text, error);
    }

    bool commandText(const std::string& command, int expected,
                     std::string& text, std::string& error) {
        if (!sendCommand(command, error)) {
            return false;
        }
        int code = 0;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != expected) {
            error = "command [" + command + "] returned " + std::to_string(code) +
                    ": " + text;
            return false;
        }
        return true;
    }

private:
    bool sendCommand(const std::string& command, std::string& error) {
        const std::string line = command + "\r\n";
        return socket_->sendAll(line.data(), line.size(), 10000, nullptr,
                                error);
    }

    bool readLine(std::string& line, std::string& error) {
        for (;;) {
            const std::size_t newline = buffer_.find('\n');
            if (newline != std::string::npos) {
                line = buffer_.substr(0, newline);
                buffer_.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }
                return true;
            }
            char chunk[4096];
            std::size_t received = 0;
            const Socket::RecvStatus status = socket_->recvSome(
                chunk, sizeof(chunk), received, 10000, nullptr, error);
            if (status == Socket::RecvStatus::Data) {
                buffer_.append(chunk, received);
                continue;
            }
            if (status == Socket::RecvStatus::Closed) {
                error = "control connection closed";
                return false;
            }
            if (status == Socket::RecvStatus::Timeout) {
                error = "control reply timeout";
                return false;
            }
            error = "control read failed: " + error;
            return false;
        }
    }

    bool readReply(int& code, std::string& text, std::string& error) {
        std::string line;
        if (!readLine(line, error)) {
            return false;
        }
        if (line.size() < 3) {
            error = "short reply: " + line;
            return false;
        }
        code = std::stoi(line.substr(0, 3));
        text = line;
        if (line.size() > 3 && line[3] == '-') {
            const std::string terminator = line.substr(0, 3) + " ";
            for (;;) {
                std::string continuation;
                if (!readLine(continuation, error)) {
                    return false;
                }
                text += "\n" + continuation;
                if (continuation.rfind(terminator, 0) == 0) {
                    break;
                }
            }
        }
        return true;
    }

    bool passivePort(uint16_t& port, std::string& error) {
        std::string text;
        if (!commandText("PASV", 227, text, error)) {
            return false;
        }
        const std::size_t open = text.find('(');
        const std::size_t close = text.find(')', open == std::string::npos
                                                   ? 0
                                                   : open);
        if (open == std::string::npos || close == std::string::npos) {
            error = "cannot parse PASV reply: " + text;
            return false;
        }
        const std::string body = text.substr(open + 1, close - open - 1);
        std::vector<int> values;
        std::size_t start = 0;
        while (start <= body.size()) {
            const std::size_t comma = body.find(',', start);
            const std::string piece =
                body.substr(start, comma == std::string::npos
                                        ? std::string::npos
                                        : comma - start);
            if (piece.empty()) {
                error = "empty PASV value";
                return false;
            }
            values.push_back(std::stoi(piece));
            if (comma == std::string::npos) {
                break;
            }
            start = comma + 1;
        }
        if (values.size() != 6) {
            error = "wrong PASV value count";
            return false;
        }
        const int value = values[4] * 256 + values[5];
        if (value <= 0 || value > 65535) {
            error = "invalid PASV port";
            return false;
        }
        port = static_cast<uint16_t>(value);
        return true;
    }

    std::unique_ptr<Socket> openData(uint16_t port, std::string& error) {
        auto data = std::make_unique<Socket>();
        if (!data->connectTo("127.0.0.1", port, 5000, nullptr, error)) {
            return nullptr;
        }
        return data;
    }

    bool receiveAll(Socket& data, std::string& output, std::string& error) {
        char buffer[64 * 1024];
        for (;;) {
            std::size_t received = 0;
            const Socket::RecvStatus status =
                data.recvSome(buffer, sizeof(buffer), received, 30000, nullptr,
                              error);
            if (status == Socket::RecvStatus::Data) {
                output.append(buffer, received);
                continue;
            }
            if (status == Socket::RecvStatus::Closed) {
                return true;
            }
            if (status == Socket::RecvStatus::Timeout) {
                error = "data receive timeout";
                return false;
            }
            error = "data receive failed: " + error;
            return false;
        }
    }

    bool download(const std::string& remotePath, std::string& output,
                  uint64_t restart, std::string& error) {
        if (restart != 0 &&
            !command("REST " + std::to_string(restart), 350, error)) {
            return false;
        }
        uint16_t dataPort = 0;
        if (!passivePort(dataPort, error)) {
            return false;
        }
        std::unique_ptr<Socket> data = openData(dataPort, error);
        if (!data) {
            return false;
        }
        if (!sendCommand("RETR " + remotePath, error)) {
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 150) {
            error = "RETR did not return 150: " + text;
            return false;
        }
        if (!receiveAll(*data, output, error)) {
            return false;
        }
        data.reset();
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 226) {
            error = "RETR did not return 226: " + text;
            return false;
        }
        return true;
    }

    bool listing(const std::string& verb, const std::string& pathArgument,
                 std::string& output, std::string& error) {
        uint16_t dataPort = 0;
        if (!passivePort(dataPort, error)) {
            return false;
        }
        std::unique_ptr<Socket> data = openData(dataPort, error);
        if (!data) {
            return false;
        }
        if (!sendCommand(pathArgument.empty() ? verb
                                              : verb + " " + pathArgument,
                         error)) {
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 150) {
            error = verb + " did not return 150: " + text;
            return false;
        }
        if (!receiveAll(*data, output, error)) {
            return false;
        }
        data.reset();
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 226) {
            error = verb + " did not return 226: " + text;
            return false;
        }
        return true;
    }

public:
    bool uploadFile(const std::string& remotePath, const std::string& payload,
                    uint64_t restart, std::string& error,
                    const std::string& verb = "STOR") {
        if (restart != 0 &&
            !command("REST " + std::to_string(restart), 350, error)) {
            return false;
        }
        uint16_t dataPort = 0;
        if (!passivePort(dataPort, error)) {
            return false;
        }
        std::unique_ptr<Socket> data = openData(dataPort, error);
        if (!data) {
            return false;
        }
        if (!sendCommand(verb + " " + remotePath, error)) {
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 150) {
            error = "STOR did not return 150: " + text;
            return false;
        }
        if (!data->sendAll(payload.data(), payload.size(), 120000, nullptr,
                           error)) {
            return false;
        }
        data.reset();
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 226) {
            error = "STOR did not return 226: " + text;
            return false;
        }
        return true;
    }

    bool downloadFile(const std::string& remotePath, std::string& output,
                      uint64_t restart, std::string& error) {
        return download(remotePath, output, restart, error);
    }

    // Strict clients wait for the 150 preliminary reply before opening the
    // passive data connection. RFC 959 permits that ordering, so the server
    // must send 150 before it accepts the data connection.
    bool downloadAfterPreliminaryReply(const std::string& remotePath,
                                       std::string& output,
                                       std::string& error) {
        uint16_t dataPort = 0;
        if (!passivePort(dataPort, error)) {
            return false;
        }
        if (!sendCommand("RETR " + remotePath, error)) {
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 150) {
            error = "RETR did not return 150 before the data connection: " +
                    text;
            return false;
        }
        std::unique_ptr<Socket> data = openData(dataPort, error);
        if (!data) {
            return false;
        }
        if (!receiveAll(*data, output, error)) {
            return false;
        }
        data.reset();
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 226) {
            error = "RETR did not return 226: " + text;
            return false;
        }
        return true;
    }

    bool uploadAfterPreliminaryReply(const std::string& remotePath,
                                     const std::string& payload,
                                     std::string& error) {
        uint16_t dataPort = 0;
        if (!passivePort(dataPort, error)) {
            return false;
        }
        if (!sendCommand("STOR " + remotePath, error)) {
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 150) {
            error = "STOR did not return 150 before the data connection: " +
                    text;
            return false;
        }
        std::unique_ptr<Socket> data = openData(dataPort, error);
        if (!data) {
            return false;
        }
        if (!data->sendAll(payload.data(), payload.size(), 120000, nullptr,
                           error)) {
            return false;
        }
        data.reset();
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 226) {
            error = "STOR did not return 226: " + text;
            return false;
        }
        return true;
    }

    // Starts a download, lets the server fill its send buffer, then sends
    // ABOR. The server must notice it while waiting for the data connection
    // to become writable, not after the 30-second stall timeout.
    bool abortWithCommand(const std::string& remotePath, std::string& error) {
        uint16_t dataPort = 0;
        if (!passivePort(dataPort, error)) {
            return false;
        }
        std::unique_ptr<Socket> data = openData(dataPort, error);
        if (!data) {
            return false;
        }
        if (!sendCommand("RETR " + remotePath, error)) {
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 150) {
            error = "RETR did not return 150: " + text;
            return false;
        }
        char buffer[64 * 1024];
        std::size_t received = 0;
        if (data->recvSome(buffer, sizeof(buffer), received, 5000, nullptr,
                           error) != Socket::RecvStatus::Data) {
            error = "could not read the start of the download: " + error;
            return false;
        }
        // Stop reading so the server blocks in the data-send path.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (!sendCommand("ABOR", error)) {
            return false;
        }
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 426) {
            error = "ABOR did not return 426: " + text;
            return false;
        }
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 226) {
            error = "ABOR did not return 226: " + text;
            return false;
        }
        data.reset();
        return command("NOOP", 200, error);
    }

    // Starts a download, reads only a small prefix, then closes the data
    // connection without draining it. The server must report 426 and keep the
    // control session alive.
    bool abortDownload(const std::string& remotePath, std::string& error) {
        uint16_t dataPort = 0;
        if (!passivePort(dataPort, error)) {
            return false;
        }
        std::unique_ptr<Socket> data = openData(dataPort, error);
        if (!data) {
            return false;
        }
        if (!sendCommand("RETR " + remotePath, error)) {
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 150) {
            error = "RETR did not return 150: " + text;
            return false;
        }
        char buffer[64 * 1024];
        std::size_t received = 0;
        const Socket::RecvStatus status =
            data->recvSome(buffer, sizeof(buffer), received, 5000, nullptr,
                           error);
        if (status != Socket::RecvStatus::Data || received == 0) {
            error = "could not read the start of the download: " + error;
            return false;
        }
#ifndef _WIN32
        // Force an RST even if the kernel has already drained the unread
        // bytes; this is the abrupt client disconnect that used to turn
        // sendfile()'s EPIPE into SIGPIPE for the whole process.
        struct linger lingerOption {};
        lingerOption.l_onoff = 1;
        lingerOption.l_linger = 0;
        setsockopt(data->native(), SOL_SOCKET, SO_LINGER, &lingerOption,
                   sizeof(lingerOption));
#endif
        data.reset();
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 426) {
            error = "aborted RETR did not return 426: " + text;
            return false;
        }
        // The session and the whole server process must still be usable.
        return command("NOOP", 200, error);
    }

    // Keeps the server in the middle of a transfer for `stallMs` by not
    // reading any payload until the preliminary reply has been received and
    // the delay has elapsed.
    bool downloadWithStall(const std::string& remotePath, std::string& output,
                           int stallMs, std::string& error) {
        uint16_t dataPort = 0;
        if (!passivePort(dataPort, error)) {
            return false;
        }
        std::unique_ptr<Socket> data = openData(dataPort, error);
        if (!data) {
            return false;
        }
        if (!sendCommand("RETR " + remotePath, error)) {
            return false;
        }
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 150) {
            error = "RETR did not return 150: " + text;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(stallMs));
        if (!receiveAll(*data, output, error)) {
            return false;
        }
        data.reset();
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != 226) {
            error = "RETR did not return 226: " + text;
            return false;
        }
        return true;
    }

    bool list(const std::string& verb, const std::string& path,
              std::string& output, std::string& error) {
        return listing(verb, path, output, error);
    }

    bool expectReply(int expected, std::string& error) {
        int code = 0;
        std::string text;
        if (!readReply(code, text, error)) {
            return false;
        }
        if (code != expected) {
            error = "expected " + std::to_string(expected) + ", got " +
                    std::to_string(code) + ": " + text;
            return false;
        }
        return true;
    }

    bool quit(std::string& error) {
        return command("QUIT", 221, error);
    }

private:
    std::unique_ptr<Socket> socket_;
    std::string buffer_;
};

}  // namespace

void runFtpTests(int& checks, int& failures) {
    const fs::path root =
        fs::temp_directory_path() /
        pathFromUtf8("landrop-ftp-test-" + randomHex(8));
    const fs::path outside =
        fs::temp_directory_path() /
        pathFromUtf8("landrop-ftp-outside-" + randomHex(8));
    std::error_code cleanupError;
    fs::create_directories(root);
    fs::create_directories(outside);

    AppController controller;
    ControllerOptions options;
    options.receiveDirectory = root / "inbox";
    options.ftpRoot = root;
    options.enableFtp = true;
    options.ftpPort = 0;
    options.enableDiscovery = false;
    options.listenPort = 0;
    options.logFilePath = root / "landrop-test.log";
    std::string error;
    const bool started = controller.start(options, error);
    expect(started, "FTP controller starts: " + error, checks, failures);
    if (!started) {
        fs::remove_all(root, cleanupError);
        fs::remove_all(outside, cleanupError);
        return;
    }
    const uint16_t port = controller.ftpPort();
    expect(port != 0, "FTP server chose a port", checks, failures);
    expect(controller.snapshot().ftpListening, "snapshot reports FTP listening",
           checks, failures);
    expect(fs::exists(options.logFilePath), "runtime log file was created",
           checks, failures);
    expect(readFile(options.logFilePath).find("FTP 服务器已启动") !=
               std::string::npos,
           "runtime log contains the FTP startup line", checks, failures);
    expect(readFile(options.logFilePath).find("FTP 匿名读写已启用") !=
               std::string::npos,
           "anonymous-write warning is logged", checks, failures);

    FtpClient client;
    bool connected = client.connectTo(port, error);
    expect(connected, "FTP client connects: " + error, checks, failures);
    if (!connected) {
        controller.stop();
        fs::remove_all(root, cleanupError);
        fs::remove_all(outside, cleanupError);
        return;
    }
    expect(client.login(error), "anonymous login: " + error, checks, failures);
    expect(client.command("SYST", 215, error), "SYST", checks, failures);
    expect(client.command("FEAT", 211, error), "FEAT", checks, failures);
    expect(client.command("OPTS UTF8 ON", 200, error), "OPTS UTF8 ON", checks,
           failures);
    expect(client.command("EPSV ALL", 200, error), "EPSV ALL", checks,
           failures);
    expect(client.command("TYPE I", 200, error), "TYPE I", checks, failures);
    expect(client.command("TYPE A", 200, error), "TYPE A is accepted",
           checks, failures);
    std::string text;
    expect(client.commandText("PWD", 257, text, error) &&
               text.find("\"/\"") != std::string::npos,
           "PWD reports root: " + text, checks, failures);

    const std::string payload = patternData(4 * 1024 * 1024, 0x12345678u);
    expect(client.uploadFile("/upload.bin", payload, 0, error),
           "upload 4 MiB: " + error, checks, failures);
    const std::string uploaded = readFile(root / "upload.bin");
    expect(uploaded == payload, "uploaded bytes match", checks, failures);
    expect(client.uploadFile("/empty.bin", std::string(), 0, error),
           "empty file upload: " + error, checks, failures);
    expect(fs::exists(root / "empty.bin") &&
               fs::file_size(root / "empty.bin") == 0,
           "empty file was created with zero bytes", checks, failures);
    expect(client.commandText("SIZE /upload.bin", 213, text, error) &&
               text.find(std::to_string(payload.size())) != std::string::npos,
           "SIZE reports the uploaded size: " + text, checks, failures);
    expect(client.commandText("MDTM /upload.bin", 213, text, error) &&
               text.size() >= 4 + 14,
           "MDTM returns a timestamp: " + text, checks, failures);

    std::string downloaded;
    expect(client.downloadFile("/upload.bin", downloaded, 0, error),
           "download 4 MiB: " + error, checks, failures);
    expect(downloaded == payload, "downloaded bytes match", checks, failures);
    std::string emptyDownload;
    expect(client.downloadFile("/empty.bin", emptyDownload, 0, error),
           "empty file download: " + error, checks, failures);
    expect(emptyDownload.empty(), "empty file downloads as zero bytes",
           checks, failures);

    // Classic command-line ftp clients send the local path as the remote name
    // when no remote name is given, e.g. `send /home/me/file.zip` becomes
    // `STOR /home/me/file.zip`. When that parent directory does not exist,
    // LanDrop stores the file by its basename in the current FTP directory
    // instead of failing with 550.
    const std::string fallbackPayload =
        patternData(96 * 1024, 0x7a1b2c3du);
    const std::string fallbackName = "性能结果.zip";
    expect(client.uploadFile(
               "/home/wen/Downloads/LanDrop/test/" + fallbackName,
               fallbackPayload, 0, error),
           "missing upload parent falls back to the current directory: " +
               error,
           checks, failures);
    expect(readFile(root / pathFromUtf8(fallbackName)) == fallbackPayload,
           "fallback upload stored the file by its basename", checks,
           failures);
    expect(!fs::exists(root / "home"),
           "fallback upload did not create the client directory tree",
           checks, failures);
    expect(client.uploadFile("missing-relative-dir/relative.bin", "relative",
                             0, error),
           "relative upload with a missing parent falls back too: " + error,
           checks, failures);
    expect(readFile(root / "relative.bin") == "relative",
           "relative fallback stored the file by its basename", checks,
           failures);
    expect(!client.uploadFile("/missing-directory/", "x", 0, error),
           "an upload path ending in '/' is not redirected to a file", checks,
           failures);
    expect(!fs::exists(root / "missing-directory"),
           "trailing-slash upload created nothing", checks, failures);
    expect(!client.uploadFile("/missing/.landrop-parts/secret.bin", "x", 0,
                              error),
           "fallback does not bypass the cache-directory guard", checks,
           failures);
    // The fallback target is the session's current directory, not necessarily
    // the FTP root. Use a dedicated session so the main scripted client keeps
    // its cwd.
    {
        FtpClient fallbackClient;
        std::string fallbackError;
        const bool fallbackConnected =
            fallbackClient.connectTo(port, fallbackError) &&
            fallbackClient.login(fallbackError);
        expect(fallbackConnected,
               "fallback client connects: " + fallbackError, checks,
               failures);
        if (fallbackConnected) {
            expect(fallbackClient.command("MKD /fallback-dir", 257,
                                          fallbackError),
                   "fallback MKD", checks, failures);
            expect(fallbackClient.command("CWD /fallback-dir", 250,
                                          fallbackError),
                   "fallback CWD", checks, failures);
            expect(fallbackClient.uploadFile("/tmp/client-side/file.bin",
                                             fallbackPayload, 0,
                                             fallbackError),
                   "fallback uses the session's current directory: " +
                       fallbackError,
                   checks, failures);
            expect(readFile(root / "fallback-dir" / "file.bin") ==
                       fallbackPayload,
                   "fallback upload landed in the current directory",
                   checks, failures);
            expect(fallbackClient.quit(fallbackError), "fallback QUIT",
                   checks, failures);
        }
    }

    // RFC 959 allows the client to wait for the 150 reply before opening the
    // passive data connection. Both directions must work in that order. Use
    // a dedicated session: a failure here must not desynchronize the main
    // scripted client used by the rest of the suite.
    {
        FtpClient strictClient;
        std::string strictError;
        const bool strictConnected =
            strictClient.connectTo(port, strictError) &&
            strictClient.login(strictError);
        expect(strictConnected, "strict-order client connects: " + strictError,
               checks, failures);
        if (strictConnected) {
            std::string strictDownload;
            expect(strictClient.downloadAfterPreliminaryReply(
                       "/upload.bin", strictDownload, strictError),
                   "RETR works when the data connection opens after 150: " +
                       strictError,
                   checks, failures);
            expect(strictDownload == payload,
                   "RETR after 150 delivered the complete file", checks,
                   failures);
            const std::string strictUpload =
                patternData(512 * 1024, 0x51525354u);
            expect(strictClient.uploadAfterPreliminaryReply(
                       "/strict-upload.bin", strictUpload, strictError),
                   "STOR works when the data connection opens after 150: " +
                       strictError,
                   checks, failures);
            expect(readFile(root / "strict-upload.bin") == strictUpload,
                   "STOR after 150 stored the complete file", checks,
                   failures);
            expect(strictClient.quit(strictError), "strict-order QUIT",
                   checks, failures);
        }
    }

    std::string resumed;
    expect(client.downloadFile("/upload.bin", resumed, 1000, error),
           "REST download: " + error, checks, failures);
    expect(resumed == payload.substr(1000), "REST download offset matches",
           checks, failures);

    const std::string prefix = payload.substr(0, 1000);
    expect(client.uploadFile("/resume.bin", prefix, 0, error),
           "partial upload for resume: " + error, checks, failures);
    expect(client.uploadFile("/resume.bin", payload.substr(1000), 1000, error),
           "REST upload: " + error, checks, failures);
    expect(readFile(root / "resume.bin") == payload,
           "REST upload assembled the complete file", checks, failures);
    expect(client.uploadFile("/append.bin", "abc", 0, error),
           "APPE initial upload: " + error, checks, failures);
    expect(client.uploadFile("/append.bin", "def", 0, error, "APPE"),
           "APPE append: " + error, checks, failures);
    expect(readFile(root / "append.bin") == "abcdef",
           "APPE appended to the existing file", checks, failures);

    expect(client.command("REST 999999999", 350, error),
           "REST accepts a large offset", checks, failures);
    expect(client.command("RETR /resume.bin", 554, error),
           "RETR rejects a restart offset beyond EOF", checks, failures);

    const std::string unicodeName = "/中文 文件.bin";
    const std::string unicodePayload = patternData(4096, 7);
    expect(client.uploadFile(unicodeName, unicodePayload, 0, error),
           "UTF-8 filename upload: " + error, checks, failures);
    expect(readFile(root / pathFromUtf8("中文 文件.bin")) == unicodePayload,
           "UTF-8 filename content matches", checks, failures);

#ifndef _WIN32
    // POSIX filesystems keep case exactly; uploading both spellings must not
    // let one overwrite the other.
    expect(client.uploadFile("/Report.txt", "upper", 0, error),
           "case-sensitive upload Report.txt: " + error, checks, failures);
    expect(client.uploadFile("/report.txt", "lower", 0, error),
           "case-sensitive upload report.txt: " + error, checks, failures);
    expect(readFile(root / "Report.txt") == "upper" &&
               readFile(root / "report.txt") == "lower",
           "case-variant names remain distinct on Linux", checks, failures);
#endif

    std::string listing;
    expect(client.list("LIST", "/", listing, error),
           "LIST root: " + error, checks, failures);
    expect(listing.find("upload.bin") != std::string::npos,
           "LIST contains upload.bin", checks, failures);
    expect(listing.find("中文 文件.bin") != std::string::npos,
           "LIST contains the UTF-8 name", checks, failures);
    std::string machineListing;
    expect(client.list("MLSD", "/", machineListing, error),
           "MLSD root: " + error, checks, failures);
    expect(machineListing.find("type=file;") != std::string::npos &&
               machineListing.find("size=") != std::string::npos,
           "MLSD contains type and size facts", checks, failures);
    std::string namesListing;
    expect(client.list("NLST", "/", namesListing, error),
           "NLST root: " + error, checks, failures);
    expect(namesListing.find("upload.bin") != std::string::npos &&
               namesListing.find("drwx") == std::string::npos,
           "NLST contains names only", checks, failures);

    expect(client.command("MKD /dir", 257, error), "MKD", checks, failures);
    expect(client.command("CWD /dir", 250, error), "CWD", checks, failures);
    expect(client.commandText("PWD", 257, text, error) &&
               text.find("/dir") != std::string::npos,
           "PWD reflects CWD", checks, failures);
    expect(client.command("CDUP", 250, error), "CDUP", checks, failures);
    expect(client.command("RNFR /upload.bin", 350, error), "RNFR", checks,
           failures);
    expect(client.command("RNTO /renamed.bin", 250, error), "RNTO", checks,
           failures);
    expect(fs::exists(root / "renamed.bin"), "RNTO renamed the file", checks,
           failures);
    expect(client.command("DELE /renamed.bin", 250, error), "DELE", checks,
           failures);
    expect(!fs::exists(root / "renamed.bin"), "DELE removed the file", checks,
           failures);
    expect(client.command("RMD /dir", 250, error), "RMD", checks, failures);

    fs::create_directories(root / ".landrop-parts");
    {
        std::ofstream secret(root / ".landrop-parts" / "secret.txt",
                             std::ios::binary);
        secret << "cache-only";
    }
    std::string hiddenListing;
    expect(client.list("LIST", "/", hiddenListing, error),
           "LIST after cache directory: " + error, checks, failures);
    expect(hiddenListing.find(".landrop-parts") == std::string::npos,
           "LIST hides .landrop-parts", checks, failures);
    expect(client.command("CWD /.landrop-parts", 550, error),
           "cache directory is inaccessible over FTP", checks, failures);
#ifndef _WIN32
    // Case-insensitive POSIX mounts (for example a userspace FUSE mount)
    // resolve these spellings to the same directory. Reserve them on every
    // platform so the cache cannot be reached through an alias.
    fs::create_directories(root / ".LANDROP-PARTS");
    {
        std::ofstream secret(root / ".LANDROP-PARTS" / "secret.txt",
                             std::ios::binary);
        secret << "case-cache-only";
    }
    std::string aliasListing;
    expect(client.list("LIST", "/", aliasListing, error) &&
               aliasListing.find(".LANDROP-PARTS") == std::string::npos,
           "LIST hides the case-variant cache directory on Linux", checks,
           failures);
    expect(client.command("CWD /.LANDROP-PARTS", 550, error),
           "case-variant cache directory is inaccessible on Linux", checks,
           failures);
    expect(!client.uploadFile("/.Landrop-Parts/alias-escape.txt", "escape",
                              0, error),
           "case-variant cache directory rejects STOR on Linux", checks,
           failures);
    expect(!fs::exists(root / ".LANDROP-PARTS" / "alias-escape.txt"),
           "case-variant cache directory did not create a file", checks,
           failures);
#endif
#ifdef _WIN32
    // NTFS is case-insensitive: without folding, /.LANDROP-PARTS resolves to
    // the protected cache directory and exposes its contents. A dedicated
    // session keeps data-connection timeouts from affecting the main client.
    {
        FtpClient aliasClient;
        std::string aliasError;
        const bool aliasConnected =
            aliasClient.connectTo(port, aliasError) &&
            aliasClient.login(aliasError);
        expect(aliasConnected,
               "cache-alias client connects: " + aliasError, checks,
               failures);
        if (aliasConnected) {
            expect(aliasClient.command("CWD /.LANDROP-PARTS", 550,
                                       aliasError),
                   "case variant of the cache directory is rejected", checks,
                   failures);
            expect(aliasClient.command("CWD /", 250, aliasError),
                   "CWD / after rejected cache aliases", checks, failures);
            std::string aliasDownload;
            expect(!aliasClient.downloadFile("/.LANDROP-PARTS/secret.txt",
                                             aliasDownload, 0, aliasError),
                   "cache file cannot be downloaded through a case alias",
                   checks, failures);
            std::string aliasUploadError;
            expect(!aliasClient.uploadFile("/.Landrop-Parts/alias-escape.txt",
                                           "escape", 0, aliasUploadError),
                   "cache directory alias rejects STOR", checks, failures);
            expect(!fs::exists(root / ".landrop-parts" / "alias-escape.txt"),
                   "cache directory alias did not create a file", checks,
                   failures);
            expect(aliasClient.quit(aliasError), "cache-alias QUIT", checks,
                   failures);
        }
    }
#endif

    const std::string escapeName =
        "landrop-ftp-escape-" + randomHex(8) + ".txt";
    expect(client.command("STOR /../" + escapeName, 550, error),
           "parent traversal is rejected", checks, failures);
    expect(!fs::exists(root.parent_path() / escapeName),
           "traversal did not write outside the FTP root", checks, failures);

#ifndef _WIN32
    fs::create_directory_symlink(outside, root / "outside-link", cleanupError);
    if (!cleanupError) {
        expect(client.command("STOR /outside-link/escape.txt", 550, error),
               "symlink escape is rejected", checks, failures);
        expect(!fs::exists(outside / "escape.txt"),
               "symlink escape did not write outside the FTP root", checks,
               failures);
    }
#endif

    // Active mode: the client listens and the server connects back.
    uint16_t activePort = 0;
    std::unique_ptr<Socket> activeListener =
        Socket::createListener(0, activePort, error);
    expect(activeListener != nullptr,
           "active-mode listener: " + error, checks, failures);
    if (activeListener) {
        const uint16_t high = static_cast<uint16_t>(activePort / 256);
        const uint16_t low = static_cast<uint16_t>(activePort % 256);
        const std::string portCommand =
            "PORT 127,0,0,1," + std::to_string(high) + "," +
            std::to_string(low);
        expect(client.command(portCommand, 200, error), "PORT", checks,
               failures);
        expect(client.command("RETR /resume.bin", 150, error),
               "active RETR 150", checks, failures);
        bool timedOut = false;
        bool aborted = false;
        std::unique_ptr<Socket> activeData = activeListener->acceptConnection(
            5000, nullptr, timedOut, aborted, error);
        expect(activeData != nullptr, "active data connection accepted",
               checks, failures);
        if (activeData) {
            std::string activeBytes;
            char buffer[65536];
            for (;;) {
                std::size_t received = 0;
                const Socket::RecvStatus status = activeData->recvSome(
                    buffer, sizeof(buffer), received, 30000, nullptr, error);
                if (status == Socket::RecvStatus::Data) {
                    activeBytes.append(buffer, received);
                    continue;
                }
                if (status == Socket::RecvStatus::Closed) {
                    break;
                }
                error = status == Socket::RecvStatus::Timeout
                            ? "active data timeout"
                            : "active data read failed";
                break;
            }
            activeData.reset();
            expect(activeBytes == payload, "active RETR bytes match", checks,
                   failures);
            expect(client.expectReply(226, error), "active RETR 226", checks,
                   failures);
        }
    }

    // Concurrent sessions.
    const std::string concurrentA = patternData(2 * 1024 * 1024, 11);
    const std::string concurrentB = patternData(2 * 1024 * 1024, 22);
    bool concurrentOkA = false;
    bool concurrentOkB = false;
    std::string concurrentErrorA;
    std::string concurrentErrorB;
    std::thread threadA([&]() {
        FtpClient concurrent;
        if (concurrent.connectTo(port, concurrentErrorA) &&
            concurrent.login(concurrentErrorA)) {
            concurrentOkA = concurrent.uploadFile("/concurrent-a.bin",
                                                  concurrentA, 0,
                                                  concurrentErrorA);
        }
    });
    std::thread threadB([&]() {
        FtpClient concurrent;
        if (concurrent.connectTo(port, concurrentErrorB) &&
            concurrent.login(concurrentErrorB)) {
            concurrentOkB = concurrent.uploadFile("/concurrent-b.bin",
                                                  concurrentB, 0,
                                                  concurrentErrorB);
        }
    });
    threadA.join();
    threadB.join();
    expect(concurrentOkA, "concurrent upload A: " + concurrentErrorA, checks,
           failures);
    expect(concurrentOkB, "concurrent upload B: " + concurrentErrorB, checks,
           failures);
    expect(readFile(root / "concurrent-a.bin") == concurrentA,
           "concurrent upload A content", checks, failures);
    expect(readFile(root / "concurrent-b.bin") == concurrentB,
           "concurrent upload B content", checks, failures);

    // A throughput sample.  This is informational; correctness is asserted by
    // the byte comparisons above.
    const std::string large = patternData(32 * 1024 * 1024, 99);
    const auto uploadStart = std::chrono::steady_clock::now();
    expect(client.uploadFile("/throughput.bin", large, 0, error),
           "32 MiB throughput upload: " + error, checks, failures);
    const double uploadSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                      uploadStart)
            .count();
    const auto downloadStart = std::chrono::steady_clock::now();
    std::string largeBack;
    expect(client.downloadFile("/throughput.bin", largeBack, 0, error),
           "32 MiB throughput download: " + error, checks, failures);
    const double downloadSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                      downloadStart)
            .count();
    expect(largeBack == large, "32 MiB round trip matches", checks, failures);
    if (uploadSeconds > 0.0 && downloadSeconds > 0.0) {
        std::cout << "FTP throughput: upload "
                  << (large.size() / uploadSeconds / (1024.0 * 1024.0))
                  << " MiB/s, download "
                  << (large.size() / downloadSeconds / (1024.0 * 1024.0))
                  << " MiB/s\n";
    }

    expect(client.abortWithCommand("/throughput.bin", error),
           "ABOR is handled while the data connection is blocked: " + error,
           checks, failures);
#ifndef _WIN32
    // A client that drops the data connection mid-download makes the server
    // write to a reset socket. On Linux the sendfile() path must not deliver
    // SIGPIPE to the process; the session should report 426 and stay usable.
    // The race depends on whether the server is inside sendfile() when the
    // reset arrives, so repeat it enough times to cover both timings. This
    // also verifies that ABOR state does not leak into the next transfer.
    bool abortsHandled = true;
    for (int attempt = 0; attempt < 20 && abortsHandled; ++attempt) {
        abortsHandled = client.abortDownload("/throughput.bin", error);
    }
    expect(abortsHandled,
           "repeated aborted downloads are handled and the server survives: " +
               error,
           checks, failures);
#endif

    // Anonymous writing follows the existing "allow other devices to send
    // files" switch, while downloads remain available in read-only mode.
    controller.setAllowIncoming(false);
    expect(client.command("STOR /write-denied.txt", 550, error),
           "anonymous STOR is denied when receiving is off", checks,
           failures);
    expect(!fs::exists(root / "write-denied.txt"),
           "denied STOR created no file", checks, failures);
    expect(client.command("MKD /write-denied-dir", 550, error),
           "anonymous MKD is denied when receiving is off", checks,
           failures);
    std::string readableWhileClosed;
    expect(client.downloadFile("/throughput.bin", readableWhileClosed, 0,
                               error) &&
               readableWhileClosed == large,
           "anonymous download still works when receiving is off: " + error,
           checks, failures);
    controller.setAllowIncoming(true);
    expect(client.uploadFile("/write-enabled.txt", "ok", 0, error),
           "anonymous STOR works again after receiving is re-enabled: " +
               error,
           checks, failures);
    expect(readFile(root / "write-enabled.txt") == "ok",
           "re-enabled STOR content matches", checks, failures);

    // A transfer longer than the control idle timeout is activity. The
    // connection may only close after a genuine idle period following the
    // transfer, not because the transfer itself outlived the timeout.
    {
        const fs::path idleRoot = root / "idle-root";
        fs::create_directories(idleRoot);
        CoreState idleState;
        idleState.setAllowIncoming(true);
        FtpServerOptions idleOptions;
        idleOptions.port = 0;
        idleOptions.root = idleRoot;
        idleOptions.idleTimeoutMs = 5000;
        FtpServer idleServer(idleState, idleOptions);
        std::string idleError;
        expect(idleServer.start(idleError),
               "idle-timeout FTP starts: " + idleError, checks, failures);
        if (idleServer.running()) {
            FtpClient idleClient;
            const bool idleConnected =
                idleClient.connectTo(idleServer.port(), idleError) &&
                idleClient.login(idleError);
            expect(idleConnected,
                   "idle-timeout client connects: " + idleError, checks,
                   failures);
            if (idleConnected) {
                const std::string idlePayload =
                    patternData(32 * 1024 * 1024, 0x778899aau);
                expect(idleClient.uploadFile("/slow.bin", idlePayload, 0,
                                             idleError),
                       "idle-timeout upload: " + idleError, checks,
                       failures);
                std::string slowDownload;
                expect(idleClient.downloadWithStall("/slow.bin", slowDownload,
                                                    6000, idleError),
                       "stalled download completes: " + idleError, checks,
                       failures);
                expect(slowDownload == idlePayload,
                       "stalled download content matches", checks, failures);
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(1500));
                expect(idleClient.command("NOOP", 200, idleError),
                       "control connection survives a long download: " +
                           idleError,
                       checks, failures);
            }
            idleServer.stop();
        }
    }

    // Exercise the buffered read()/send() path used when sendfile() is not
    // available (for example on some network filesystems), including ABOR
    // while the data socket is blocked.
    {
        const fs::path fallbackRoot = root / "fallback-root";
        fs::create_directories(fallbackRoot);
        std::error_code copyError;
        const bool copied = fs::copy_file(
            root / "throughput.bin", fallbackRoot / "large.bin",
            fs::copy_options::overwrite_existing, copyError);
        expect(copied, "fallback test file copy: " + copyError.message(),
               checks, failures);
        if (copied) {
            CoreState fallbackState;
            fallbackState.setAllowIncoming(true);
            FtpServerOptions fallbackOptions;
            fallbackOptions.port = 0;
            fallbackOptions.root = fallbackRoot;
            fallbackOptions.useSendfile = false;
            FtpServer fallbackServer(fallbackState, fallbackOptions);
            std::string fallbackError;
            const bool fallbackStarted =
                fallbackServer.start(fallbackError);
            expect(fallbackStarted,
                   "buffered-fallback FTP starts: " + fallbackError, checks,
                   failures);
            if (fallbackStarted) {
                FtpClient fallbackClient;
                const bool fallbackConnected =
                    fallbackClient.connectTo(fallbackServer.port(),
                                             fallbackError) &&
                    fallbackClient.login(fallbackError);
                expect(fallbackConnected,
                       "buffered-fallback client connects: " + fallbackError,
                       checks, failures);
                if (fallbackConnected) {
                    std::string fallbackDownload;
                    expect(fallbackClient.downloadFile("/large.bin",
                                                       fallbackDownload, 0,
                                                       fallbackError) &&
                               fallbackDownload == large,
                           "buffered fallback download matches: " +
                               fallbackError,
                           checks, failures);
#ifndef _WIN32
                    expect(fallbackClient.abortWithCommand(
                               "/large.bin", fallbackError),
                           "ABOR during buffered fallback is prompt: " +
                               fallbackError,
                           checks, failures);
#endif
                    expect(fallbackClient.quit(fallbackError),
                           "buffered-fallback QUIT", checks, failures);
                }
                fallbackServer.stop();
            }
        }
    }

    // A directory larger than the configured listing bound is refused
    // instead of being collected without limit.
    {
        const fs::path limitRoot = root / "limit-root";
        fs::create_directories(limitRoot);
        for (int i = 0; i < 5; ++i) {
            std::ofstream file(
                limitRoot / pathFromUtf8("file" + std::to_string(i) + ".txt"),
                std::ios::binary);
            file << "x";
        }
        CoreState limitState;
        FtpServerOptions limitOptions;
        limitOptions.port = 0;
        limitOptions.root = limitRoot;
        limitOptions.maxListingEntries = 3;
        FtpServer limitServer(limitState, limitOptions);
        std::string limitError;
        const bool limitStarted = limitServer.start(limitError);
        expect(limitStarted, "listing-limit FTP starts: " + limitError,
               checks, failures);
        if (limitStarted) {
            FtpClient limitClient;
            const bool limitConnected =
                limitClient.connectTo(limitServer.port(), limitError) &&
                limitClient.login(limitError);
            expect(limitConnected,
                   "listing-limit client connects: " + limitError, checks,
                   failures);
            if (limitConnected) {
                expect(limitClient.command("LIST /", 425, limitError),
                       "LIST without a data connection is rejected before "
                       "scanning",
                       checks, failures);
                std::string limitListing;
                expect(!limitClient.list("LIST", "/", limitListing,
                                         limitError),
                       "oversized directory listing is refused", checks,
                       failures);
                expect(limitClient.quit(limitError),
                       "listing-limit QUIT", checks, failures);
            }
            limitServer.stop();
        }
    }

    expect(client.quit(error), "QUIT", checks, failures);
    controller.stop();
    expect(!controller.running(), "controller stopped", checks, failures);
    expect(controller.ftpPort() == 0, "FTP port cleared on stop", checks,
           failures);
    expect(!controller.snapshot().ftpListening,
           "snapshot reports FTP stopped", checks, failures);

    {
        Socket probe;
        std::string connectError;
        const bool reconnected = probe.connectTo("127.0.0.1", port, 1000,
                                                 nullptr, connectError);
        expect(!reconnected, "FTP port is closed after stop", checks,
               failures);
    }

    // Configured credentials reject the wrong password and accept the right
    // one on the same control connection.
    const fs::path authRoot =
        root / "auth-root";
    fs::create_directories(authRoot);
    AppController authController;
    ControllerOptions authOptions;
    authOptions.receiveDirectory = authRoot;
    authOptions.ftpRoot = authRoot;
    authOptions.enableFtp = true;
    authOptions.ftpPort = 0;
    authOptions.enableDiscovery = false;
    authOptions.listenPort = 0;
    authOptions.ftpUsername = "alice";
    authOptions.ftpPassword = "s3cret";
    std::string authError;
    if (authController.start(authOptions, authError)) {
        FtpClient authClient;
        const bool authConnected =
            authClient.connectTo(authController.ftpPort(), authError);
        expect(authConnected, "auth FTP connects: " + authError, checks,
               failures);
        if (authConnected) {
            expect(authClient.command("USER alice", 331, authError),
                   "auth USER", checks, failures);
            expect(authClient.command("PASS wrong", 530, authError),
                   "wrong password is rejected", checks, failures);
            expect(authClient.command("PASS s3cret", 230, authError),
                   "correct password is accepted", checks, failures);
            expect(authClient.quit(authError), "auth QUIT", checks, failures);
        }
        authController.stop();
    } else {
        expect(false, "auth FTP controller starts: " + authError, checks,
               failures);
    }

    // Invalid credentials must keep FTP closed rather than fall back to
    // anonymous access.
    {
        AppController invalidController;
        ControllerOptions invalidOptions;
        invalidOptions.receiveDirectory = root / "invalid-inbox";
        invalidOptions.ftpRoot = root;
        invalidOptions.enableFtp = true;
        invalidOptions.ftpPort = 0;
        invalidOptions.enableDiscovery = false;
        invalidOptions.listenPort = 0;
        invalidOptions.ftpCredentialsInvalid = true;
        std::string invalidError;
        const bool invalidStarted =
            invalidController.start(invalidOptions, invalidError);
        expect(invalidStarted,
               "controller starts with invalid FTP credentials: " +
                   invalidError,
               checks, failures);
        expect(!invalidController.snapshot().ftpListening,
               "FTP does not start with invalid credentials", checks,
               failures);
        expect(invalidError.find("FTP 配置") != std::string::npos,
               "invalid FTP credentials are reported", checks, failures);
        invalidController.stop();
    }

    // With no explicit ftp_root, the FTP root follows the receive directory
    // even after the user changes it at runtime.
    {
        AppController dynamicController;
        ControllerOptions dynamicOptions;
        dynamicOptions.receiveDirectory = root / "dynamic-one";
        dynamicOptions.enableFtp = true;
        dynamicOptions.ftpPort = 0;
        dynamicOptions.enableDiscovery = false;
        dynamicOptions.listenPort = 0;
        std::string dynamicError;
        if (dynamicController.start(dynamicOptions, dynamicError)) {
            FtpClient dynamicClient;
            const bool dynamicConnected = dynamicClient.connectTo(
                dynamicController.ftpPort(), dynamicError);
            expect(dynamicConnected,
                   "dynamic-root FTP connects: " + dynamicError, checks,
                   failures);
            if (dynamicConnected &&
                dynamicClient.login(dynamicError)) {
                expect(dynamicClient.uploadFile("/one.txt", "one", 0,
                                                dynamicError),
                       "dynamic root upload one: " + dynamicError, checks,
                       failures);
                expect(readFile(root / "dynamic-one" / "one.txt") == "one",
                       "FTP root follows the initial receive directory",
                       checks, failures);
                std::string changeError;
                const bool changed = dynamicController.setReceiveDirectory(
                    root / "dynamic-two", changeError);
                expect(changed, "dynamic receive-directory change: " +
                                    changeError,
                       checks, failures);
                expect(dynamicClient.uploadFile("/two.txt", "two", 0,
                                                dynamicError),
                       "dynamic root upload two: " + dynamicError, checks,
                       failures);
                expect(readFile(root / "dynamic-two" / "two.txt") == "two",
                       "FTP root follows the updated receive directory",
                       checks, failures);
                expect(dynamicClient.quit(dynamicError),
                       "dynamic root QUIT", checks, failures);
            }
            dynamicController.stop();
        } else {
            expect(false, "dynamic-root controller starts: " + dynamicError,
                   checks, failures);
        }
    }

    // If the configured port is occupied, the server walks forward to the
    // next free port and keeps serving.
    {
        uint16_t occupiedPort = 0;
        std::string blockerError;
        std::unique_ptr<Socket> blocker =
            Socket::createListener(0, occupiedPort, blockerError);
        expect(blocker != nullptr,
               "port-scan blocker listens: " + blockerError, checks,
               failures);
        if (blocker && occupiedPort < 65535) {
            AppController scanController;
            ControllerOptions scanOptions;
            scanOptions.receiveDirectory = root / "scan-inbox";
            scanOptions.ftpRoot = root;
            scanOptions.enableFtp = true;
            scanOptions.ftpPort = occupiedPort;
            scanOptions.enableDiscovery = false;
            scanOptions.listenPort = 0;
            std::string scanError;
            const bool scanStarted =
                scanController.start(scanOptions, scanError);
            expect(scanStarted,
                   "FTP starts on the next free port: " + scanError, checks,
                   failures);
            if (scanStarted) {
                const uint16_t chosen = scanController.ftpPort();
                expect(chosen > occupiedPort,
                       "FTP port scan walks forward", checks, failures);
                FtpClient scanClient;
                const bool scanConnected =
                    scanClient.connectTo(chosen, scanError) &&
                    scanClient.login(scanError);
                expect(scanConnected,
                       "FTP scan port accepts connections: " + scanError,
                       checks, failures);
                if (scanConnected) {
                    expect(scanClient.uploadFile("/scan.txt", "scan", 0,
                                                 scanError),
                           "FTP scan port accepts an upload: " + scanError,
                           checks, failures);
                    expect(scanClient.quit(scanError), "scan QUIT", checks,
                           failures);
                }
                scanController.stop();
            }
        }
    }

#ifndef _WIN32
    // Under a normal user account Linux refuses to bind ports below 1024.
    // The server must not scan into 22/23/...; it falls back to the normal
    // unprivileged range and records why.
    if (::geteuid() != 0) {
        uint16_t lowProbePort = 0;
        int lowProbeCode = 0;
        std::string lowProbeError;
        std::unique_ptr<Socket> lowProbe = Socket::createListener(
            21, lowProbePort, lowProbeError, &lowProbeCode);
        if (!lowProbe) {
            AppController lowController;
            ControllerOptions lowOptions;
            lowOptions.receiveDirectory = root / "low-inbox";
            lowOptions.ftpRoot = root;
            lowOptions.enableFtp = true;
            lowOptions.ftpPort = 21;
            lowOptions.enableDiscovery = false;
            lowOptions.listenPort = 0;
            lowOptions.logFilePath = root / "low-port.log";
            std::string lowError;
            const bool lowStarted =
                lowController.start(lowOptions, lowError);
            expect(lowStarted,
                   "privileged FTP port falls back: " + lowError, checks,
                   failures);
            if (lowStarted) {
                expect(lowController.ftpPort() >= kDefaultFtpPort,
                       "fallback uses an unprivileged port", checks,
                       failures);
                expect(readFile(lowOptions.logFilePath)
                               .find("已自动改用端口") != std::string::npos,
                       "port fallback is recorded in the log", checks,
                       failures);
                lowController.stop();
            }
        }
    }
#endif

    {
        // A pre-portable per-user settings file may carry an explicit
        // allow_incoming=0 from an older build. The first portable run must
        // start with the new default (receiving enabled) instead of migrating
        // that opt-out; the portable file is authoritative afterwards.
        const fs::path settingsRoot =
            fs::temp_directory_path() /
            pathFromUtf8("landrop-settings-" + randomHex(8));
        const fs::path primary = settingsRoot / "settings.ini";
        const fs::path legacy = settingsRoot / "legacy" / "settings.ini";
        std::error_code settingsError;
        fs::create_directories(legacy.parent_path(), settingsError);
        {
            std::ofstream out(legacy, std::ios::binary);
            out << "# LanDrop settings\n";
            out << "receive_dir="
                << genericPathToUtf8(settingsRoot / "legacy-inbox") << "\n";
            out << "allow_incoming=0\n";
        }
        const fs::path defaultInbox = settingsRoot / "default-inbox";
        const AppSettings migrated =
            SettingsStore::loadFrom(primary, legacy, defaultInbox);
        expect(migrated.allowIncoming,
               "first portable run enables receiving despite a legacy opt-out",
               checks, failures);
        expect(genericPathToUtf8(migrated.receiveDirectory) ==
                   genericPathToUtf8(settingsRoot / "legacy-inbox"),
               "legacy receive directory is still migrated", checks,
               failures);
        expect(fs::is_regular_file(primary, settingsError),
               "migration writes the portable settings file", checks,
               failures);

        AppSettings optOut = migrated;
        optOut.allowIncoming = false;
        std::string saveError;
        const bool savedOut = SettingsStore::saveTo(primary, optOut, saveError);
        expect(savedOut, "portable opt-out save: " + saveError, checks,
               failures);
        const AppSettings reloaded =
            SettingsStore::loadFrom(primary, legacy, defaultInbox);
        expect(!reloaded.allowIncoming,
               "portable opt-out is honored on later starts", checks,
               failures);

        // A legacy file with an unrepresentable password must not be
        // migrated into a portable file that allows an empty password.
        const fs::path invalidLegacyRoot = settingsRoot / "invalid-legacy";
        const fs::path invalidPrimary =
            invalidLegacyRoot / "settings.ini";
        const fs::path invalidLegacy =
            invalidLegacyRoot / "old" / "settings.ini";
        fs::create_directories(invalidLegacy.parent_path(), settingsError);
        {
            std::ofstream out(invalidLegacy, std::ios::binary);
            out << "ftp_user=alice\n";
            out << "ftp_password=";
            out.put(static_cast<char>(0xff));
            out << "\n";
        }
        const AppSettings invalidMigrated = SettingsStore::loadFrom(
            invalidPrimary, invalidLegacy, defaultInbox);
        expect(invalidMigrated.ftpCredentialsInvalid,
               "invalid legacy credentials fail closed", checks, failures);
        expect(!fs::exists(invalidPrimary),
               "invalid legacy credentials are not migrated", checks,
               failures);
        fs::remove_all(settingsRoot, settingsError);
    }

    {
        auto readEnvironment = [](const char* name) {
            const char* value = std::getenv(name);
            return value != nullptr ? std::string(value) : std::string();
        };
        auto setEnvironment = [](const char* name, const std::string& value) {
#ifdef _WIN32
            _putenv_s(name, value.c_str());
#else
            setenv(name, value.c_str(), 1);
#endif
        };
        auto unsetEnvironment = [](const char* name) {
#ifdef _WIN32
            _putenv_s(name, "");
#else
            unsetenv(name);
#endif
        };
        const bool hadConfigOverride =
            std::getenv("LANDROP_CONFIG_DIR") != nullptr;
        const std::string previousConfig =
            readEnvironment("LANDROP_CONFIG_DIR");
#ifndef _WIN32
        const bool hadXdgOverride = std::getenv("XDG_CONFIG_HOME") != nullptr;
        const std::string previousXdg = readEnvironment("XDG_CONFIG_HOME");
#endif
        const fs::path configRoot =
            fs::temp_directory_path() /
            pathFromUtf8("landrop-ftp-config-" + randomHex(8));
        std::error_code configError;
        fs::remove_all(configRoot, configError);
        setEnvironment("LANDROP_CONFIG_DIR", genericPathToUtf8(configRoot));
#ifndef _WIN32
        // Isolate the legacy per-user migration path so this is a true
        // first-run test, not a migration of the developer's settings.
        setEnvironment("XDG_CONFIG_HOME",
                       genericPathToUtf8(configRoot / "xdg"));
#endif

        // On Windows userConfigDirectory() is the real %APPDATA%\LanDrop,
        // which cannot be redirected. Only assert first-run defaults when no
        // legacy settings file would be migrated from there.
        const fs::path legacySettings =
            platform::userConfigDirectory() / pathFromUtf8("settings.ini");
        std::error_code legacyError;
        const bool legacyPresent =
            fs::is_regular_file(legacySettings, legacyError);
        if (!legacyPresent) {
            // First run: no settings file -> defaults (FTP port 2121) are
            // generated in the configuration directory.
            const AppSettings firstRun = SettingsStore::load();
            const fs::path settingsPath = SettingsStore::settingsPath();
            expect(firstRun.ftpPort == kDefaultFtpPort,
                   "first run defaults the FTP port to 2121", checks,
                   failures);
            expect(fs::is_regular_file(settingsPath, configError),
                   "first run creates settings.ini", checks, failures);
            expect(readFile(settingsPath).find("ftp_port=2121") !=
                       std::string::npos,
                   "generated settings.ini contains ftp_port=2121", checks,
                   failures);
        }

        // Existing settings file: use it as-is and do not rewrite it.
        AppSettings saved;
        saved.receiveDirectory = configRoot / "inbox";
        saved.ftpRoot = configRoot / "ftp-root";
        saved.ftpPort = 2323;
        saved.ftpUsername = "alice";
        saved.ftpPassword = "s3cret";
        std::string settingsError;
        const bool savedOk = SettingsStore::save(saved, settingsError);
        expect(savedOk, "FTP settings save: " + settingsError, checks,
               failures);
        if (savedOk) {
            const fs::path settingsPath = SettingsStore::settingsPath();
            const std::string beforeLoad = readFile(settingsPath);
            const AppSettings loaded = SettingsStore::load();
            expect(loaded.ftpPort == 2323, "FTP port round-trips", checks,
                   failures);
            expect(genericPathToUtf8(loaded.ftpRoot) ==
                       genericPathToUtf8(saved.ftpRoot),
                   "FTP root round-trips", checks, failures);
            expect(loaded.ftpUsername == "alice" &&
                       loaded.ftpPassword == "s3cret",
                   "FTP credentials round-trip", checks, failures);
            expect(readFile(settingsPath) == beforeLoad,
                   "existing settings.ini is used without being rewritten",
                   checks, failures);
#ifndef _WIN32
            struct stat settingsInfo {};
            expect(::stat(settingsPath.c_str(), &settingsInfo) == 0 &&
                       (settingsInfo.st_mode & 0777) == 0600,
                   "settings.ini with credentials is private", checks,
                   failures);
#endif
        }

        // A credential line that cannot be represented must not silently
        // degrade into anonymous or empty-password access.
        const fs::path invalidSettings = configRoot / "invalid.ini";
        {
            std::ofstream out(invalidSettings, std::ios::binary);
            out << "receive_dir=" << genericPathToUtf8(configRoot / "inbox")
                << "\n";
            out << "ftp_user=alice\n";
            out << "ftp_password=";
            out.put(static_cast<char>(0xff));
            out << "\n";
        }
        const AppSettings invalid = SettingsStore::loadFrom(
            invalidSettings, invalidSettings, configRoot / "inbox");
        expect(invalid.ftpCredentialsInvalid,
               "invalid FTP credentials fail closed", checks, failures);
        const fs::path passwordOnly = configRoot / "password-only.ini";
        {
            std::ofstream out(passwordOnly, std::ios::binary);
            out << "receive_dir=" << genericPathToUtf8(configRoot / "inbox")
                << "\n";
            out << "ftp_password=secret\n";
        }
        const AppSettings passwordOnlySettings = SettingsStore::loadFrom(
            passwordOnly, passwordOnly, configRoot / "inbox");
        expect(passwordOnlySettings.ftpCredentialsInvalid,
               "a password without a username fails closed", checks,
               failures);
        AppSettings passwordOnlySave = saved;
        passwordOnlySave.ftpUsername.clear();
        std::string passwordOnlyError;
        expect(!SettingsStore::saveTo(configRoot / "password-only-save.ini",
                                      passwordOnlySave, passwordOnlyError),
               "saving a password without a username is rejected", checks,
               failures);
        AppSettings tooLong = saved;
        tooLong.ftpPassword.assign(257, 'x');
        std::string tooLongError;
        const fs::path tooLongPath = configRoot / "too-long.ini";
        expect(!SettingsStore::saveTo(tooLongPath, tooLong, tooLongError),
               "oversized FTP password is rejected on save", checks,
               failures);

        const fs::path largeSettings = configRoot / "large.ini";
        {
            std::ofstream out(largeSettings, std::ios::binary);
            out << "# padding\n";
            out << std::string(70 * 1024, 'x') << "\n";
        }
        const AppSettings large = SettingsStore::loadFrom(
            largeSettings, largeSettings, configRoot / "inbox");
        expect(large.ftpCredentialsInvalid,
               "oversized settings fail closed for FTP", checks, failures);
#ifndef _WIN32
        if (::geteuid() != 0) {
            const fs::path unreadable = configRoot / "unreadable.ini";
            {
                std::ofstream out(unreadable, std::ios::binary);
                out << "ftp_user=alice\nftp_password=secret\n";
            }
            std::error_code permissionError;
            fs::permissions(unreadable, fs::perms::none,
                            fs::perm_options::replace, permissionError);
            if (!permissionError) {
                const AppSettings denied = SettingsStore::loadFrom(
                    unreadable, unreadable, configRoot / "inbox");
                expect(denied.ftpCredentialsInvalid,
                       "unreadable settings fail closed for FTP", checks,
                       failures);
            }
        }
#endif
        if (hadConfigOverride) {
            setEnvironment("LANDROP_CONFIG_DIR", previousConfig);
        } else {
            unsetEnvironment("LANDROP_CONFIG_DIR");
        }
#ifndef _WIN32
        if (hadXdgOverride) {
            setEnvironment("XDG_CONFIG_HOME", previousXdg);
        } else {
            unsetEnvironment("XDG_CONFIG_HOME");
        }
#endif
        fs::remove_all(configRoot, cleanupError);
    }

    fs::remove_all(root, cleanupError);
    fs::remove_all(outside, cleanupError);
}

}  // namespace landrop_test
