#include "test_framework.hpp"

#include "lexer/lexer.h"
#include "parser_ll1/grammar.h"
#include "parser_ll1/parse_table.h"
#include "parser_ll1/parser.h"
#include "semantic_analyzer/ast_builder.h"
#include "semantic_analyzer/semantic_analyzer.h"

#include <string>
#include <vector>

namespace {

const char* const kCatalog =
    "table_name,column_name,data_type,is_primary_key\n"
    "personas,id,INT,true\n"
    "personas,nombre,VARCHAR,false\n"
    "personas,saldo,FLOAT,false\n"
    "personas,activo,BOOLEAN,false\n";

sem::CatalogManager makeCatalog() {
    sem::CatalogManager c;
    std::string err;
    if (!c.loadFromString(kCatalog, err)) throw std::runtime_error(err);
    return c;
}

struct Front {
    bool parsed = false;
    bool semOk = false;
    sem::StatementBuildResult built;
    std::vector<sem::SemanticDiagnostic> diags;

    bool has(sem::SemanticErrorKind k) const {
        for (const auto& d : diags) if (d.kind == k) return true;
        return false;
    }
};

Front run(const std::string& sql) {
    static const sem::CatalogManager catalog = makeCatalog();
    Front f;
    Lexer lexer(sql);
    const auto tokens = lexer.tokenizeAll();
    if (lexer.hasErrors()) return f;
    const auto pr = ll1::parseTokens(tokens, ll1::defaultParseTable());
    if (!pr.accepted) return f;
    f.parsed = true;
    f.built = sem::buildStatement(tokens, pr.productions);
    if (!f.built.ok || !f.built.insert) return f;
    sem::SemanticAnalyzer analyzer(catalog);
    f.semOk = analyzer.analyze(*f.built.insert);
    f.diags = analyzer.diagnostics();
    return f;
}

}  // namespace

TEST_CASE(lexer_recognizes_insert_keywords_and_parentheses) {
    Lexer lexer("insert INTO t Values (1)");
    const auto t = lexer.tokenizeAll();
    EXPECT_TRUE(t[0].type == TokenType::KEYWORD_INSERT);
    EXPECT_TRUE(t[1].type == TokenType::KEYWORD_INTO);
    EXPECT_TRUE(t[3].type == TokenType::KEYWORD_VALUES);
    EXPECT_TRUE(t[4].type == TokenType::LEFT_PAREN);
    EXPECT_TRUE(t[6].type == TokenType::RIGHT_PAREN);
}

TEST_CASE(grammar_with_insert_is_still_ll1) {
    EXPECT_EQ(ll1::productions().size(), 31U);
    const auto& table = ll1::defaultParseTable();
    EXPECT_TRUE(table.isLL1());
    EXPECT_EQ(table.lookup(ll1::NonTerminal::STMT, ll1::Terminal::SELECT), 25);
    EXPECT_EQ(table.lookup(ll1::NonTerminal::STMT, ll1::Terminal::INSERT), 26);
}

TEST_CASE(valid_insert_builds_ast_and_passes_semantics) {
    const auto f = run("INSERT INTO personas VALUES (1, 'Ana; Paz', 10, TRUE);");
    EXPECT_TRUE(f.parsed);
    EXPECT_TRUE(f.built.ok);
    EXPECT_TRUE(f.built.insert != nullptr);
    EXPECT_TRUE(f.built.select == nullptr);
    EXPECT_EQ(f.built.insert->values.size(), 4U);
    EXPECT_EQ(f.built.insert->table->tableName, std::string("personas"));
    EXPECT_TRUE(f.semOk);   // INT 10 en columna FLOAT: promovido
}

TEST_CASE(select_still_builds_through_build_statement) {
    Lexer lexer("SELECT id FROM personas WHERE id = 1;");
    const auto tokens = lexer.tokenizeAll();
    const auto pr = ll1::parseTokens(tokens, ll1::defaultParseTable());
    EXPECT_TRUE(pr.accepted);
    const auto st = sem::buildStatement(tokens, pr.productions);
    EXPECT_TRUE(st.ok);
    EXPECT_TRUE(st.select != nullptr);
    EXPECT_TRUE(st.insert == nullptr);
    EXPECT_TRUE(sem::buildAst(tokens, pr.productions).ok);
}

TEST_CASE(malformed_inserts_are_syntax_errors) {
    EXPECT_TRUE(!run("INSERT INTO personas VALUES ();").parsed);
    EXPECT_TRUE(!run("INSERT INTO personas VALUES (1,);").parsed);
    EXPECT_TRUE(!run("INSERT personas VALUES (1);").parsed);
    EXPECT_TRUE(!run("INSERT INTO personas VALUES (1)").parsed);
    EXPECT_TRUE(!run("INSERT INTO personas (1);").parsed);
}

TEST_CASE(insert_semantic_errors_are_reported) {
    using K = sem::SemanticErrorKind;
    auto f = run("INSERT INTO personas VALUES (1, 'Ana');");
    EXPECT_TRUE(f.parsed && !f.semOk && f.has(K::VALUE_COUNT_MISMATCH));

    f = run("INSERT INTO personas VALUES ('x', 'Ana', 1.5, TRUE);");
    EXPECT_TRUE(!f.semOk && f.has(K::TYPE_MISMATCH));

    f = run("INSERT INTO personas VALUES (1.5, 'Ana', 1.5, TRUE);");   // FLOAT en INT
    EXPECT_TRUE(!f.semOk && f.has(K::TYPE_MISMATCH));

    f = run("INSERT INTO personas VALUES (1, 'Ana', 1.5, 1);");        // INT en BOOLEAN
    EXPECT_TRUE(!f.semOk && f.has(K::TYPE_MISMATCH));

    f = run("INSERT INTO personas VALUES (id, 'Ana', 1.5, TRUE);");
    EXPECT_TRUE(!f.semOk && f.has(K::VALUE_NOT_LITERAL));

    f = run("INSERT INTO nada VALUES (1);");
    EXPECT_TRUE(!f.semOk && f.has(K::TABLE_NOT_FOUND));

    f = run("INSERT INTO personas VALUES (99999999999999999999, 'Ana', 1.5, TRUE);");
    EXPECT_TRUE(!f.semOk && f.has(K::LITERAL_OUT_OF_RANGE));
}