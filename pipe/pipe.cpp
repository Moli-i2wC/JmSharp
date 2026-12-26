#include "pipe/pipe.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

#ifdef _WIN32
#  include <windows.h>
#else
#  include <ctime>
#  include <sys/socket.h>
#  include <sys/un.h>
#  include <unistd.h>
#endif

namespace jms {
namespace pipe {
namespace {

constexpr char kMagic[4] = {'J', 'M', 'P', '1'};
constexpr size_t kHeaderSize = 16;
constexpr uint32_t kMaxPayload = 64u * 1024u * 1024u;

inline void put_u32(std::string& b, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
inline uint32_t get_u32(const char* p) {
    return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24);
}

std::string sanitize(const std::string& name) {
    std::string out;
    for (char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')
            out += c;
        else
            out += '_';
    }
    return out.empty() ? std::string("lsp") : out;
}

#ifdef _WIN32
std::wstring pipe_path(const std::string& name) {
    const std::string ascii = "\\\\.\\pipe\\jms-" + sanitize(name);
    std::wstring w;
    for (char c : ascii) w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    return w;
}
#else
std::string socket_path(const std::string& name) {
    const char* tmp = std::getenv("TMPDIR");
    std::string dir = (tmp && *tmp) ? tmp : "/tmp";
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    return dir + "/jms-" + sanitize(name) + ".sock";
}
#endif

} // namespace

std::string default_name() { return "lsp"; }

uint32_t checksum(const std::string& payload) {
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : payload) {
        c ^= b;
        for (int k = 0; k < 8; ++k)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

Channel::~Channel() { close(); }
Channel::Channel(Channel&& o) noexcept : handle_(o.handle_) { o.handle_ = -1; }
Channel& Channel::operator=(Channel&& o) noexcept {
    if (this != &o) { close(); handle_ = o.handle_; o.handle_ = -1; }
    return *this;
}
bool Channel::valid() const { return handle_ != -1; }

void Channel::close() {
    if (handle_ == -1) return;
#ifdef _WIN32
    HANDLE h = reinterpret_cast<HANDLE>(handle_);
    DisconnectNamedPipe(h);
    CloseHandle(h);
#else
    ::close(static_cast<int>(handle_));
#endif
    handle_ = -1;
}

bool Channel::read_exact(void* dst, size_t n, std::string* err) {
    auto* p = static_cast<char*>(dst);
    size_t got = 0;
    while (got < n) {
#ifdef _WIN32
        DWORD read = 0;
        if (!ReadFile(reinterpret_cast<HANDLE>(handle_), p + got,
                      static_cast<DWORD>(n - got), &read, nullptr) || read == 0) {
            if (err) *err = "pipe closed or read failed";
            return false;
        }
        got += read;
#else
        ssize_t r = ::recv(static_cast<int>(handle_), p + got, n - got, 0);
        if (r <= 0) {
            if (err) *err = "pipe closed or read failed";
            return false;
        }
        got += static_cast<size_t>(r);
#endif
    }
    return true;
}

bool Channel::send(uint32_t kind, const std::string& payload, std::string* err) {
    if (handle_ == -1) { if (err) *err = "invalid pipe channel"; return false; }
    if (payload.size() > kMaxPayload) {
        if (err) *err = "pipe payload too large";
        return false;
    }
    std::string frame;
    frame.reserve(kHeaderSize + payload.size());
    frame.append(kMagic, 4);
    put_u32(frame, kind);
    put_u32(frame, static_cast<uint32_t>(payload.size()));
    put_u32(frame, checksum(payload));
    frame.append(payload);
    size_t sent = 0;
    while (sent < frame.size()) {
#ifdef _WIN32
        DWORD wrote = 0;
        if (!WriteFile(reinterpret_cast<HANDLE>(handle_), frame.data() + sent,
                       static_cast<DWORD>(frame.size() - sent), &wrote, nullptr) ||
            wrote == 0) {
            if (err) *err = "pipe write failed";
            return false;
        }
        sent += wrote;
#else
        ssize_t w = ::send(static_cast<int>(handle_), frame.data() + sent,
                           frame.size() - sent, MSG_NOSIGNAL);
        if (w <= 0) {
            if (err) *err = "pipe write failed";
            return false;
        }
        sent += static_cast<size_t>(w);
#endif
    }
    return true;
}

bool Channel::recv(uint32_t& kind, std::string& payload, std::string* err) {
    char head[kHeaderSize];
    if (!read_exact(head, kHeaderSize, err)) return false;
    if (std::memcmp(head, kMagic, 4) != 0) {
        if (err) *err = "bad JMP1 magic";
        close();
        return false;
    }
    kind = get_u32(head + 4);
    const uint32_t size = get_u32(head + 8);
    const uint32_t want_crc = get_u32(head + 12);
    if (size > kMaxPayload) {
        if (err) *err = "pipe frame too large";
        close();
        return false;
    }
    payload.resize(size);
    if (size && !read_exact(&payload[0], size, err)) return false;
    if (checksum(payload) != want_crc) {
        if (err) *err = "pipe frame CRC32 mismatch";
        close();
        return false;
    }
    return true;
}

Server::~Server() { close(); }

bool Server::open(const std::string& name, std::string* err) {
    close();
    name_ = sanitize(name);
#ifdef _WIN32
    const std::wstring path = pipe_path(name_);
    HANDLE h = CreateNamedPipeW(path.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = "CreateNamedPipeW failed";
        return false;
    }
    handle_ = reinterpret_cast<intptr_t>(h);
    endpoint_ = "\\\\.\\pipe\\jms-" + name_;
    return true;
#else
    const std::string path = socket_path(name_);
    struct stat st;
    if (lstat(path.c_str(), &st) == 0 && S_ISSOCK(st.st_mode))
        ::unlink(path.c_str());
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { if (err) *err = "socket(AF_UNIX) failed"; return false; }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        if (err) *err = "pipe name too long";
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(fd, 16) != 0) {
        ::close(fd);
        if (err) *err = "cannot bind " + path;
        return false;
    }
    handle_ = fd;
    endpoint_ = path;
    return true;
#endif
}

Channel Server::accept(std::string* err) {
    if (handle_ == -1) {
        if (err) *err = "pipe server not open";
        return {};
    }
#ifdef _WIN32
    HANDLE h = reinterpret_cast<HANDLE>(handle_);
    if (!ConnectNamedPipe(h, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
        if (err) *err = "ConnectNamedPipe failed";
        return {};
    }
    handle_ = -1;
    return Channel(reinterpret_cast<intptr_t>(h));
#else
    int c = ::accept(static_cast<int>(handle_), nullptr, nullptr);
    if (c < 0) { if (err) *err = "accept failed"; return {}; }
    return Channel(c);
#endif
}

void Server::close() {
    if (handle_ == -1) return;
#ifdef _WIN32
    CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
    ::close(static_cast<int>(handle_));
    if (!endpoint_.empty()) ::unlink(endpoint_.c_str());
#endif
    handle_ = -1;
}

bool connect(const std::string& name, Channel& out, std::string* err) {
    const std::string safe = sanitize(name);
#ifdef _WIN32
    const std::wstring path = pipe_path(safe);
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 60; ++i) {
        h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                        0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_PIPE_BUSY || !WaitNamedPipeW(path.c_str(), 100))
            break;
    }
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = "cannot connect to " + std::string("\\\\.\\pipe\\jms-") + safe;
        return false;
    }
    out = Channel(reinterpret_cast<intptr_t>(h));
    return true;
#else
    const std::string path = socket_path(safe);
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { if (err) *err = "socket(AF_UNIX) failed"; return false; }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        if (err) *err = "pipe name too long";
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    for (int i = 0; i < 60; ++i) {
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            out = Channel(fd);
            return true;
        }
        struct timespec ts{0, 50000000L}; // 50 ms
        nanosleep(&ts, nullptr);
    }
    ::close(fd);
    if (err) *err = "cannot connect to " + path;
    return false;
#endif
}

} // namespace pipe
} // namespace jms
