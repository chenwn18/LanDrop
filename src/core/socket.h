#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#else
#include <sys/select.h>
#endif

namespace landrop {

class Socket {
public:
    Socket();
    ~Socket();
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept;
    Socket& operator=(Socket&& other) noexcept;

    bool connectTo(const std::string& host, uint16_t port, int timeoutMs,
                   const std::atomic<bool>* abort, std::string& error);
    bool sendAll(const void* data, std::size_t size, int timeoutMs,
                 const std::atomic<bool>* abort, std::string& error);
    // Sends two buffers as one logical stream. A frame header followed by its
    // payload goes out in a single syscall so the header is not emitted as a
    // standalone tiny segment.
    bool sendAllVectored(const void* first, std::size_t firstSize,
                         const void* second, std::size_t secondSize,
                         int timeoutMs, const std::atomic<bool>* abort,
                         std::string& error);
    bool recvAll(void* data, std::size_t size, int timeoutMs,
                 const std::atomic<bool>* abort, std::string& error);
    // Reads whatever is available, up to `capacity`, instead of insisting on
    // a fixed byte count.  Used by line-oriented protocols such as FTP where
    // a command may arrive in pieces and a timeout is not an error.
    enum class RecvStatus { Data, Closed, Timeout, Aborted, Error };
    RecvStatus recvSome(void* data, std::size_t capacity,
                        std::size_t& received, int timeoutMs,
                        const std::atomic<bool>* abort, std::string& error);
    // Sends a single available chunk.  A timeout means no bytes were sent and
    // the caller may retry, which lets protocols keep servicing their control
    // channel while a peer is not reading.
    enum class SendStatus { Data, Timeout, Aborted, Error };
    SendStatus sendSome(const void* data, std::size_t size, std::size_t& sent,
                        int timeoutMs, const std::atomic<bool>* abort,
                        std::string& error);
    bool waitReadable(int timeoutMs, const std::atomic<bool>* abort,
                      bool& aborted, std::string& error) const;
    bool waitWritable(int timeoutMs, const std::atomic<bool>* abort,
                      bool& aborted, std::string& error) const;
    // Wakes a blocking recv/send in another thread. Used to stop the receive
    // pipeline on cancellation or a local write error without waiting for the
    // inactivity timeout.
    void shutdownBoth();
    void close();
    bool valid() const;
    uint16_t localPort() const;
    const std::string& localAddress() const { return localAddress_; }
    const std::string& remoteAddress() const { return remoteAddress_; }

    // `errorCode` receives the native socket error when the listener cannot
    // be created (0 on success).  FTP uses it to distinguish "port already
    // in use" from "privileged port not permitted" without parsing localized
    // error text.
    static std::unique_ptr<Socket> createListener(uint16_t port,
                                                  uint16_t& boundPort,
                                                  std::string& error,
                                                  int* errorCode = nullptr);
    std::unique_ptr<Socket> acceptConnection(int timeoutMs,
                                             const std::atomic<bool>* abort,
                                             bool& timedOut,
                                             bool& aborted,
                                             std::string& error) const;

#ifdef _WIN32
    using Native = SOCKET;
    static constexpr Native kInvalidSocket = INVALID_SOCKET;
    explicit Socket(Native native);
#else
    using Native = int;
    static constexpr Native kInvalidSocket = -1;
    explicit Socket(Native native);
#endif

    Native native() const { return socket_; }

private:
    enum class WaitStatus { Ready, Timeout, Aborted, Error };

    WaitStatus waitSocket(int timeoutMs, bool forWrite,
                          const std::atomic<bool>* abort,
                          std::string& error) const;
    void configureConnectedSocket();
    static void setNonBlocking(Native socket);
    static void closeNative(Native socket);

    Native socket_;
    uint16_t localPort_;
    std::string localAddress_;
    std::string remoteAddress_;
};

}  // namespace landrop
