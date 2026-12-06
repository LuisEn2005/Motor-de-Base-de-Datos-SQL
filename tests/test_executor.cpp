#include "test_framework.hpp"

#include "execution_engine/SQLEngine.hpp"
#include "storage/RecordManager.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

// Pruebas de la etapa E3: ejecutor sobre disco (TableScanner) + evaluador sin estado.
// Comparan las FILAS EXACTAS, no solo la cantidad.

namespace {

using storage::Tuple;

const char* const kCatalog =
    "table_name,column_name,data_type,is_primary_key\n"
    "productos,id,INT,true\n"
    "productos,nombre,VARCHAR,false\n"
    "productos,precio,FLOAT,false\n"
    "productos,stock,INT,false\n"
    "productos,activo,BOOLEAN,false\n"
    "productos,codigo,INT,false\n"
    "fantasma,id,INT,true\n";   // esta en el catalogo pero NO tiene archivo .dat

struct DiskFixture {
    std::filesystem::path dir;
    db::sql::SQLEngine engine;

    static std::filesystem::path makeDir() {
        static std::atomic<int> counter{0};
        auto d = std::filesystem::temp_directory_path() /
                 ("db_e3_" + std::to_string(counter++) + "_" + std::to_string(std::rand()));
        std::filesystem::remove_all(d);
        std::filesystem::create_directories(d);
        return d;
    }

    static sem::CatalogManager makeCatalog(const std::filesystem::path& dir) {
        sem::CatalogManager catalog;
        std::string error;
        if (!catalog.loadFromString(kCatalog, error, dir.string())) {
            throw std::runtime_error("catalogo invalido: " + error);
        }
        return catalog;
    }

    static std::filesystem::path populate(const std::filesystem::path& dir) {
        {
            storage::RecordManager rm((dir / "productos.dat").string());
            rm.insert(Tuple{std::int64_t{1}, std::string("Lapiz"),    1.5,  std::int64_t{100}, true,  std::int64_t{9007199254740992LL}});
            rm.insert(Tuple{std::int64_t{2}, std::string("Cuaderno"), 12.0, std::int64_t{50},  true,  std::int64_t{9007199254740993LL}});
            rm.insert(Tuple{std::int64_t{3}, std::string("Mochila"),  89.9, std::int64_t{0},   false, std::int64_t{5}});
            rm.insert(Tuple{std::int64_t{4}, std::string("Borrador"), 0.5,  std::int64_t{200}, true,  std::int64_t{6}});
        }
        return dir;
    }

    DiskFixture() : dir(makeDir()), engine(makeCatalog(populate(dir))) {}
    ~DiskFixture() { std::error_code ec; std::filesystem::remove_all(dir, ec); }

    // Filas como texto: "1|Lapiz;2|Cuaderno" (valores unidos con |, filas con ;).
    std::string rows(const std::string& sql) const {
        const auto r = engine.query(sql);
        if (!r.ok) return "ERROR[" + r.stage + "]";
        std::string out;
        for (const auto& row : r.result.rows) {
            if (!out.empty()) out += ";";
            std::string line;
            for (const auto& c : row.columns) {
                if (!line.empty()) line += "|";
                line += c.second;
            }
            out += line;
        }
        return out;
    }
};

}  // namespace

TEST_CASE(executor_select_star_returns_exact_rows_from_disk) {
    DiskFixture f;
    EXPECT_EQ(f.rows("SELECT * FROM productos;"),
              std::string("1|Lapiz|1.5|100|true|9007199254740992;"
                          "2|Cuaderno|12.0|50|true|9007199254740993;"
                          "3|Mochila|89.9|0|false|5;"
                          "4|Borrador|0.5|200|true|6"));
    const auto r = f.engine.query("SELECT * FROM productos;");
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.result.columnNames.size(), 6U);
    EXPECT_EQ(r.result.columnNames[1], std::string("nombre"));
    EXPECT_EQ(r.result.rows.size(), 4U);
    EXPECT_TRUE(r.result.pageAccesses >= 1U);
    EXPECT_TRUE(r.result.elapsedMs >= 0.0);
}

TEST_CASE(executor_partial_projection_keeps_requested_order) {
    DiskFixture f;
    EXPECT_EQ(f.rows("SELECT nombre, id FROM productos WHERE id >= 3;"),
              std::string("Mochila|3;Borrador|4"));
    const auto r = f.engine.query("SELECT precio, nombre FROM productos WHERE id = 1;");
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.result.columnNames.size(), 2U);
    EXPECT_EQ(r.result.columnNames[0], std::string("precio"));
}

TEST_CASE(executor_zero_results_is_ok_with_header) {
    DiskFixture f;
    const auto r = f.engine.query("SELECT * FROM productos WHERE id > 100;");
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.result.rows.size(), 0U);
    EXPECT_EQ(r.result.columnNames.size(), 6U);
}

TEST_CASE(executor_filters_strings_floats_and_logic) {
    DiskFixture f;
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE nombre = 'Lapiz';"), std::string("1"));
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE nombre < 'Cuaderno';"), std::string("4"));
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE precio > 10.0;"), std::string("2;3"));
    // INT contra FLOAT: se promueve a double solo en este caso
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE stock > 99.5;"), std::string("1;4"));
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE activo = TRUE AND stock < 150;"), std::string("1;2"));
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE activo = FALSE OR precio < 1.0;"), std::string("3;4"));
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE stock <> 50;"), std::string("1;3;4"));
}

TEST_CASE(executor_int_comparison_is_exact_beyond_2_pow_53) {
    DiskFixture f;
    // Con double, 9007199254740993 == 9007199254740992; con int64 exacto no.
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE codigo = 9007199254740993;"), std::string("2"));
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE codigo = 9007199254740992;"), std::string("1"));
    EXPECT_EQ(f.rows("SELECT id FROM productos WHERE codigo > 9007199254740992;"), std::string("2"));
}

TEST_CASE(engine_reports_stage_and_message_for_each_failure) {
    DiskFixture f;
    EXPECT_EQ(f.engine.query("SELECT @ FROM productos;").stage, std::string("Lexico"));
    EXPECT_EQ(f.engine.query("SELECT FROM productos;").stage, std::string("Sintactico"));
    EXPECT_EQ(f.engine.query("SELECT * FROM nada;").stage, std::string("Semantico"));
    EXPECT_EQ(f.engine.query("SELECT zzz FROM productos;").stage, std::string("Semantico"));
    EXPECT_EQ(f.engine.query("SELECT * FROM productos WHERE codigo = 99999999999999999999;").stage,
              std::string("Semantico"));
    for (const char* sql : {"SELECT @ FROM productos;", "SELECT * FROM nada;"}) {
        EXPECT_TRUE(!f.engine.query(sql).ok);
        EXPECT_TRUE(!f.engine.query(sql).errorMsg.empty());
    }
}

TEST_CASE(engine_converts_missing_table_file_into_execution_error) {
    DiskFixture f;
    // 'fantasma' existe en el catalogo pero su .dat no: no debe lanzar ni caerse.
    const auto r = f.engine.query("SELECT * FROM fantasma;");
    EXPECT_TRUE(!r.ok);
    EXPECT_EQ(r.stage, std::string("Ejecucion"));
    EXPECT_TRUE(!r.errorMsg.empty());
}

TEST_CASE(engine_is_safe_to_query_from_many_threads) {
    DiskFixture f;
    const db::sql::SQLEngine& engine = f.engine;   // query() es const
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&engine, &wrong, t] {
            for (int i = 0; i < 50; ++i) {
                const auto a = engine.query("SELECT id FROM productos WHERE activo = TRUE;");
                const auto b = engine.query("SELECT * FROM productos WHERE id = " + std::to_string(1 + (t + i) % 4) + ";");
                if (!a.ok || a.result.rows.size() != 3U || !b.ok || b.result.rows.size() != 1U) ++wrong;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(wrong.load(), 0);
}
