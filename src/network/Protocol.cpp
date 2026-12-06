#include "Protocol.hpp"

#include <arpa/inet.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstring>

namespace db::net {

namespace {

std::string formatErrno(const char* prefix, int errnum) {
    return std::string(prefix) + ": " + std::strerror(errnum);
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

} // namespace

bool readExact(int fd,
               void* buffer,
               std::size_t n,
               std::size_t& bytesRead,
               RecvStatus& status,
               std::string& error) {
    bytesRead = 0;
    auto* dst = static_cast<char*>(buffer);

    while (bytesRead < n) {
        const ssize_t r = ::recv(fd, dst + bytesRead, n - bytesRead, 0);
        if (r > 0) {
            bytesRead += static_cast<std::size_t>(r);
            continue;
        }
        if (r == 0) {
            status = (bytesRead == 0) ? RecvStatus::Closed : RecvStatus::Truncated;
            error = (bytesRead == 0) ? "Conexion cerrada por el par"
                                     : "Mensaje truncado antes de completarse";
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        status = RecvStatus::Error;
        error = formatErrno("Error en recv", errno);
        return false;
    }

    status = RecvStatus::Ok;
    error.clear();
    return true;
}

bool writeAll(int fd, const void* buffer, std::size_t n, std::string& error) {
    std::size_t sent = 0;
    const auto* src = static_cast<const char*>(buffer);

    while (sent < n) {
        const ssize_t w = ::send(fd, src + sent, n - sent, kSendFlags);
        if (w > 0) {
            sent += static_cast<std::size_t>(w);
            continue;
        }
        if (w == 0) {
            error = "send devolvio 0 bytes";
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        error = formatErrno("Error en send", errno);
        return false;
    }

    error.clear();
    return true;
}

bool sendMessage(int fd,
                 const std::string& payload,
                 std::uint32_t maxBytes,
                 std::string& error) {
    if (payload.size() > static_cast<std::size_t>(maxBytes)) {
        error = "El mensaje supera el limite de " + std::to_string(maxBytes) + " bytes";
        return false;
    }

    const std::uint32_t len = static_cast<std::uint32_t>(payload.size());
    const std::uint32_t netLen = htonl(len);

    // Para mensajes pequenos concatenamos cabecera + cuerpo en una sola escritura;
    // para mensajes grandes evitamos copiar megabytes extra.
    if (len <= 64u * 1024u) {
        std::string frame;
        frame.resize(sizeof(netLen) + len);
        std::memcpy(&frame[0], &netLen, sizeof(netLen));
        if (len > 0) {
            std::memcpy(&frame[sizeof(netLen)], payload.data(), len);
        }
        return writeAll(fd, frame.data(), frame.size(), error);
    }

    if (!writeAll(fd, &netLen, sizeof(netLen), error)) {
        return false;
    }
    if (len > 0 && !writeAll(fd, payload.data(), len, error)) {
        return false;
    }
    return true;
}

RecvStatus recvMessage(int fd,
                       std::string& outPayload,
                       std::uint32_t maxBytes,
                       std::string& error) {
    outPayload.clear();

    std::uint32_t netLen = 0;
    std::size_t headerBytes = 0;
    RecvStatus status = RecvStatus::Ok;
    if (!readExact(fd, &netLen, sizeof(netLen), headerBytes, status, error)) {
        return status;
    }

    const std::uint32_t len = ntohl(netLen);
    if (len > maxBytes) {
        error = "Longitud de mensaje (" + std::to_string(len) +
                " bytes) supera el limite de " + std::to_string(maxBytes) + " bytes";
        return RecvStatus::TooLarge;
    }

    if (len == 0) {
        error.clear();
        return RecvStatus::Ok;
    }

    outPayload.assign(len, '\0');
    std::size_t bodyBytes = 0;
    if (!readExact(fd, &outPayload[0], len, bodyBytes, status, error)) {
        outPayload.clear();
        if (status == RecvStatus::Closed) {
            status = RecvStatus::Truncated;
            error = "Conexion cerrada a mitad del cuerpo del mensaje";
        }
        return status;
    }

    error.clear();
    return RecvStatus::Ok;
}

std::string trimAscii(const std::string& text) {
    std::size_t start = 0;
    while (start < text.size() &&
           (text[start] == ' ' || text[start] == '\t' ||
            text[start] == '\n' || text[start] == '\r')) {
        ++start;
    }
    std::size_t end = text.size();
    while (end > start &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' ||
            text[end - 1] == '\n' || text[end - 1] == '\r')) {
        --end;
    }
    return text.substr(start, end - start);
}

void extractCompleteStatements(std::string& buffer,
                               bool& inSingleQuote,
                               std::vector<std::string>& outStatements) {
    std::size_t stmtStart = 0;
    bool quoteState = false;
    // Re-escaneamos desde el inicio del buffer para mantener consistencia exacta
    // con el texto pendiente acumulado en `buffer`.
    for (std::size_t i = 0; i < buffer.size(); ++i) {
        const char c = buffer[i];
        if (quoteState) {
            if (c == '\\' && i + 1 < buffer.size() &&
                buffer[i + 1] != '\n' && buffer[i + 1] != '\r') {
                ++i; // Saltear caracter escapado (ej. \' o \\)
                continue;
            }
            if (c == '\'' || c == '\n' || c == '\r') {
                quoteState = false;
            }
            continue;
        }

        if (c == '\'') {
            quoteState = true;
        } else if (c == ';') {
            const std::string stmt = trimAscii(buffer.substr(stmtStart, i - stmtStart + 1));
            if (!stmt.empty() && stmt != ";") {
                outStatements.push_back(stmt);
            } else if (stmt == ";") {
                outStatements.push_back(stmt);
            }
            stmtStart = i + 1;
        }
    }

    buffer.erase(0, stmtStart);
    buffer = trimAscii(buffer).empty() ? std::string() : buffer;
    inSingleQuote = quoteState;
}

} // namespace db::net
