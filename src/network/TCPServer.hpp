#pragma once

#include "../execution_engine/SQLEngine.hpp"
#include "Protocol.hpp"
#include "ResponseFormatter.hpp"
#include "Socket.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace db::net {

// Frontera acordada entre red y motor.
using QueryHandler = std::function<db::sql::SQLResponse(const std::string&)>;

struct ServerConfig {
    std::string   host = "0.0.0.0";
    std::uint16_t port = kDefaultPort;
    std::size_t   maxClients = 64;
    bool          verbose = true;
};

class TCPServer {
public:
    explicit TCPServer(QueryHandler handler, ServerConfig config = {})
        : handler_(std::move(handler)), config_(std::move(config)) {}

    ~TCPServer() { stop(); }

    TCPServer(const TCPServer&) = delete;
    TCPServer& operator=(const TCPServer&) = delete;

    bool start(std::string& error) {
        if (running_.load(std::memory_order_acquire)) {
            error = "El servidor ya esta en ejecucion";
            return false;
        }
        if (!handler_) {
            error = "QueryHandler invalido";
            return false;
        }
        if (config_.maxClients == 0) {
            error = "maxClients debe ser mayor que cero";
            return false;
        }

        if (!wakePipe_.open()) {
            error = std::string("Error creando pipe interno: ") + std::strerror(errno);
            return false;
        }

        UniqueSocket sock(::socket(AF_INET, SOCK_STREAM, 0));
        if (!sock.valid()) {
            error = std::string("Error en socket(): ") + std::strerror(errno);
            wakePipe_.close();
            return false;
        }

        const int reuse = 1;
        if (::setsockopt(sock.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
            error = std::string("Error en setsockopt(SO_REUSEADDR): ") + std::strerror(errno);
            wakePipe_.close();
            return false;
        }

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(config_.port);
        if (config_.host.empty() || config_.host == "0.0.0.0") {
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
        } else if (::inet_pton(AF_INET, config_.host.c_str(), &addr.sin_addr) != 1) {
            error = "Direccion IPv4 invalida: " + config_.host;
            wakePipe_.close();
            return false;
        }

        if (::bind(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
            error = std::string("Error en bind(): ") + std::strerror(errno);
            wakePipe_.close();
            return false;
        }

        sockaddr_in bound{};
        socklen_t boundLen = sizeof(bound);
        if (::getsockname(sock.get(), reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0) {
            boundPort_.store(ntohs(bound.sin_port), std::memory_order_release);
        } else {
            boundPort_.store(config_.port, std::memory_order_release);
        }

        if (::listen(sock.get(), SOMAXCONN) != 0) {
            error = std::string("Error en listen(): ") + std::strerror(errno);
            wakePipe_.close();
            return false;
        }

        listenSock_ = std::move(sock);
        stopRequested_.store(false, std::memory_order_release);
        running_.store(true, std::memory_order_release);

        try {
            acceptThread_ = std::thread([this]() { acceptLoop(); });
        } catch (const std::exception& e) {
            running_.store(false, std::memory_order_release);
            listenSock_.reset();
            wakePipe_.close();
            error = std::string("No se pudo iniciar hilo accept: ") + e.what();
            return false;
        }

        return true;
    }

    // Apagado ordenado:
    //  1. Señala detencion y despierta poll/accept.
    //  2. Desbloquea los recv() activos mediante shutdown(SHUT_RDWR).
    //  3. Espera a que termine acceptThread_ y cierra el socket de escucha.
    //  4. Hace join() de todos los hilos de sesion activos.
    void stop() {
        stopRequested_.store(true, std::memory_order_release);
        wakePipe_.notify();
        listenSock_.shutdown(SHUT_RDWR);

        {
            std::lock_guard<std::mutex> lock(sessionsMutex_);
            for (const auto& s : sessions_) {
                if (!s->finished.load(std::memory_order_acquire)) {
                    std::lock_guard<std::mutex> fdLock(s->fdMutex);
                    s->sock.shutdown(SHUT_RDWR);
                }
            }
        }

        if (acceptThread_.joinable()) {
            acceptThread_.join();
        }

        listenSock_.reset();
        wakePipe_.close();

        std::vector<std::unique_ptr<Session>> remaining;
        {
            std::lock_guard<std::mutex> lock(sessionsMutex_);
            remaining.swap(sessions_);
        }
        for (auto& s : remaining) {
            if (s->thread.joinable()) {
                s->thread.join();
            }
        }

        running_.store(false, std::memory_order_release);
    }

    std::uint16_t port() const noexcept { return boundPort_.load(std::memory_order_acquire); }
    bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    std::size_t activeSessions() const noexcept {
        return activeSessions_.load(std::memory_order_acquire);
    }
    std::uint64_t totalConnections() const noexcept {
        return totalConnections_.load(std::memory_order_acquire);
    }
    std::uint64_t totalQueries() const noexcept {
        return totalQueries_.load(std::memory_order_acquire);
    }

    // Limpia sesiones ya terminadas y devuelve cuantas siguen registradas.
    std::size_t reapAndCountSessions() {
        reapFinishedSessions();
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        return sessions_.size();
    }

private:
    struct Session {
        std::uint64_t id = 0;
        std::mutex fdMutex;
        UniqueSocket sock;
        std::atomic<bool> finished{false};
        std::thread thread;
    };

    void log(const std::string& msg) const {
        if (!config_.verbose) {
            return;
        }
        std::lock_guard<std::mutex> lock(logMutex_);
        std::clog << "[db_server] " << msg << '\n';
    }

    void reapFinishedSessions() {
        std::vector<std::unique_ptr<Session>> done;
        {
            std::lock_guard<std::mutex> lock(sessionsMutex_);
            for (auto it = sessions_.begin(); it != sessions_.end();) {
                if ((*it)->finished.load(std::memory_order_acquire)) {
                    done.push_back(std::move(*it));
                    it = sessions_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& s : done) {
            if (s->thread.joinable()) {
                s->thread.join();
            }
        }
    }

    void acceptLoop() {
        while (!stopRequested_.load(std::memory_order_acquire)) {
            reapFinishedSessions();

            pollfd fds[2]{};
            fds[0].fd = listenSock_.get();
            fds[0].events = POLLIN;
            fds[1].fd = wakePipe_.readFd();
            fds[1].events = POLLIN;

            const int ready = ::poll(fds, 2, -1);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                log(std::string("Error en poll(accept): ") + std::strerror(errno));
                break;
            }

            if (stopRequested_.load(std::memory_order_acquire) || (fds[1].revents & POLLIN)) {
                break;
            }

            if (!(fds[0].revents & POLLIN)) {
                if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    break;
                }
                continue;
            }

            sockaddr_in clientAddr{};
            socklen_t clientLen = sizeof(clientAddr);
            const int clientFd = ::accept(
                listenSock_.get(), reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
            if (clientFd < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                if (stopRequested_.load(std::memory_order_acquire)) {
                    break;
                }
                log(std::string("Error en accept(): ") + std::strerror(errno));
                continue;
            }

            UniqueSocket clientSock(clientFd);
            const int nodelay = 1;
            ::setsockopt(clientSock.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

            char ipBuf[INET_ADDRSTRLEN] = {};
            const char* ipStr = ::inet_ntop(AF_INET, &clientAddr.sin_addr, ipBuf, sizeof(ipBuf));
            const std::string peer = (ipStr ? std::string(ipStr) : std::string("?")) + ":" +
                                     std::to_string(ntohs(clientAddr.sin_port));

            reapFinishedSessions();

            std::lock_guard<std::mutex> lock(sessionsMutex_);
            if (stopRequested_.load(std::memory_order_acquire)) {
                break;
            }
            if (sessions_.size() >= config_.maxClients) {
                std::string err;
                sendMessage(clientSock.get(),
                            "ERROR Red\nServidor ocupado: limite de conexiones alcanzado\n",
                            kMaxResponseBytes, err);
                log("Conexion rechazada de " + peer + " (limite de " +
                    std::to_string(config_.maxClients) + " clientes)");
                continue;
            }

            auto session = std::make_unique<Session>();
            session->id = ++nextSessionId_;
            session->sock = std::move(clientSock);
            Session* raw = session.get();
            const int sessionFd = raw->sock.get();

            activeSessions_.fetch_add(1, std::memory_order_relaxed);
            totalConnections_.fetch_add(1, std::memory_order_relaxed);

            try {
                raw->thread = std::thread([this, raw, sessionFd, peer]() {
                    runSession(raw, sessionFd, peer);
                });
                sessions_.push_back(std::move(session));
            } catch (const std::exception& e) {
                activeSessions_.fetch_sub(1, std::memory_order_relaxed);
                log("No se pudo crear hilo para " + peer + ": " + e.what());
            }
        }
    }

    void runSession(Session* session, int fd, const std::string& peer) {
        try {
            log("Sesion #" + std::to_string(session->id) + " conectada desde " + peer);

            while (!stopRequested_.load(std::memory_order_acquire)) {
                std::string sql;
                std::string netErr;
                const RecvStatus st = recvMessage(fd, sql, kMaxRequestBytes, netErr);

                if (st == RecvStatus::Closed) {
                    break;
                }
                if (st == RecvStatus::TooLarge) {
                    std::string sendErr;
                    sendMessage(fd,
                                "ERROR Red\nLa peticion supera el limite maximo de 64 KiB\n",
                                kMaxResponseBytes, sendErr);
                    log("Sesion #" + std::to_string(session->id) + ": " + netErr);
                    break;
                }
                if (st != RecvStatus::Ok) {
                    if (!stopRequested_.load(std::memory_order_acquire)) {
                        log("Sesion #" + std::to_string(session->id) + " cerrada: " + netErr);
                    }
                    break;
                }

                db::sql::SQLResponse resp;
                try {
                    resp = handler_(sql);
                } catch (const std::exception& e) {
                    resp.ok = false;
                    resp.stage = "Interno";
                    resp.errorMsg = e.what();
                } catch (...) {
                    resp.ok = false;
                    resp.stage = "Interno";
                    resp.errorMsg = "Excepcion desconocida en el manejador";
                }

                totalQueries_.fetch_add(1, std::memory_order_relaxed);

                const std::string wireResp = formatSQLResponse(resp);
                std::string sendErr;
                if (!sendMessage(fd, wireResp, kMaxResponseBytes, sendErr)) {
                    if (!stopRequested_.load(std::memory_order_acquire)) {
                        log("Sesion #" + std::to_string(session->id) +
                            " desconectada al responder: " + sendErr);
                    }
                    break;
                }
            }

            log("Sesion #" + std::to_string(session->id) + " finalizada (" + peer + ")");
        } catch (const std::exception& e) {
            log("Excepcion en sesion #" + std::to_string(session->id) + ": " + e.what());
        } catch (...) {
            log("Excepcion desconocida en sesion #" + std::to_string(session->id));
        }

        {
            std::lock_guard<std::mutex> fdLock(session->fdMutex);
            session->sock.reset();
        }
        activeSessions_.fetch_sub(1, std::memory_order_relaxed);
        session->finished.store(true, std::memory_order_release);
    }

    QueryHandler handler_;
    ServerConfig config_;

    UniqueSocket listenSock_;
    UniquePipe   wakePipe_;
    std::thread  acceptThread_;

    std::atomic<bool>          stopRequested_{false};
    std::atomic<bool>          running_{false};
    std::atomic<std::uint16_t> boundPort_{0};
    std::atomic<std::size_t>   activeSessions_{0};
    std::atomic<std::uint64_t> totalConnections_{0};
    std::atomic<std::uint64_t> totalQueries_{0};

    std::mutex sessionsMutex_;
    std::uint64_t nextSessionId_ = 0;
    std::vector<std::unique_ptr<Session>> sessions_;

    mutable std::mutex logMutex_;
};

} // namespace db::net
