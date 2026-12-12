#include "test_framework.hpp"

#include "execution_engine/SQLEngine.hpp"
#include "storage/RecordManager.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

// Pruebas de la etapa E6: indice B-Tree en memoria sobre las claves primarias INT
// de las tablas en disco, lectura puntual por RowID con flujo propio y equivalencia
// exacta frente a Full Table Scan.

namespace {

struct DiskIndexFixture {
    std::filesystem::path dir;
    sem::CatalogManager catalog;

    DiskIndexFixture() {
        static std::atomic<int> counter{0};
        dir = std::filesystem::temp_directory_path() /
              ("db_e6_idx_" + std::to_string(counter++) + "_" + std::to_string(std::rand()));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);

        const std::string schema =
            "table_name,column_name,data_type,is_primary_key\n"
            "estudiantes,id,INT,true\n"
            "estudiantes,nombre,VARCHAR,false\n"
            "estudiantes,edad,INT,false\n"
            "estudiantes,activo,BOOLEAN,false\n"
            "cursos,codigo,INT,true\n"
            "cursos,titulo,VARCHAR,false\n"
            "cursos,vigente,BOOLEAN,false\n"
            "logs,mensaje,VARCHAR,false\n"; // sin PK INT: no debe indexarse

        std::string err;
        if (!catalog.loadFromString(schema, err, dir.string())) {
            throw std::runtime_error("catalogo E6 invalido: " + err);
        }

        {
            storage::RecordManager rm((dir / "estudiantes.dat").string());
            for (std::int64_t i = 1; i <= 1000; ++i) {
                rm.insert(storage::Tuple{
                    i,
                    std::string("Est_") + std::to_string(i),
                    static_cast<std::int64_t>(18 + (i % 15)),
                    (i % 2) == 0});
            }
        }
        {
            storage::RecordManager rm((dir / "cursos.dat").string());
            for (std::int64_t c = 101; c <= 1100; ++c) {
                rm.insert(storage::Tuple{
                    c,
                    std::string("Curso_") + std::to_string(c),
                    (c % 3) != 0});
            }
        }
        {
            storage::RecordManager rm((dir / "logs.dat").string());
            rm.insert(storage::Tuple{std::string("boot ok")});
        }
    }

    ~DiskIndexFixture() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::string serializeRows(const db::sql::SQLResponse& r) {
    if (!r.ok) {
        return "ERROR[" + r.stage + "]:" + r.errorMsg;
    }
    std::string out;
    for (const auto& col : r.result.columnNames) {
        out += col + ",";
    }
    out += "\n";
    for (const auto& row : r.result.rows) {
        for (const auto& cell : row.columns) {
            out += cell.second + "|";
        }
        out += "\n";
    }
    return out;
}

} // namespace

TEST_CASE(e6_range_queries_use_the_bplus_leaf_chain_and_match_full_scan) {
    DiskIndexFixture fix;
    const db::sql::SQLEngine indexedEngine(fix.catalog, true, 16);
    const db::sql::SQLEngine seqEngine(fix.catalog, false);

    // Solo estudiantes (PK id) y cursos (PK codigo) tienen indice; logs no.
    EXPECT_EQ(indexedEngine.indexCount(), 2U);
    EXPECT_TRUE(indexedEngine.hasIndex("estudiantes"));
    EXPECT_TRUE(indexedEngine.hasIndex("cursos"));
    EXPECT_TRUE(!indexedEngine.hasIndex("logs"));

    // 1. Igualdad directa por PK y en cadena AND -> usa Index Scan (B+Tree, disco)
    const std::vector<std::string> indexedQueries = {
        "SELECT * FROM estudiantes WHERE id = 750;",
        "SELECT nombre, edad FROM estudiantes WHERE id = 42;",
        "SELECT id, nombre FROM estudiantes WHERE activo = TRUE AND id = 500;",
        "SELECT id, nombre FROM estudiantes WHERE activo = TRUE AND id = 501;", // re-evalua WHERE -> 0 filas
        "SELECT * FROM estudiantes WHERE id = 999999;",                        // clave inexistente -> 0 filas
        "SELECT codigo, titulo FROM cursos WHERE codigo = 650 AND vigente = TRUE;",
        "SELECT * FROM estudiantes WHERE id = 10 AND edad >= 18 AND activo = TRUE;",
    };

    for (const auto& sql : indexedQueries) {
        const auto idxRes = indexedEngine.query(sql);
        const auto seqRes = seqEngine.query(sql);
        EXPECT_TRUE(idxRes.ok);
        EXPECT_TRUE(seqRes.ok);
        EXPECT_EQ(idxRes.result.executionPlan, std::string("Index Scan (B+Tree, disco)"));
        EXPECT_EQ(seqRes.result.executionPlan, std::string("Full Table Scan (disco)"));
        EXPECT_TRUE(idxRes.result.pageAccesses < seqRes.result.pageAccesses);
        EXPECT_EQ(serializeRows(idxRes), serializeRows(seqRes));
    }
    
    const std::vector<std::string> rangeQueries = {
        "SELECT * FROM estudiantes WHERE id >= 990;",
        "SELECT id, nombre FROM estudiantes WHERE id > 100 AND id < 110;",
        "SELECT id FROM estudiantes WHERE id <= 5;",
        "SELECT id FROM estudiantes WHERE id > 200 AND edad >= 20 AND activo = TRUE;",
        "SELECT * FROM estudiantes WHERE id > 5000;",              // vacia
        "SELECT * FROM estudiantes WHERE id > 10 AND id < 5;",     // contradictoria
        "SELECT codigo, titulo FROM cursos WHERE codigo >= 1090;",
    };

    for (const auto& sql : rangeQueries) {
        const auto idx = indexedEngine.query(sql);
        const auto seq = seqEngine.query(sql);
        EXPECT_TRUE(idx.ok);
        EXPECT_TRUE(seq.ok);
        EXPECT_EQ(idx.result.executionPlan, std::string("Index Range Scan (B+Tree, disco)"));
        EXPECT_EQ(seq.result.executionPlan, std::string("Full Table Scan (disco)"));
        EXPECT_EQ(serializeRows(idx), serializeRows(seq));
    }

    // 2. Bajo OR o rangos o columna no indexada -> nunca usa indice (Full Table Scan)
    const std::vector<std::string> seqQueries = {
        "SELECT * FROM estudiantes WHERE id = 5 OR id = 10;",
        "SELECT * FROM estudiantes WHERE activo = TRUE AND id = 5 OR edad > 30;",
        "SELECT * FROM estudiantes WHERE edad = 20;",
        "SELECT * FROM logs WHERE mensaje = 'boot ok';",
    };

    for (const auto& sql : seqQueries) {
        const auto idxRes = indexedEngine.query(sql);
        const auto seqRes = seqEngine.query(sql);
        EXPECT_TRUE(idxRes.ok);
        EXPECT_TRUE(seqRes.ok);
        EXPECT_EQ(idxRes.result.executionPlan, std::string("Full Table Scan (disco)"));
        EXPECT_EQ(serializeRows(idxRes), serializeRows(seqRes));
    }

    const auto narrow = indexedEngine.query(
        "SELECT * FROM estudiantes WHERE id > 100 AND id < 110;");
    EXPECT_EQ(narrow.result.rows.size(), 9U);
    EXPECT_TRUE(narrow.result.pageAccesses <
                seqEngine.query("SELECT * FROM estudiantes WHERE id > 100 AND id < 110;")
                    .result.pageAccesses);

    // Rangos bajo OR o sobre columnas no indexadas siguen siendo Full Table Scan.
    EXPECT_EQ(indexedEngine.query("SELECT * FROM estudiantes WHERE id > 5 OR id < 3;")
                  .result.executionPlan, std::string("Full Table Scan (disco)"));
    EXPECT_EQ(indexedEngine.query("SELECT * FROM estudiantes WHERE edad > 20;")
                  .result.executionPlan, std::string("Full Table Scan (disco)"));
}

TEST_CASE(e6_index_scan_on_disk_is_thread_safe_across_eight_threads) {
    DiskIndexFixture fix;
    const db::sql::SQLEngine indexedEngine(fix.catalog, true, 16);
    const db::sql::SQLEngine seqEngine(fix.catalog, false);

    std::atomic<int> mismatches{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < 40; ++i) {
                const std::int64_t id = 1 + ((t * 100 + i) % 1000);
                const std::string q1 = "SELECT * FROM estudiantes WHERE id = " + std::to_string(id) + ";";
                const std::string q2 = "SELECT codigo, titulo FROM cursos WHERE codigo = " +
                                       std::to_string(100 + id) + " AND vigente = TRUE;";
                const auto r1 = indexedEngine.query(q1);
                const auto r2 = indexedEngine.query(q2);
                if (!r1.ok || r1.result.executionPlan != "Index Scan (B+Tree, disco)" ||
                    r1.result.rows.size() != 1U ||
                    r1.result.rows[0].columns[0].second != std::to_string(id)) {
                    ++mismatches;
                    return;
                }
                if (!r2.ok || r2.result.executionPlan != "Index Scan (B+Tree, disco)") {
                    ++mismatches;
                    return;
                }
                if (serializeRows(r2) != serializeRows(seqEngine.query(q2))) {
                    ++mismatches;
                    return;
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    EXPECT_EQ(mismatches.load(), 0);
}
