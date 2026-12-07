#include "test_framework.hpp"

#include "execution_engine/SQLEngine.hpp"
#include "lexer/lexer.h"
#include "parser_ll1/grammar.h"
#include "parser_ll1/parse_table.h"
#include "storage/RecordManager.hpp"
#include "storage/TupleSerializer.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include <unistd.h>

// Pruebas de la etapa E1: BOOLEAN de extremo a extremo
// (almacenamiento -> lexer -> gramatica -> AST -> semantico -> ejecucion).

namespace {

using storage::Tuple;

// Tabla de prueba: personas(id INT pk, edad INT, activo BOOLEAN)
const char* const kCatalog =
    "table_name,column_name,data_type,is_primary_key\n"
    "personas,id,INT,true\n"
    "personas,edad,INT,false\n"
    "personas,activo,BOOLEAN,false\n";

// El motor lee de DISCO (igual que db_server): los datos se escriben en un archivo
// temporal ANTES de crear el motor, y el catalogo apunta a ese archivo.
struct Fixture {
    std::filesystem::path dir;
    db::sql::SQLEngine engine;

    static std::filesystem::path makeDir() {
        static std::atomic<int> counter{0};
        auto d = std::filesystem::temp_directory_path() /
                 ("db_e1_bool_" + std::to_string(::getpid()) + "_" + std::to_string(counter++));
        std::filesystem::remove_all(d);
        std::filesystem::create_directories(d);
        return d;
    }

    static sem::CatalogManager makeCatalog(const std::filesystem::path& dir) {
        sem::CatalogManager catalog;
        std::string error;
        if (!catalog.loadFromString(kCatalog, error, dir.string())) {
            throw std::runtime_error("catalogo de prueba invalido: " + error);
        }
        return catalog;
    }

    static const std::filesystem::path& populate(const std::filesystem::path& dir) {
        storage::RecordManager records((dir / "personas.dat").string());
        records.insert(Tuple{std::int64_t{1}, std::int64_t{20}, true});
        records.insert(Tuple{std::int64_t{2}, std::int64_t{17}, true});
        records.insert(Tuple{std::int64_t{3}, std::int64_t{30}, false});
        records.insert(Tuple{std::int64_t{4}, std::int64_t{18}, true});
        records.insert(Tuple{std::int64_t{5}, std::int64_t{18}, false});
        return dir;
    }

    Fixture() : dir(makeDir()), engine(makeCatalog(populate(dir))) {}
    ~Fixture() { std::error_code ec; std::filesystem::remove_all(dir, ec); }

    // Devuelve la primera columna de cada fila, unida con comas ("1,4").
    std::string ids(const std::string& sql) {
        const auto response = engine.query(sql);
        if (!response.ok) {
            return "ERROR[" + response.stage + "]";
        }
        std::string out;
        for (const auto& row : response.result.rows) {
            if (!out.empty()) out += ",";
            out += row.columns.at(0).second;
        }
        return out;
    }
};

std::vector<Token> lex(const std::string& sql) {
    Lexer lexer(sql);
    return lexer.tokenizeAll();
}

}  // namespace

// ── Almacenamiento ──────────────────────────────────────────────

TEST_CASE(bool_value_round_trips_through_the_tuple_serializer) {
    const Tuple tuple{std::int64_t{7}, true, false, std::string{"x"}, 2.5};
    const auto bytes = storage::TupleSerializer::serialize(tuple);
    EXPECT_TRUE(storage::TupleSerializer::deserialize(bytes) == tuple);

    // Formato: 4 bytes de cantidad de campos, luego etiqueta 3 + 1 byte (0 o 1).
    const auto single = storage::TupleSerializer::serialize(Tuple{true});
    EXPECT_EQ(single.size(), 6U);
    EXPECT_EQ(static_cast<int>(single[4]), 3);
    EXPECT_EQ(static_cast<int>(single[5]), 1);
    EXPECT_EQ(static_cast<int>(
                  storage::TupleSerializer::serialize(Tuple{false})[5]), 0);
}

TEST_CASE(serializer_rejects_invalid_or_truncated_booleans) {
    auto bytes = storage::TupleSerializer::serialize(Tuple{true});

    auto corrupted = bytes;
    corrupted[5] = 2;   // un booleano solo puede ser 0 o 1
    bool rejectedValue = false;
    try {
        (void)storage::TupleSerializer::deserialize(corrupted);
    } catch (const std::runtime_error&) {
        rejectedValue = true;
    }
    EXPECT_TRUE(rejectedValue);

    bytes.pop_back();   // falta el byte del valor
    bool rejectedTruncated = false;
    try {
        (void)storage::TupleSerializer::deserialize(bytes);
    } catch (const std::runtime_error&) {
        rejectedTruncated = true;
    }
    EXPECT_TRUE(rejectedTruncated);
}

TEST_CASE(bool_values_survive_page_storage) {
    storage::RecordManager records;
    const auto id = records.insert(Tuple{std::int64_t{1}, true});
    EXPECT_TRUE(records.get(id)->tuple == (Tuple{std::int64_t{1}, true}));
}

// ── Lexer y gramatica ───────────────────────────────────────────

TEST_CASE(lexer_recognizes_true_and_false_in_any_case) {
    const auto tokens = lex("TRUE false True");
    EXPECT_EQ(tokens.size(), 4U);   // tres literales + EOF
    for (int i = 0; i < 3; ++i) {
        EXPECT_TRUE(tokens[i].type == TokenType::BOOLEAN_LITERAL);
    }
    EXPECT_EQ(tokens[0].value, std::string("true"));
    EXPECT_EQ(tokens[1].value, std::string("false"));
    EXPECT_EQ(tokens[2].value, std::string("true"));
}

TEST_CASE(identifiers_that_start_with_true_stay_identifiers) {
    const auto tokens = lex("true_col falsey");
    EXPECT_TRUE(tokens[0].type == TokenType::IDENTIFIER);
    EXPECT_TRUE(tokens[1].type == TokenType::IDENTIFIER);
}

TEST_CASE(grammar_with_boolean_is_still_ll1) {
    EXPECT_EQ(ll1::productions().size(), 25U);

    const auto& table = ll1::defaultParseTable();
    EXPECT_TRUE(table.conflicts.empty());
    EXPECT_TRUE(table.isLL1());
    // Value -> bool es la produccion 25 (indice 0-based 24).
    EXPECT_EQ(table.lookup(ll1::NonTerminal::VALUE, ll1::Terminal::BOOL), 24);
}

// ── Compilador + ejecucion ──────────────────────────────────────

TEST_CASE(boolean_filter_passes_through_the_whole_pipeline) {
    Fixture f;
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo = TRUE AND edad >= 18;"),
              std::string("1,4"));
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo = FALSE;"),
              std::string("3,5"));
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo <> TRUE;"),
              std::string("3,5"));
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo = true OR edad > 25;"),
              std::string("1,2,3,4"));
}

TEST_CASE(boolean_columns_are_projected_as_true_or_false) {
    Fixture f;
    const auto response = f.engine.query("SELECT * FROM personas WHERE id = 3;");
    EXPECT_TRUE(response.ok);
    EXPECT_EQ(response.result.rows.size(), 1U);
    const auto& columns = response.result.rows[0].columns;
    EXPECT_EQ(columns.size(), 3U);
    EXPECT_EQ(columns[2].first, std::string("activo"));
    EXPECT_EQ(columns[2].second, std::string("false"));
}

TEST_CASE(boolean_comparison_between_two_columns_is_allowed) {
    Fixture f;
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo = activo;"),
              std::string("1,2,3,4,5"));
}

TEST_CASE(boolean_only_supports_equality_operators) {
    Fixture f;
    const auto response = f.engine.query("SELECT id FROM personas WHERE activo < TRUE;");
    EXPECT_TRUE(!response.ok);
    EXPECT_EQ(response.stage, std::string("Semantico"));
    EXPECT_TRUE(response.errorMsg.find("BOOLEAN solo admite") != std::string::npos);
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo >= activo;"),
              std::string("ERROR[Semantico]"));
}

TEST_CASE(boolean_cannot_be_compared_with_other_types) {
    Fixture f;
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo = 1;"),
              std::string("ERROR[Semantico]"));
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE edad = TRUE;"),
              std::string("ERROR[Semantico]"));
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo = 'true';"),
              std::string("ERROR[Semantico]"));
}

TEST_CASE(boolean_literal_must_follow_the_column_in_a_predicate) {
    // La gramatica exige  columna operador valor  (Pred -> id RelOp Value).
    Fixture f;
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE TRUE = activo;"),
              std::string("ERROR[Sintactico]"));
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo = TRUE FALSE;"),
              std::string("ERROR[Sintactico]"));
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE activo;"),
              std::string("ERROR[Sintactico]"));
}

TEST_CASE(numeric_literals_out_of_range_are_semantic_errors) {
    Fixture f;
    // El mayor entero de 64 bits entra; uno mas ya no.
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE edad < 9223372036854775807;"),
              std::string("1,2,3,4,5"));
    const auto response = f.engine.query(
        "SELECT id FROM personas WHERE edad = 9223372036854775808;");
    EXPECT_TRUE(!response.ok);
    EXPECT_EQ(response.stage, std::string("Semantico"));
    EXPECT_TRUE(response.errorMsg.find("LITERAL_OUT_OF_RANGE") != std::string::npos);
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE edad = 99999999999999999999;"),
              std::string("ERROR[Semantico]"));
    EXPECT_EQ(f.ids("SELECT id FROM personas WHERE edad >= -9223372036854775808;"),
              std::string("1,2,3,4,5"));
}
