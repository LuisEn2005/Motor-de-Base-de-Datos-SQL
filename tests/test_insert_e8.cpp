#include "test_framework.hpp"

#include "execution_engine/SQLEngine.hpp"
#include "network/Protocol.hpp"
#include "network/Socket.hpp"
#include "network/TCPServer.hpp"
#include "storage/RecordManager.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
#include <set>
#include <chrono>

namespace {

using storage::Tuple;

struct DirGuard {
    std::filesystem::path dir;
    ~DirGuard() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
};

const char* const kSchema =
    "table_name,column_name,data_type,is_primary_key\n"
    "productos,id,INT,true\n"
    "productos,nombre,VARCHAR,false\n"
    "productos,precio,FLOAT,false\n"
    "productos,activo,BOOLEAN,false\n"
    "nueva,id,INT,true\n"
    "nueva,etiqueta,VARCHAR,false\n";      // 'nueva' NO tiene archivo .dat al inicio

struct InsertFixture {
    std::filesystem::path dir;
    db::sql::SQLEngine engine;

    static std::filesystem::path makeDir() {
        static std::atomic<int> counter{0};
        auto d = std::filesystem::temp_directory_path() /
                 ("db_e8_" + std::to_string(counter++) + "_" + std::to_string(std::rand()));
        std::filesystem::remove_all(d);
        std::filesystem::create_directories(d);
        return d;
    }

    static sem::CatalogManager makeCatalog(const std::filesystem::path& dir) {
        sem::CatalogManager catalog;
        std::string err;
        if (!catalog.loadFromString(kSchema, err, dir.string())) {
            throw std::runtime_error("catalogo invalido: " + err);
        }
        return catalog;
    }

    static std::filesystem::path populate(const std::filesystem::path& dir) {
        storage::RecordManager rm((dir / "productos.dat").string());
        rm.insert(Tuple{std::int64_t{1}, std::string("Lapiz"),    1.5,  true});
        rm.insert(Tuple{std::int64_t{2}, std::string("Cuaderno"), 12.0, false});
        return dir;
    }

    explicit InsertFixture(bool indexes = true)
        : dir(makeDir()), engine(makeCatalog(populate(dir)), indexes, 8) {}
    ~InsertFixture() { std::error_code ec; std::filesystem::remove_all(dir, ec); }

    db::sql::SQLResponse q(const std::string& sql) const { return engine.query(sql); }

    std::size_t count(const std::string& sql) const {
        const auto r = engine.query(sql);
        return r.ok ? r.result.rows.size() : static_cast<std::size_t>(-1);
    }
};

db::net::UniqueSocket connectTo(std::uint16_t port) {
    db::net::UniqueSocket sock(::socket(AF_INET, SOCK_STREAM, 0));
    if (!sock.valid()) return {};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(sock.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) return {};
    return sock;
}

std::string roundTrip(int fd, const std::string& sql) {
    std::string err, reply;
    EXPECT_TRUE(db::net::sendMessage(fd, sql, db::net::kMaxRequestBytes, err));
    EXPECT_TRUE(db::net::recvMessage(fd, reply, db::net::kMaxResponseBytes, err) ==
                db::net::RecvStatus::Ok);
    return reply;
}

}  // namespace

// La prueba pedida por el profesor: cliente 1 inserta, cliente 2 (otra conexion) consulta.
TEST_CASE(insert_from_one_client_is_visible_to_another_client_over_tcp) {
    InsertFixture f;
    db::net::ServerConfig cfg;
    cfg.host = "127.0.0.1"; cfg.port = 0; cfg.maxClients = 8; cfg.verbose = false;
    db::net::TCPServer server([&f](const std::string& sql) { return f.engine.query(sql); }, cfg);
    std::string err;
    EXPECT_TRUE(server.start(err));

    {
        auto c1 = connectTo(server.port());
        EXPECT_TRUE(c1.valid());
        const auto reply = roundTrip(c1.get(), "INSERT INTO productos VALUES (3, 'Regla', 2.5, TRUE);");
        EXPECT_TRUE(reply.rfind("OK 1 ", 0) == 0);
        EXPECT_TRUE(reply.find("1 fila insertada") != std::string::npos);
    }   // el cliente 1 se desconecta

    {
        auto c2 = connectTo(server.port());
        EXPECT_TRUE(c2.valid());
        const auto one = roundTrip(c2.get(), "SELECT * FROM productos WHERE id = 3;");
        EXPECT_TRUE(one.rfind("OK 1 ", 0) == 0);
        EXPECT_TRUE(one.find("Regla") != std::string::npos);
        EXPECT_TRUE(one.find("Index Scan (B+Tree, disco)") != std::string::npos);
        EXPECT_TRUE(roundTrip(c2.get(), "SELECT * FROM productos;").rfind("OK 3 ", 0) == 0);
    }
    server.stop();
}

TEST_CASE(duplicate_primary_key_is_rejected_with_and_without_index) {
    for (bool indexes : {true, false}) {
        InsertFixture f(indexes);
        const auto r = f.q("INSERT INTO productos VALUES (1, 'Otro', 1.0, TRUE);");
        EXPECT_TRUE(!r.ok);
        EXPECT_EQ(r.stage, std::string("Ejecucion"));
        EXPECT_TRUE(r.errorMsg.find("duplicada") != std::string::npos);
        EXPECT_EQ(f.count("SELECT * FROM productos;"), 2U);
        EXPECT_TRUE(f.q("INSERT INTO productos VALUES (3, 'Ok', 1.0, TRUE);").ok);
        EXPECT_TRUE(!f.q("INSERT INTO productos VALUES (3, 'Dup', 1.0, TRUE);").ok);
        EXPECT_EQ(f.count("SELECT * FROM productos;"), 3U);
    }
}

TEST_CASE(insert_creates_missing_table_file_and_its_index) {
    InsertFixture f;
    EXPECT_TRUE(!f.engine.hasIndex("nueva"));
    EXPECT_TRUE(f.q("INSERT INTO nueva VALUES (1, 'a');").ok);
    EXPECT_TRUE(f.engine.hasIndex("nueva"));
    const auto r = f.q("SELECT * FROM nueva WHERE id = 1;");
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.result.rows.size(), 1U);
    EXPECT_EQ(r.result.executionPlan, std::string("Index Scan (B+Tree, disco)"));
    EXPECT_TRUE(!f.q("INSERT INTO nueva VALUES (1, 'b');").ok);
}

TEST_CASE(insert_promotes_int_to_float_and_rejects_bad_types) {
    InsertFixture f;
    EXPECT_TRUE(f.q("INSERT INTO productos VALUES (9, 'x', 3, TRUE);").ok);
    const auto r = f.q("SELECT precio FROM productos WHERE id = 9;");
    EXPECT_EQ(r.result.rows[0].columns[0].second, std::string("3.0"));
    EXPECT_EQ(f.q("INSERT INTO productos VALUES (10, 'x', 'caro', TRUE);").stage, std::string("Semantico"));
    EXPECT_EQ(f.q("INSERT INTO productos VALUES (10, 'x');").stage, std::string("Semantico"));
}

TEST_CASE(concurrent_inserts_and_selects_stay_consistent) {
    InsertFixture f;
    const db::sql::SQLEngine& engine = f.engine;
    std::atomic<bool> done{false};
    std::atomic<int> bad{0}, inserted{0};

    std::vector<std::thread> readers, writers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&] {
            while (!done.load()) {
                const auto all = engine.query("SELECT * FROM productos;");
                if (!all.ok || all.result.rows.size() < 2U) ++bad;
                const auto one = engine.query("SELECT nombre FROM productos WHERE id = 1;");
                if (!one.ok || one.result.rows.size() != 1U) ++bad;
            }
        });
    }
    for (int w = 0; w < 8; ++w) {
        writers.emplace_back([&, w] {
            for (int i = 0; i < 50; ++i) {
                const int id = 1000 + w * 50 + i;
                const auto r = engine.query("INSERT INTO productos VALUES (" + std::to_string(id) +
                                            ", 'n" + std::to_string(id) + "', 1.5, TRUE);");
                if (r.ok) ++inserted; else ++bad;
            }
        });
    }
    for (auto& t : writers) t.join();
    done.store(true);
    for (auto& t : readers) t.join();

    EXPECT_EQ(bad.load(), 0);
    EXPECT_EQ(inserted.load(), 400);
    EXPECT_EQ(f.count("SELECT * FROM productos;"), 402U);
    for (int id = 1000; id < 1400; ++id) {
        EXPECT_EQ(f.count("SELECT id FROM productos WHERE id = " + std::to_string(id) + ";"), 1U);
    }
}

TEST_CASE(racing_inserts_of_the_same_key_let_exactly_one_win) {
    InsertFixture f;
    const db::sql::SQLEngine& engine = f.engine;
    std::atomic<int> wins{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            if (engine.query("INSERT INTO productos VALUES (5000, 'carrera', 1.0, TRUE);").ok) ++wins;
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(wins.load(), 1);
    EXPECT_EQ(f.count("SELECT * FROM productos WHERE id = 5000;"), 1U);
}

TEST_CASE(range_selects_stay_consistent_while_inserting) {
    InsertFixture f;
    const db::sql::SQLEngine& engine = f.engine;
    std::atomic<bool> done{false};
    std::atomic<int> bad{0};

    std::vector<std::thread> readers, writers;
    for (int r = 0; r < 4; ++r) {
        readers.emplace_back([&] {
            while (!done.load()) {
                const auto res = engine.query(
                    "SELECT id FROM productos WHERE id >= 1000 AND id < 1400;");
                if (!res.ok) { ++bad; continue; }
                std::set<std::string> seen;
                for (const auto& row : res.result.rows) seen.insert(row.columns[0].second);
                if (seen.size() != res.result.rows.size()) ++bad;     // sin duplicados
            }
        });
    }
    for (int w = 0; w < 4; ++w) {
        writers.emplace_back([&, w] {
            for (int i = 0; i < 100; ++i) {
                const int id = 1000 + w * 100 + i;
                if (!engine.query("INSERT INTO productos VALUES (" + std::to_string(id) +
                                  ", 'n', 1.5, TRUE);").ok) ++bad;
            }
        });
    }
    for (auto& t : writers) t.join();
    done.store(true);
    for (auto& t : readers) t.join();

    EXPECT_EQ(bad.load(), 0);
    const auto all = engine.query("SELECT id FROM productos WHERE id >= 1000 AND id < 1400;");
    EXPECT_EQ(all.result.executionPlan, std::string("Index Range Scan (B+Tree, disco)"));
    EXPECT_EQ(all.result.rows.size(), 400U);
}

TEST_CASE(index_survives_clean_restart_and_is_rebuilt_when_the_data_file_changes) {
    DirGuard guard{InsertFixture::populate(InsertFixture::makeDir())};
    const auto& dir = guard.dir;
    {
        db::sql::SQLEngine first(InsertFixture::makeCatalog(dir), true, 8);
        EXPECT_TRUE(!first.indexLoadedFromDisk("productos"));     // primer arranque: se construye
        EXPECT_TRUE(first.query("INSERT INTO productos VALUES (7, 'Persistente', 9.0, FALSE);").ok);
    }   // apagado limpio: checkpoint de los indices

    {
        db::sql::SQLEngine second(InsertFixture::makeCatalog(dir), true, 8);
        EXPECT_TRUE(second.indexLoadedFromDisk("productos"));     // cargado del .idx, sin escanear
        const auto r = second.query("SELECT nombre FROM productos WHERE id = 7;");
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.result.rows.size(), 1U);
        EXPECT_EQ(r.result.rows[0].columns[0].second, std::string("Persistente"));
        EXPECT_EQ(r.result.executionPlan, std::string("Index Scan (B+Tree, disco)"));
        EXPECT_TRUE(second.query("INSERT INTO productos VALUES (8, 'Otra', 1.0, TRUE);").ok);
    }

    // Alguien modifica el .dat por fuera del servidor: la huella ya no coincide.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        storage::RecordManager rm((dir / "productos.dat").string());
        rm.insert(Tuple{std::int64_t{99}, std::string("externo"), 1.0, true});
    }
    {
        db::sql::SQLEngine third(InsertFixture::makeCatalog(dir), true, 8);
        EXPECT_TRUE(!third.indexLoadedFromDisk("productos"));     // se reconstruyo
        const auto r = third.query("SELECT nombre FROM productos WHERE id = 99;");
        EXPECT_EQ(r.result.rows.size(), 1U);
        EXPECT_EQ(r.result.executionPlan, std::string("Index Scan (B+Tree, disco)"));
        EXPECT_EQ(third.query("SELECT id FROM productos WHERE id >= 7;").result.rows.size(), 3U);
    }
}

TEST_CASE(stale_index_is_ignored_when_the_data_file_is_replaced_underneath) {
    DirGuard guard{InsertFixture::populate(InsertFixture::makeDir())};
    const auto& dir = guard.dir;
    db::sql::SQLEngine engine(InsertFixture::makeCatalog(dir), true, 8);
    EXPECT_TRUE(engine.hasIndex("productos"));

    // Como un db_seed con el servidor encendido: el .dat se regenera por fuera.
    std::filesystem::remove(dir / "productos.dat");
    {
        storage::RecordManager rm((dir / "productos.dat").string());
        for (int i = 1; i <= 50; ++i) {
            rm.insert(Tuple{std::int64_t{i}, std::string("nuevo"), 1.0, true});
        }
    }

    const auto r = engine.query("SELECT nombre FROM productos WHERE id = 40;");
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.result.rows.size(), 1U);                                   // no se pierde la fila
    EXPECT_EQ(r.result.executionPlan, std::string("Full Table Scan (disco)"));

    // El INSERT descarta el indice y el escritor viejos y trabaja sobre el archivo nuevo.
    EXPECT_TRUE(engine.query("INSERT INTO productos VALUES (51, 'x', 1.0, TRUE);").ok);
    EXPECT_TRUE(!engine.query("INSERT INTO productos VALUES (40, 'x', 1.0, TRUE);").ok);
    EXPECT_EQ(engine.query("SELECT id FROM productos;").result.rows.size(), 51U);
    const auto again = engine.query("SELECT nombre FROM productos WHERE id = 51;");
    EXPECT_EQ(again.result.rows.size(), 1U);
    EXPECT_EQ(again.result.executionPlan, std::string("Index Scan (B+Tree, disco)"));
}

TEST_CASE(clean_shutdown_does_not_bless_a_stale_index) {
    DirGuard guard{InsertFixture::populate(InsertFixture::makeDir())};
    const auto& dir = guard.dir;
    {
        db::sql::SQLEngine engine(InsertFixture::makeCatalog(dir), true, 8);
        std::filesystem::remove(dir / "productos.dat");
        {
            storage::RecordManager rm((dir / "productos.dat").string());
            for (int i = 1; i <= 50; ++i) {
                rm.insert(Tuple{std::int64_t{i}, std::string("nuevo"), 1.0, true});
            }
        }
    }   // apagado ordenado: NO debe sellar el indice viejo con la huella nueva

    db::sql::SQLEngine again(InsertFixture::makeCatalog(dir), true, 8);
    EXPECT_TRUE(!again.indexLoadedFromDisk("productos"));                  // se reconstruyo
    const auto r = again.query("SELECT nombre FROM productos WHERE id = 40;");
    EXPECT_EQ(r.result.rows.size(), 1U);
    EXPECT_EQ(r.result.executionPlan, std::string("Index Scan (B+Tree, disco)"));
}