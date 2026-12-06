#pragma once

#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <utility>

namespace db::net {

// Envuelve un descriptor de socket POSIX con propiedad exclusiva (RAII).
// No se puede copiar; solo mover. Se cierra automaticamente al destruirse.
class UniqueSocket {
public:
    UniqueSocket() noexcept = default;
    explicit UniqueSocket(int fd) noexcept : fd_(fd) {}

    ~UniqueSocket() { reset(); }

    UniqueSocket(const UniqueSocket&) = delete;
    UniqueSocket& operator=(const UniqueSocket&) = delete;

    UniqueSocket(UniqueSocket&& other) noexcept
        : fd_(std::exchange(other.fd_, -1)) {}

    UniqueSocket& operator=(UniqueSocket&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    int get() const noexcept { return fd_; }
    bool valid() const noexcept { return fd_ >= 0; }
    explicit operator bool() const noexcept { return valid(); }

    int release() noexcept { return std::exchange(fd_, -1); }

    void reset(int newFd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = newFd;
    }

    // Desbloquea lecturas/escrituras pendientes sin cerrar el descriptor.
    void shutdown(int how = SHUT_RDWR) const noexcept {
        if (fd_ >= 0) {
            ::shutdown(fd_, how);
        }
    }

private:
    int fd_ = -1;
};

// Par de descriptores RAII para tuberias de notificacion interna (self-pipe).
class UniquePipe {
public:
    UniquePipe() noexcept = default;
    ~UniquePipe() { close(); }

    UniquePipe(const UniquePipe&) = delete;
    UniquePipe& operator=(const UniquePipe&) = delete;

    bool open() noexcept {
        close();
        int fds[2] = {-1, -1};
        if (::pipe(fds) != 0) {
            return false;
        }
        readFd_ = fds[0];
        writeFd_ = fds[1];
        return true;
    }

    void close() noexcept {
        if (readFd_ >= 0) {
            ::close(readFd_);
            readFd_ = -1;
        }
        if (writeFd_ >= 0) {
            ::close(writeFd_);
            writeFd_ = -1;
        }
    }

    int readFd() const noexcept { return readFd_; }
    int writeFd() const noexcept { return writeFd_; }
    bool valid() const noexcept { return readFd_ >= 0 && writeFd_ >= 0; }

    void notify() const noexcept {
        if (writeFd_ >= 0) {
            const char byte = 1;
            ssize_t res = 0;
            do {
                res = ::write(writeFd_, &byte, 1);
            } while (res < 0 && errno == EINTR);
        }
    }

    void drain() const noexcept {
        if (readFd_ >= 0) {
            char buf[64];
            ssize_t res = 0;
            do {
                res = ::read(readFd_, buf, sizeof(buf));
            } while (res < 0 && errno == EINTR);
        }
    }

private:
    int readFd_ = -1;
    int writeFd_ = -1;
};

} // namespace db::net
