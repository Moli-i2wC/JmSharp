#pragma once
// ---------------------------------------------------------------------------
// JMS Pipe Layer -- self-developed cross-platform named-pipe IPC.
//
// Windows : Named Pipe  \\.\pipe\jms-<name>
// POSIX   : Unix domain socket  ${TMPDIR:-/tmp}/jms-<name>.sock
//
// Portal frame (JMP1, little-endian, fixed 16-byte header):
//   0  char[4] "JMP1"
//   4  u32      kind   (1 = LSP JSON-RPC, 2 = JLSF short file, 3 = ping, 4 = pong)
//   8  u32      size   payload byte length
//  12  u32      crc32  IEEE CRC32 over payload
//  16  u8[]     payload
//
// No TCP port, no HTTP proxy, no external dependency. Used by the LSP Layer to
// carry both standard LSP JSON-RPC messages and the compact JLSF binary file.
// ---------------------------------------------------------------------------
#include <cstdint>
#include <memory>
#include <string>

namespace jms {
namespace pipe {

enum Kind : uint32_t {
    kJsonRpc = 1,
    kJlsf    = 2,
    kPing    = 3,
    kPong    = 4,
};

std::string default_name();
uint32_t checksum(const std::string& payload);

class Channel {
public:
    Channel() = default;
    ~Channel();
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    Channel(Channel&&) noexcept;
    Channel& operator=(Channel&&) noexcept;

    bool valid() const;
    void close();
    bool send(uint32_t kind, const std::string& payload, std::string* err = nullptr);
    bool recv(uint32_t& kind, std::string& payload, std::string* err = nullptr);

private:
    friend class Server;
    friend bool connect(const std::string& name, Channel& out, std::string* err);
    explicit Channel(intptr_t handle) : handle_(handle) {}
    bool read_exact(void* dst, size_t n, std::string* err);
    intptr_t handle_ = -1; // HANDLE on Windows, fd on POSIX
};

class Server {
public:
    Server() = default;
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    bool open(const std::string& name, std::string* err = nullptr);
    Channel accept(std::string* err = nullptr);
    void close();
    const std::string& endpoint() const { return endpoint_; }
    const std::string& name() const { return name_; }

private:
    intptr_t handle_ = -1;
    std::string name_;
    std::string endpoint_;
};

// Connect to an existing named pipe / Unix socket.
bool connect(const std::string& name, Channel& out, std::string* err = nullptr);

} // namespace pipe
} // namespace jms
