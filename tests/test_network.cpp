#include "test_framework.hpp"

#include "execution_engine/SQLEngine.hpp"
#include "network/Protocol.hpp"
#include "network/Socket.hpp"
#include "network/TCPServer.hpp"
#include "storage/RecordManager.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

namespace db::net {

inline std::ostream& operator<<(std::ostream& os, RecvStatus st) {
    switch (st) {
    case RecvStatus::Ok:        return os << "Ok";
    case RecvStatus::Closed:    return os << "Closed";
    case RecvStatus::Truncated: return os << "Truncated";
    case RecvStatus::TooLarge:  return os << "TooLarge";
    case RecvStatus::Error:     return os << "Error";
    }
    return os << "Unknown";
}

} // namespace db::net

namespace {

db::net::UniqueSocket connectLoopback(std::uint16_t port) {
    db::net::UniqueSocket sock(::socket(AF_INET, SOCK_STREAM, 0));
    if (!sock.valid()) {
        return {};
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        return {};
    }
    return sock;
}

db::sql::SQLResponse makeFakeOkResponse(const std::string& sql) {
    db::sql::SQLResponse resp;
    resp.ok = true;
    resp.result.ok = true;
    resp.result.columnNames = {"echo"};
    db::sql::ResultRow row;
    row.columns.emplace_back("echo", sql);
    resp.result.rows.push_back(std::move(row));
    resp.result.executionPlan = "FakeHandler";
    resp.result.pageAccesses = 1;
    resp.result.elapsedMs = 0.25;
    return resp;
}

struct TempNetCatalog {
    std::filesystem::path dir;
    sem::CatalogManager catalog;

    TempNetCatalog() {
        static std::atomic<int> counter{0};
        dir = std::filesystem::temp_directory_path() /
              ("db_e4_net_" + std::to_string(counter++) + "_" + std::to_string(std::rand()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);

        const std::string schema =
            "table_name,column_name,data_type,is_primary_key\n"
            "productos,id,INT,true\n"
            "productos,nombre,VARCHAR,false\n"
            "productos,activo,BOOLEAN,false\n";
        std::string err;
        if (!catalog.loadFromString(schema, err, dir.string())) {
            throw std::runtime_error("catalogo invalido: " + err);
        }

        storage::RecordManager rm((dir / "productos.dat").string());
        rm.insert(storage::Tuple{std::int64_t{1}, std::string{"Lapiz"}, true});
        rm.insert(storage::Tuple{std::int64_t{2}, std::string{"Cuaderno"}, false});
        rm.insert(storage::Tuple{std::int64_t{3}, std::string{"Regla"}, true});
    }

    ~TempNetCatalog() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

} // namespace

TEST_CASE(protocol_handles_byte_by_byte_fragmented_writes) {
    int fds[2] = {-1, -1};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    db::net::UniqueSocket writer(fds[0]);
    db::net::UniqueSocket reader(fds[1]);

    const std::string msg1 = "SELECT * FROM estudiantes WHERE nombre = 'Luis; Perez';";
    const std::string msg2 = "SELECT id FROM cursos;";

    std::atomic<bool> sendOk{true};
    std::thread sender([&]() {
        auto sendOneByOne = [&](const std::string& payload) {
            const std::uint32_t netLen = htonl(static_cast<std::uint32_t>(payload.size()));
            std::vector<char> wire(sizeof(netLen) + payload.size());
            std::memcpy(wire.data(), &netLen, sizeof(netLen));
            std::memcpy(wire.data() + sizeof(netLen), payload.data(), payload.size());
            for (char b : wire) {
                std::string err;
                if (!db::net::writeAll(writer.get(), &b, 1, err)) {
                    sendOk.store(false);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        };
        sendOneByOne(msg1);
        sendOneByOne(msg2);
        writer.reset();
    });

    std::string out1, out2, out3, err;
    EXPECT_EQ(db::net::recvMessage(reader.get(), out1, db::net::kMaxRequestBytes, err),
              db::net::RecvStatus::Ok);
    EXPECT_EQ(out1, msg1);
    EXPECT_EQ(db::net::recvMessage(reader.get(), out2, db::net::kMaxRequestBytes, err),
              db::net::RecvStatus::Ok);
    EXPECT_EQ(out2, msg2);
    EXPECT_EQ(db::net::recvMessage(reader.get(), out3, db::net::kMaxRequestBytes, err),
              db::net::RecvStatus::Closed);

    sender.join();
    EXPECT_TRUE(sendOk.load());
}

TEST_CASE(protocol_rejects_oversized_and_truncated_frames) {
    // 1. Longitud gigante rechazada antes de reservar memoria
    {
        int fds[2] = {-1, -1};
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        db::net::UniqueSocket writer(fds[0]);
        db::net::UniqueSocket reader(fds[1]);

        const std::uint32_t hugeLen = htonl(0x7FFFFFFFu);
        std::string err;
        EXPECT_TRUE(db::net::writeAll(writer.get(), &hugeLen, sizeof(hugeLen), err));

        std::string payload;
        EXPECT_EQ(db::net::recvMessage(reader.get(), payload, db::net::kMaxRequestBytes, err),
                  db::net::RecvStatus::TooLarge);
    }

    // 2. Cierre a mitad de cabecera
    {
        int fds[2] = {-1, -1};
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        db::net::UniqueSocket writer(fds[0]);
        db::net::UniqueSocket reader(fds[1]);

        const char partial[2] = {0x00, 0x00};
        std::string err;
        EXPECT_TRUE(db::net::writeAll(writer.get(), partial, sizeof(partial), err));
        writer.reset();

        std::string payload;
        EXPECT_EQ(db::net::recvMessage(reader.get(), payload, db::net::kMaxRequestBytes, err),
                  db::net::RecvStatus::Truncated);
    }

    // 3. Cierre a mitad de cuerpo
    {
        int fds[2] = {-1, -1};
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        db::net::UniqueSocket writer(fds[0]);
        db::net::UniqueSocket reader(fds[1]);

        const std::uint32_t netLen = htonl(20u);
        std::string err;
        EXPECT_TRUE(db::net::writeAll(writer.get(), &netLen, sizeof(netLen), err));
        EXPECT_TRUE(db::net::writeAll(writer.get(), "SELECT", 6, err));
        writer.reset();

        std::string payload;
        EXPECT_EQ(db::net::recvMessage(reader.get(), payload, db::net::kMaxRequestBytes, err),
                  db::net::RecvStatus::Truncated);
    }
}

TEST_CASE(statement_splitter_respects_quotes_and_multiline) {
    std::string buffer;
    bool inQuote = false;
    std::vector<std::string> stmts;

    buffer += "SELECT *\n";
    db::net::extractCompleteStatements(buffer, inQuote, stmts);
    EXPECT_TRUE(stmts.empty());

    buffer += "FROM estudiantes WHERE nombre = 'Luis; Perez'\n";
    db::net::extractCompleteStatements(buffer, inQuote, stmts);
    EXPECT_TRUE(stmts.empty());

    buffer += "AND codigo = 'a\\';b'; SELECT id FROM cursos;\n";
    db::net::extractCompleteStatements(buffer, inQuote, stmts);
    EXPECT_EQ(stmts.size(), 2U);
    EXPECT_EQ(stmts[0],
              std::string("SELECT *\nFROM estudiantes WHERE nombre = 'Luis; Perez'\nAND codigo = 'a\\';b';"));
    EXPECT_EQ(stmts[1], std::string("SELECT id FROM cursos;"));
    EXPECT_TRUE(buffer.empty());
}

TEST_CASE(tcp_server_handles_five_clients_and_hostile_disconnects_with_fake_handler) {
    db::net::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.maxClients = 16;
    cfg.verbose = false;

    db::net::TCPServer server(
        [](const std::string& sql) { return makeFakeOkResponse(sql); },
        cfg);

    std::string err;
    EXPECT_TRUE(server.start(err));
    EXPECT_TRUE(server.port() > 0);

    // Cliente hostil: envia basura / longitud gigante y cierra a mitad de mensaje
    {
        auto hostile = connectLoopback(server.port());
        EXPECT_TRUE(hostile.valid());
        const std::uint32_t hugeLen = htonl(1024u * 1024u * 10u);
        std::string writeErr;
        EXPECT_TRUE(db::net::writeAll(hostile.get(), &hugeLen, sizeof(hugeLen), writeErr));
        std::string reply;
        const auto st = db::net::recvMessage(hostile.get(), reply, db::net::kMaxResponseBytes, writeErr);
        EXPECT_EQ(st, db::net::RecvStatus::Ok);
        EXPECT_TRUE(reply.rfind("ERROR Red", 0) == 0);
    }

    // Otro cliente hostil: envia cabecera parcial y corta abruptamente
    {
        auto truncated = connectLoopback(server.port());
        EXPECT_TRUE(truncated.valid());
        const char bytes[2] = {0x00, 0x05};
        std::string writeErr;
        EXPECT_TRUE(db::net::writeAll(truncated.get(), bytes, sizeof(bytes), writeErr));
    }

    // 5 clientes concurrentes consultando en bucle mientras uno se desconecta antes
    std::atomic<int> failures{0};
    std::vector<std::thread> clients;
    for (int c = 0; c < 5; ++c) {
        clients.emplace_back([&, c]() {
            auto sock = connectLoopback(server.port());
            if (!sock.valid()) {
                ++failures;
                return;
            }
            const int iters = (c == 2) ? 3 : 15; // El cliente 2 sale temprano
            for (int i = 0; i < iters; ++i) {
                const std::string q = "SELECT c" + std::to_string(c) + "_q" + std::to_string(i) + ";";
                std::string ioErr;
                if (!db::net::sendMessage(sock.get(), q, db::net::kMaxRequestBytes, ioErr)) {
                    ++failures;
                    return;
                }
                std::string reply;
                if (db::net::recvMessage(sock.get(), reply, db::net::kMaxResponseBytes, ioErr) !=
                    db::net::RecvStatus::Ok) {
                    ++failures;
                    return;
                }
                if (reply.rfind("OK 1 ", 0) != 0 || reply.find(q) == std::string::npos) {
                    ++failures;
                    return;
                }
            }
        });
    }
    for (auto& th : clients) {
        th.join();
    }
    EXPECT_EQ(failures.load(), 0);
    server.stop();
}

TEST_CASE(tcp_server_enforces_max_clients_and_reaps_hundred_connections) {
    db::net::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.maxClients = 3;
    cfg.verbose = false;

    db::net::TCPServer server(
        [](const std::string& sql) { return makeFakeOkResponse(sql); },
        cfg);

    std::string err;
    EXPECT_TRUE(server.start(err));

    // Ocupar las 3 sesiones permitidas
    std::vector<db::net::UniqueSocket> held;
    for (int i = 0; i < 3; ++i) {
        auto s = connectLoopback(server.port());
        EXPECT_TRUE(s.valid());
        std::string ioErr, reply;
        EXPECT_TRUE(db::net::sendMessage(s.get(), "SELECT 1;", db::net::kMaxRequestBytes, ioErr));
        EXPECT_EQ(db::net::recvMessage(s.get(), reply, db::net::kMaxResponseBytes, ioErr),
                  db::net::RecvStatus::Ok);
        held.push_back(std::move(s));
    }

    // La 4ta conexion debe ser rechazada con ERROR Red
    {
        auto extra = connectLoopback(server.port());
        EXPECT_TRUE(extra.valid());
        std::string ioErr, reply;
        const auto st = db::net::recvMessage(extra.get(), reply, db::net::kMaxResponseBytes, ioErr);
        EXPECT_EQ(st, db::net::RecvStatus::Ok);
        EXPECT_TRUE(reply.rfind("ERROR Red", 0) == 0);
    }

    // Cerrar las 3 sesiones retenidas y abrir/cerrar 100 sesiones seguidas
    held.clear();
    for (int i = 0; i < 100; ++i) {
        auto s = connectLoopback(server.port());
        EXPECT_TRUE(s.valid());
        std::string ioErr, reply;
        EXPECT_TRUE(db::net::sendMessage(s.get(), "SELECT 1;", db::net::kMaxRequestBytes, ioErr));
        EXPECT_EQ(db::net::recvMessage(s.get(), reply, db::net::kMaxResponseBytes, ioErr),
                  db::net::RecvStatus::Ok);
    }

    // Dar un breve margen para que las ultimas sesiones terminen y luego verificar reap
    for (int attempt = 0; attempt < 50 && server.activeSessions() > 0; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(server.reapAndCountSessions(), 0U);
    EXPECT_EQ(server.activeSessions(), 0U);
    server.stop();
}

TEST_CASE(tcp_server_with_sql_engine_runs_concurrent_queries_and_clean_shutdown) {
    TempNetCatalog fixture;
    const db::sql::SQLEngine engine(std::move(fixture.catalog));

    db::net::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.maxClients = 16;
    cfg.verbose = false;

    db::net::TCPServer server(
        [&engine](const std::string& sql) { return engine.query(sql); },
        cfg);

    std::string err;
    EXPECT_TRUE(server.start(err));

    std::atomic<int> failures{0};
    std::vector<std::thread> clients;
    for (int c = 0; c < 6; ++c) {
        clients.emplace_back([&]() {
            auto sock = connectLoopback(server.port());
            if (!sock.valid()) {
                ++failures;
                return;
            }
            for (int iter = 0; iter < 10; ++iter) {
                struct Check {
                    const char* sql;
                    const char* prefix;
                    const char* mustContain;
                };
                const Check checks[] = {
                    {"SELECT * FROM productos;", "OK 3 ", "Cuaderno"},
                    {"SELECT nombre FROM productos WHERE activo = TRUE;", "OK 2 ", "Regla"},
                    {"SELECT * FROM productos WHERE id < 0;", "OK 0 ", "(0 filas)"},
                    {"SELECT @ FROM productos;", "ERROR Lexico", ""},
                    {"SELECT FROM productos;", "ERROR Sintactico", ""},
                    {"SELECT fantasma FROM productos;", "ERROR Semantico", ""},
                };
                for (const auto& chk : checks) {
                    std::string ioErr, reply;
                    if (!db::net::sendMessage(sock.get(), chk.sql, db::net::kMaxRequestBytes, ioErr) ||
                        db::net::recvMessage(sock.get(), reply, db::net::kMaxResponseBytes, ioErr) !=
                            db::net::RecvStatus::Ok) {
                        ++failures;
                        return;
                    }
                    if (reply.rfind(chk.prefix, 0) != 0) {
                        ++failures;
                        return;
                    }
                    if (chk.mustContain[0] != '\0' &&
                        reply.find(chk.mustContain) == std::string::npos) {
                        ++failures;
                        return;
                    }
                }
            }
        });
    }
    for (auto& th : clients) {
        th.join();
    }
    EXPECT_EQ(failures.load(), 0);

    // Conectar un cliente ocioso (bloqueado en recv) y verificar apagado ordenado rapido
    auto idleClient = connectLoopback(server.port());
    EXPECT_TRUE(idleClient.valid());
    {
        std::string ioErr, reply;
        EXPECT_TRUE(db::net::sendMessage(idleClient.get(), "SELECT id FROM productos;", db::net::kMaxRequestBytes, ioErr));
        EXPECT_EQ(db::net::recvMessage(idleClient.get(), reply, db::net::kMaxResponseBytes, ioErr),
                  db::net::RecvStatus::Ok);
    }

    const auto stopStart = std::chrono::steady_clock::now();
    server.stop();
    const auto stopElapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stopStart);
    EXPECT_TRUE(stopElapsed.count() < 2000);
    EXPECT_TRUE(!server.isRunning());
}

TEST_CASE(response_formatter_aligns_columns_by_characters_not_bytes) {
    db::sql::SQLResponse resp;
    resp.ok = true;
    resp.result.ok = true;
    resp.result.columnNames = {"nombre", "edad"};
    db::sql::ResultRow a, b;
    a.columns = {{"nombre", "María José Ñañez"}, {"edad", "25"}};
    b.columns = {{"nombre", "Ana"}, {"edad", "18"}};
    resp.result.rows = {a, b};
    const std::string out = db::net::formatSQLResponse(resp);

    // Todas las lineas de la tabla (separadores y filas) deben medir lo mismo en caracteres.
    std::vector<std::size_t> widths;
    std::size_t pos = out.find('\n') + 1;               // saltar "OK n ms"
    while (pos < out.size() && (out[pos] == '+' || out[pos] == '|')) {
        const std::size_t nl = out.find('\n', pos);
        widths.push_back(db::net::detail::displayWidth(out.substr(pos, nl - pos)));
        pos = nl + 1;
    }
    EXPECT_EQ(widths.size(), 6U);                       // sep, cabecera, sep, 2 filas, sep
    for (std::size_t w : widths) EXPECT_EQ(w, widths.front());
}
