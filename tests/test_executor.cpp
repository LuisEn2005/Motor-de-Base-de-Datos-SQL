#include "test_framework.hpp"

#include "execution_engine/ExpressionEvaluator.hpp"
#include "execution_engine/SQLEngine.hpp"
#include "lexer/lexer.h"
#include "parser_ll1/parse_table.h"
#include "parser_ll1/parser.h"
#include "semantic_analyzer/ast_builder.h"
#include "semantic_analyzer/semantic_analyzer.h"
#include "storage/RecordManager.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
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

// ════════════════════════════════════════════════════════════════
// E3 · Comparaciones por tipo, precedencia y filas corruptas.
// El ORACULO no usa el evaluador: calcula las filas esperadas con
// condiciones escritas directamente en la prueba sobre los mismos datos.
// ════════════════════════════════════════════════════════════════

namespace {

// Directorio temporal que se borra solo.
struct TempDir {
    std::filesystem::path dir = DiskFixture::makeDir();
    ~TempDir() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    std::string file(const std::string& table) const { return (dir / (table + ".dat")).string(); }
};

sem::CatalogManager catalogFrom(const char* text, const TempDir& tmp) {
    sem::CatalogManager catalog;
    std::string error;
    if (!catalog.loadFromString(text, error, tmp.dir.string())) {
        throw std::runtime_error("catalogo invalido: " + error);
    }
    return catalog;
}

// Primera columna de cada fila unida con comas ("1,4"), o "ERROR[etapa]".
std::string idsOf(const db::sql::SQLEngine& engine, const std::string& sql) {
    const auto r = engine.query(sql);
    if (!r.ok) return "ERROR[" + r.stage + "]";
    std::string out;
    for (const auto& row : r.result.rows) {
        if (!out.empty()) out += ",";
        out += row.columns.at(0).second;
    }
    return out;
}

struct OpsRow { std::int64_t id; std::int64_t n; double x; std::string s; bool b; };

// Valores repetidos a proposito: cada uno de los seis operadores da un conjunto distinto.
const std::vector<OpsRow>& opsRows() {
    static const std::vector<OpsRow> rows = {
        {1, 0, 0.5, "a",  false}, {2, 3, 2.5, "ab", true},  {3, 3, 2.5, "b",  false},
        {4, 7, 9.0, "bb", true},  {5, 2, 2.0, "B",  true},  {6, 10, 2.5, "c", false},
        {7, 3, 1.0, "b",  true},  {8, 4, 3.5, "z",  false},
    };
    return rows;
}

const char* const kOpsCatalog =
    "table_name,column_name,data_type,is_primary_key\n"
    "datos,id,INT,true\n"
    "datos,n,INT,false\n"
    "datos,x,FLOAT,false\n"
    "datos,s,VARCHAR,false\n"
    "datos,b,BOOLEAN,false\n";

void writeOpsTable(const TempDir& tmp) {
    storage::RecordManager rm(tmp.file("datos"));
    for (const auto& r : opsRows()) rm.insert(Tuple{r.id, r.n, r.x, r.s, r.b});
}

const char* const kOps[] = {"=", "<>", "<", ">", "<=", ">="};

template <typename T>
bool holds(const char* op, const T& a, const T& b) {
    const std::string o = op;
    if (o == "=")  return a == b;
    if (o == "<>") return a != b;
    if (o == "<")  return a <  b;
    if (o == ">")  return a >  b;
    if (o == "<=") return a <= b;
    return a >= b;   // ">="
}

std::string expectedIds(const std::function<bool(const OpsRow&)>& pred) {
    std::string out;
    for (const auto& r : opsRows()) {
        if (!pred(r)) continue;
        if (!out.empty()) out += ",";
        out += std::to_string(r.id);
    }
    return out;
}

// Una consulta ya compilada (lexer, parser, AST y semantico) para llamar al evaluador sin el motor.
struct Compiled {
    std::vector<Token> tokens;
    sem::BuildResult built;
    const sem::TableInfo* table = nullptr;
    const sem::ExprNode* where() const { return built.ast->whereClause.get(); }
};

Compiled compile(const sem::CatalogManager& catalog, const std::string& sql) {
    Compiled c;
    Lexer lexer(sql);
    c.tokens = lexer.tokenizeAll();
    const auto parsed = ll1::parseTokens(c.tokens, ll1::defaultParseTable());
    if (!parsed.accepted) throw std::runtime_error("sintaxis invalida en la prueba: " + sql);
    c.built = sem::buildAst(c.tokens, parsed.productions);
    if (!c.built.ok || !c.built.ast) throw std::runtime_error("AST invalido en la prueba: " + sql);
    sem::SemanticAnalyzer analyzer(catalog);
    analyzer.analyze(*c.built.ast);
    if (analyzer.hasErrors()) throw std::runtime_error("semantico invalido en la prueba: " + sql);
    c.table = catalog.findTable(c.built.ast->fromTable->tableName);
    return c;
}

}  // namespace

TEST_CASE(e3_six_operators_on_int_float_varchar_match_the_oracle) {
    TempDir tmp;
    writeOpsTable(tmp);
    const db::sql::SQLEngine engine(catalogFrom(kOpsCatalog, tmp));

    for (const char* op : kOps) {
        // INT contra INT (comparacion exacta)
        EXPECT_EQ(idsOf(engine, std::string("SELECT id FROM datos WHERE n ") + op + " 3;"),
                  expectedIds([&](const OpsRow& r) { return holds<std::int64_t>(op, r.n, 3); }));
        // FLOAT contra FLOAT
        EXPECT_EQ(idsOf(engine, std::string("SELECT id FROM datos WHERE x ") + op + " 2.5;"),
                  expectedIds([&](const OpsRow& r) { return holds<double>(op, r.x, 2.5); }));
        // INT contra FLOAT: se promueve a double solo porque hay un FLOAT
        EXPECT_EQ(idsOf(engine, std::string("SELECT id FROM datos WHERE n ") + op + " 3.5;"),
                  expectedIds([&](const OpsRow& r) { return holds<double>(op, static_cast<double>(r.n), 3.5); }));
        // VARCHAR: orden lexicografico por bytes ('B' < 'a')
        EXPECT_EQ(idsOf(engine, std::string("SELECT id FROM datos WHERE s ") + op + " 'b';"),
                  expectedIds([&](const OpsRow& r) { return holds<std::string>(op, r.s, "b"); }));
    }
}

TEST_CASE(e3_boolean_supports_only_equality_and_inequality) {
    TempDir tmp;
    writeOpsTable(tmp);
    const db::sql::SQLEngine engine(catalogFrom(kOpsCatalog, tmp));

    EXPECT_EQ(idsOf(engine, "SELECT id FROM datos WHERE b = TRUE;"),
              expectedIds([](const OpsRow& r) { return r.b; }));
    EXPECT_EQ(idsOf(engine, "SELECT id FROM datos WHERE b = FALSE;"),
              expectedIds([](const OpsRow& r) { return !r.b; }));
    EXPECT_EQ(idsOf(engine, "SELECT id FROM datos WHERE b <> TRUE;"),
              expectedIds([](const OpsRow& r) { return !r.b; }));
    EXPECT_EQ(idsOf(engine, "SELECT id FROM datos WHERE b <> FALSE;"),
              expectedIds([](const OpsRow& r) { return r.b; }));
    for (const char* op : {"<", ">", "<=", ">="}) {
        EXPECT_EQ(idsOf(engine, std::string("SELECT id FROM datos WHERE b ") + op + " TRUE;"),
                  std::string("ERROR[Semantico]"));
    }
}

TEST_CASE(e3_and_binds_tighter_than_or) {
    // Ocho filas: todas las combinaciones de A (n >= 5), B (x < 2.0) y C (b = TRUE).
    TempDir tmp;
    {
        storage::RecordManager rm(tmp.file("datos"));
        std::int64_t id = 1;
        for (int a = 0; a < 2; ++a)
            for (int b = 0; b < 2; ++b)
                for (int c = 0; c < 2; ++c)
                    rm.insert(Tuple{id++, std::int64_t{a ? 9 : 1}, b ? 1.0 : 5.0, std::string("s"), c == 1});
    }
    const db::sql::SQLEngine engine(catalogFrom(kOpsCatalog, tmp));

    struct Combo { std::int64_t id; bool A, B, C; };
    std::vector<Combo> combos;
    std::int64_t id = 1;
    for (int a = 0; a < 2; ++a)
        for (int b = 0; b < 2; ++b)
            for (int c = 0; c < 2; ++c) combos.push_back({id++, a == 1, b == 1, c == 1});

    auto expected = [&](const std::function<bool(const Combo&)>& pred) {
        std::string out;
        for (const auto& k : combos) {
            if (!pred(k)) continue;
            if (!out.empty()) out += ",";
            out += std::to_string(k.id);
        }
        return out;
    };

    // a OR b AND c  ==  a OR (b AND c)
    const std::string q1 = idsOf(engine, "SELECT id FROM datos WHERE n >= 5 OR x < 2.0 AND b = TRUE;");
    EXPECT_EQ(q1, expected([](const Combo& k) { return k.A || (k.B && k.C); }));
    // ... y NO es (a OR b) AND c: la prueba solo vale si ambos conjuntos son distintos
    EXPECT_TRUE(q1 != expected([](const Combo& k) { return (k.A || k.B) && k.C; }));

    // a AND b OR c  ==  (a AND b) OR c
    const std::string q2 = idsOf(engine, "SELECT id FROM datos WHERE n >= 5 AND x < 2.0 OR b = TRUE;");
    EXPECT_EQ(q2, expected([](const Combo& k) { return (k.A && k.B) || k.C; }));
    EXPECT_TRUE(q2 != expected([](const Combo& k) { return k.A && (k.B || k.C); }));

    // a OR b AND c OR d con la misma regla
    const std::string q3 = idsOf(engine, "SELECT id FROM datos WHERE n >= 5 OR x < 2.0 AND b = TRUE OR n < 0;");
    EXPECT_EQ(q3, expected([](const Combo& k) { return k.A || (k.B && k.C); }));
}

TEST_CASE(e3_rows_with_wrong_shape_are_reported_as_corrupt_not_silently_empty) {
    TempDir tmp;
    const char* catalogText =
        "table_name,column_name,data_type,is_primary_key\n"
        "corta,id,INT,true\n"
        "corta,edad,INT,false\n"
        "corta,activo,BOOLEAN,false\n"
        "tipos,id,INT,true\n"
        "tipos,edad,INT,false\n";
    {
        storage::RecordManager rm(tmp.file("corta"));
        rm.insert(Tuple{std::int64_t{1}, std::int64_t{20}, true});
        rm.insert(Tuple{std::int64_t{2}});                        // menos columnas que el esquema
    }
    {
        storage::RecordManager rm(tmp.file("tipos"));
        rm.insert(Tuple{std::int64_t{1}, std::int64_t{20}});
        rm.insert(Tuple{std::int64_t{2}, std::string("veinte")}); // tipo distinto al del catalogo
    }
    const db::sql::SQLEngine engine(catalogFrom(catalogText, tmp));

    for (const char* sql : {
             "SELECT * FROM corta;",
             "SELECT id FROM corta;",                       // la proyeccion no toca la columna que falta
             "SELECT id FROM corta WHERE id = 1;",          // el WHERE tampoco; igual hay que fallar
             "SELECT id FROM tipos;",
             "SELECT id FROM tipos WHERE edad > 5;"}) {
        const auto r = engine.query(sql);
        EXPECT_TRUE(!r.ok);
        EXPECT_EQ(r.stage, std::string("Ejecucion"));
        EXPECT_TRUE(r.errorMsg.find("corrupto") != std::string::npos);
    }
    // El motor sigue vivo y otras consultas funcionan.
    EXPECT_TRUE(engine.query("SELECT * FROM fantasma_no_existe;").stage == "Semantico");
}

TEST_CASE(e3_evaluator_contract_is_stateless_postorder_and_thread_safe) {
    TempDir tmp;
    writeOpsTable(tmp);
    const sem::CatalogManager catalog = catalogFrom(kOpsCatalog, tmp);

    // a OR b AND c evaluado a mano sobre tuplas sueltas: n >= 5 OR x < 2.0 AND b = TRUE
    const Compiled c = compile(catalog, "SELECT id FROM datos WHERE n >= 5 OR x < 2.0 AND b = TRUE;");
    EXPECT_TRUE(c.table != nullptr);
    const auto eval = [&](std::int64_t n, double x, bool b) {
        return db::sql::evaluatePredicate(*c.where(), Tuple{std::int64_t{1}, n, x, std::string("s"), b}, *c.table);
    };
    EXPECT_TRUE(eval(9, 5.0, false));    // A solo basta (con (A OR B) AND C daria falso)
    EXPECT_TRUE(eval(1, 1.0, true));     // B AND C
    EXPECT_TRUE(!eval(1, 1.0, false));   // B sin C
    EXPECT_TRUE(!eval(1, 5.0, true));    // C sin B ni A

    // evaluateOperand devuelve el valor tipado de columnas y literales
    const Tuple row{std::int64_t{7}, std::int64_t{3}, 2.5, std::string("hola"), true};
    const auto* bin = static_cast<const sem::BinaryExprNode*>(c.where());
    const auto* firstCmp = static_cast<const sem::BinaryExprNode*>(bin->left.get());   // n >= 5
    EXPECT_TRUE(db::sql::evaluateOperand(*firstCmp->left, row, *c.table) == storage::Value{std::int64_t{3}});
    EXPECT_TRUE(db::sql::evaluateOperand(*firstCmp->right, row, *c.table) == storage::Value{std::int64_t{5}});

    // Una tupla que no cumple el esquema lanza en vez de devolver false
    bool threw = false;
    try { db::sql::evaluatePredicate(*c.where(), Tuple{std::int64_t{1}}, *c.table); }
    catch (const std::runtime_error&) { threw = true; }
    EXPECT_TRUE(threw);

    // Mismo AST compartido por 8 hilos, sin locks: resultados identicos a los secuenciales
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 2000; ++i) {
                const bool a = i % 2 == 0, b = i % 3 == 0, cc = i % 5 == 0;
                const bool got = eval(a ? 9 : 1, b ? 1.0 : 5.0, cc);
                if (got != (a || (b && cc))) ++wrong;
            }
        });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(wrong.load(), 0);
}

TEST_CASE(e3_result_reports_total_rows_time_and_exact_projection_order) {
    TempDir tmp;
    writeOpsTable(tmp);
    const db::sql::SQLEngine engine(catalogFrom(kOpsCatalog, tmp));

    const auto r = engine.query("SELECT s, id, b FROM datos WHERE n = 3;");
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.result.rows.size(), 3U);              // total de filas
    EXPECT_TRUE(r.result.elapsedMs >= 0.0);           // medido con steady_clock
    EXPECT_EQ(r.result.columnNames.size(), 3U);
    if (r.result.columnNames.size() == 3U && !r.result.rows.empty()) {
        EXPECT_EQ(r.result.columnNames[0], std::string("s"));
        EXPECT_EQ(r.result.columnNames[1], std::string("id"));
        EXPECT_EQ(r.result.columnNames[2], std::string("b"));
        const auto& first = r.result.rows[0].columns;
        EXPECT_EQ(first[0].second + "|" + first[1].second + "|" + first[2].second, std::string("ab|2|true"));
    }
}
