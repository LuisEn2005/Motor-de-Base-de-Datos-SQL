#include "execution_engine/SQLEngine.hpp"
#include "network/TCPServer.hpp"
#include "semantic_analyzer/catalog.h"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

int gSignalWriteFd = -1;

void handleShutdownSignal(int /*signum*/) {
    if (gSignalWriteFd >= 0) {
        const char byte = 1;
        const ssize_t ignored = ::write(gSignalWriteFd, &byte, 1);
        (void)ignored;
    }
}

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

bool parsePositiveSize(const std::string& text, std::size_t& outValue) {
    if (text.empty()) {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const unsigned long long val = std::strtoull(text.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0' || val == 0) {
        return false;
    }
    outValue = static_cast<std::size_t>(val);
    return true;
}

void printUsage(const char* prog) {
    std::cout << "Uso: " << prog << " [opciones]\n"
              << "  --host <ip>          Direccion IP de escucha (default: 0.0.0.0)\n"
              << "  --port, -p <puerto>  Puerto TCP (default: " << db::net::kDefaultPort << ")\n"
              << "  --catalog <ruta>     Ruta al catalogo CSV (default: data/catalog.csv)\n"
              << "  --max-clients <n>    Limite de sesiones simultaneas (default: 64)\n"
              << "  --quiet, -q          Reduce los mensajes de log\n"
              << "  --help, -h           Muestra esta ayuda\n";
}

} // namespace

int main(int argc, char* argv[]) {
    db::net::ServerConfig config;
    std::string catalogPath = "data/catalog.csv";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return 0;
        } else if (arg == "--host" && i + 1 < argc) {
            config.host = argv[++i];
        } else if ((arg == "--port" || arg == "-p") && i + 1 < argc) {
            if (!parsePort(argv[++i], config.port)) {
                std::cerr << "Puerto invalido.\n";
                return 1;
            }
        } else if (arg == "--catalog" && i + 1 < argc) {
            catalogPath = argv[++i];
        } else if (arg == "--max-clients" && i + 1 < argc) {
            if (!parsePositiveSize(argv[++i], config.maxClients)) {
                std::cerr << "Valor invalido para --max-clients.\n";
                return 1;
            }
        } else if (arg == "--quiet" || arg == "-q") {
            config.verbose = false;
        } else {
            std::cerr << "Argumento no reconocido o incompleto: " << arg << '\n';
            printUsage(argv[0]);
            return 1;
        }
    }

    sem::CatalogManager catalog;
    std::string catError;
    if (!catalog.loadFromFile(catalogPath, catError)) {
        std::cerr << "Error cargando catalogo (" << catalogPath << "): " << catError << '\n';
        return 1;
    }

    const std::size_t tableCount = catalog.tableNames().size();
    {
        // Tablas declaradas en el catalogo pero sin archivo .dat: consultarlas devuelve un error
        // de etapa Ejecucion. db_seed solo siembra estudiantes, cursos y matriculas.
        std::vector<std::string> names = catalog.tableNames();
        std::sort(names.begin(), names.end());
        std::string missing;
        for (const auto& name : names) {
            const sem::TableInfo* t = catalog.findTable(name);
            if (t && !std::filesystem::exists(t->storage)) {
                missing += (missing.empty() ? "" : ", ") + name;
            }
        }
        if (!missing.empty()) {
            std::cerr << "Aviso: tablas del catalogo sin archivo de datos (consultarlas da ERROR Ejecucion): "
                      << missing << '\n';
        }
    }
    const db::sql::SQLEngine engine(std::move(catalog));

    db::net::UniquePipe signalPipe;
    if (!signalPipe.open()) {
        std::cerr << "No se pudo inicializar el canal de señales.\n";
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);
    gSignalWriteFd = signalPipe.writeFd();

    struct sigaction sa{};
    sa.sa_handler = handleShutdownSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGINT, &sa, nullptr);
    ::sigaction(SIGTERM, &sa, nullptr);

    db::net::TCPServer server(
        [&engine](const std::string& sql) { return engine.query(sql); },
        config);

    std::string startErr;
    if (!server.start(startErr)) {
        std::cerr << "No se pudo iniciar db_server: " << startErr << '\n';
        gSignalWriteFd = -1;
        return 1;
    }

    std::cout << "db_server escuchando en " << config.host << ":" << server.port()
              << " | catalogo: " << catalogPath << " (" << tableCount << " tablas)"
              << " | indices B-Tree: " << engine.diskIndexes().size()
              << " | max_clients: " << config.maxClients << '\n'
              << "Presione Ctrl+C para apagar ordenadamente." << std::endl;

    pollfd pfd{};
    pfd.fd = signalPipe.readFd();
    pfd.events = POLLIN;
    while (true) {
        const int rc = ::poll(&pfd, 1, -1);
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc > 0 && (pfd.revents & POLLIN)) {
            break;
        }
        if (rc < 0) {
            break;
        }
    }

    std::cout << "\nApagando db_server ordenadamente...\n";
    server.stop();
    gSignalWriteFd = -1;
    std::cout << "db_server detenido. Conexiones atendidas: " << server.totalConnections()
              << ", consultas ejecutadas: " << server.totalQueries() << '\n';
    return 0;
}
