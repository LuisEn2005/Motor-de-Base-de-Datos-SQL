#include "network/Protocol.hpp"
#include "network/Socket.hpp"

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

bool parsePort(const std::string& text, std::uint16_t& outPort) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const unsigned long val = std::strtoul(text.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0' || val == 0 ||
        val > std::numeric_limits<std::uint16_t>::max()) {
        return false;
    }
    outPort = static_cast<std::uint16_t>(val);
    return true;
}

std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool isExitCommand(const std::string& trimmed) {
    const std::string low = toLowerAscii(trimmed);
    return low == "exit" || low == "quit" || low == "\\q" ||
           low == "exit;" || low == "quit;";
}

db::net::UniqueSocket connectToServer(const std::string& host,
                                      std::uint16_t port,
                                      std::string& error) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* result = nullptr;
    const std::string portStr = std::to_string(port);
    const int gai = ::getaddrinfo(host.c_str(), portStr.c_str(), &hints, &result);
    if (gai != 0) {
        error = std::string("No se pudo resolver ") + host + ": " + ::gai_strerror(gai);
        return {};
    }

    db::net::UniqueSocket sock;
    int lastErrno = 0;
    for (addrinfo* rp = result; rp != nullptr; rp = rp->ai_next) {
        db::net::UniqueSocket candidate(::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol));
        if (!candidate.valid()) {
            lastErrno = errno;
            continue;
        }
        if (::connect(candidate.get(), rp->ai_addr, rp->ai_addrlen) == 0) {
            const int nodelay = 1;
            ::setsockopt(candidate.get(), IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
            sock = std::move(candidate);
            break;
        }
        lastErrno = errno;
    }

    ::freeaddrinfo(result);

    if (!sock.valid()) {
        error = std::string("No se pudo conectar a ") + host + ":" + portStr +
                " (" + std::strerror(lastErrno) + ")";
    }
    return sock;
}

bool executeRemoteQuery(int fd, const std::string& sql, bool& serverClosed) {
    serverClosed = false;
    std::string err;
    if (!db::net::sendMessage(fd, sql, db::net::kMaxRequestBytes, err)) {
        std::cerr << "Error enviando consulta: " << err << '\n';
        serverClosed = true;
        return false;
    }

    std::string reply;
    const auto status = db::net::recvMessage(fd, reply, db::net::kMaxResponseBytes, err);
    if (status == db::net::RecvStatus::Closed) {
        std::cerr << "El servidor cerro la conexion.\n";
        serverClosed = true;
        return false;
    }
    if (status != db::net::RecvStatus::Ok) {
        std::cerr << "Error recibiendo respuesta: " << err << '\n';
        serverClosed = true;
        return false;
    }

    std::cout << reply;
    if (!reply.empty() && reply.back() != '\n') {
        std::cout << '\n';
    }
    std::cout.flush();
    return true;
}

void printUsage(const char* prog) {
    std::cout << "Uso: " << prog << " [ip] [puerto] [opciones]\n"
              << "  --host <ip>          IP o hostname del servidor (default: 127.0.0.1)\n"
              << "  --port, -p <puerto>  Puerto TCP (default: " << db::net::kDefaultPort << ")\n"
              << "  --query, -c <sql>    Ejecuta una consulta unica y termina\n"
              << "  --help, -h           Muestra esta ayuda\n";
}

} // namespace

int main(int argc, char* argv[]) {
    std::string host = "127.0.0.1";
    std::uint16_t port = db::net::kDefaultPort;
    std::string singleQuery;
    bool hasSingleQuery = false;
    int positionalIndex = 0;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return 0;
        } else if (arg == "--host" && i + 1 < argc) {
            host = argv[++i];
        } else if ((arg == "--port" || arg == "-p") && i + 1 < argc) {
            if (!parsePort(argv[++i], port)) {
                std::cerr << "Puerto invalido.\n";
                return 1;
            }
        } else if ((arg == "--query" || arg == "-c") && i + 1 < argc) {
            singleQuery = argv[++i];
            hasSingleQuery = true;
        } else if (!arg.empty() && arg[0] != '-') {
            if (positionalIndex == 0) {
                host = arg;
            } else if (positionalIndex == 1) {
                if (!parsePort(arg, port)) {
                    std::cerr << "Puerto invalido: " << arg << '\n';
                    return 1;
                }
            } else {
                std::cerr << "Demasiados argumentos posicionales: " << arg << '\n';
                return 1;
            }
            ++positionalIndex;
        } else {
            std::cerr << "Argumento no reconocido o incompleto: " << arg << '\n';
            printUsage(argv[0]);
            return 1;
        }
    }

    std::signal(SIGPIPE, SIG_IGN);

    std::string connErr;
    db::net::UniqueSocket sock = connectToServer(host, port, connErr);
    if (!sock.valid()) {
        std::cerr << connErr << '\n';
        return 1;
    }

    if (hasSingleQuery) {
        bool serverClosed = false;
        return executeRemoteQuery(sock.get(), singleQuery, serverClosed) ? 0 : 1;
    }

    const bool interactive = (::isatty(STDIN_FILENO) != 0);
    if (interactive) {
        std::cout << "Conectado a " << host << ":" << port << ".\n"
                  << "Escribe consultas SQL terminadas en ';' (multilinea soportado).\n"
                  << "Escribe 'exit' para salir.\n";
    }

    std::string buffer;
    bool inSingleQuote = false;
    std::string line;

    while (true) {
        if (interactive) {
            std::cout << (db::net::trimAscii(buffer).empty() ? "sql> " : "  -> ") << std::flush;
        }

        if (!std::getline(std::cin, line)) {
            if (interactive) {
                std::cout << '\n';
            }
            if (!db::net::trimAscii(buffer).empty()) {
                std::cerr << "Entrada finalizada con consulta incompleta (falta ';').\n";
            }
            break;
        }

        const std::string trimmedLine = db::net::trimAscii(line);
        if (db::net::trimAscii(buffer).empty() && isExitCommand(trimmedLine)) {
            break;
        }

        buffer += line;
        buffer.push_back('\n');

        std::vector<std::string> statements;
        db::net::extractCompleteStatements(buffer, inSingleQuote, statements);

        bool shouldExit = false;
        bool serverClosed = false;
        for (const auto& stmt : statements) {
            if (isExitCommand(stmt)) {
                shouldExit = true;
                break;
            }
            if (!executeRemoteQuery(sock.get(), stmt, serverClosed)) {
                shouldExit = true;
                break;
            }
        }
        if (shouldExit) {
            return serverClosed ? 1 : 0;
        }
    }

    return 0;
}
