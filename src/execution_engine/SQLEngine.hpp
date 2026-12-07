#pragma once

// ============================================================
// SQLEngine.hpp
// Fachada del SQL Server: recibe una cadena SQL, la pasa por
// Lexer → Parser LL(1) → AST Builder → Analizador Semántico
// → Executor (lee las tablas desde disco), y devuelve el resultado
// o los errores.
// ============================================================

#include "../lexer/lexer.h"
#include "../parser_ll1/grammar.h"
#include "../parser_ll1/parse_table.h"
#include "../parser_ll1/parser.h"
#include "../semantic_analyzer/ast_builder.h"
#include "../semantic_analyzer/ast_printer.h"
#include "../semantic_analyzer/catalog.h"
#include "../semantic_analyzer/semantic_analyzer.h"
#include "QueryExecutor.hpp"

#include <exception>
#include <sstream>
#include <string>
#include <vector>

namespace db::sql {

struct SQLResponse {
    bool        ok = false;
    std::string stage;      // etapa donde se detectó el error
    std::string errorMsg;
    QueryResult result;     // válido si ok == true
};

class SQLEngine {
public:
    // catalog: catalogo de tablas/columnas; cada TableInfo::storage apunta al
    // archivo .dat de la tabla. El motor lo recibe por valor y desde entonces es
    // de SOLO LECTURA (no hay acceso mutable), por eso se puede compartir entre hilos.
    // Cada consulta abre su propio TableScanner; no se comparte ningun cursor.
    explicit SQLEngine(sem::CatalogManager catalog)
        : catalog_(std::move(catalog))
        , parseTable_(ll1::defaultParseTable())
    {}

    // Ejecuta una consulta SQL y devuelve la respuesta.
    // Es const y no comparte estado mutable: varios hilos pueden llamarla a la vez
    // (el catalogo y la tabla de parseo son de solo lectura; todo lo demas es local).
    // Nunca lanza: cualquier excepcion se convierte en SQLResponse con la etapa y el mensaje.
    SQLResponse query(const std::string& sql) const
    {
        SQLResponse resp;
        const char* stage = "Lexico";
        try {
            return run(sql, stage);
        } catch (const std::exception& e) {
            resp.ok = false;
            resp.stage = stage;
            resp.errorMsg = e.what();
        } catch (...) {
            resp.ok = false;
            resp.stage = stage;
            resp.errorMsg = "Error interno desconocido";
        }
        return resp;
    }

    // Acceso de solo lectura al catalogo.
    const sem::CatalogManager& catalog() const noexcept { return catalog_; }

private:
    SQLResponse run(const std::string& sql, const char*& stage) const
    {
        SQLResponse resp;

        // ── 1. LÉXICO ──────────────────────────────────────────
        stage = "Lexico";
        Lexer lexer(sql);
        std::vector<Token> tokens = lexer.tokenizeAll();

        if (lexer.hasErrors()) {
            resp.stage    = "Lexico";
            resp.errorMsg = formatDiagnostics(lexer.diagnostics());
            return resp;
        }

        // ── 2. SINTÁCTICO (LL(1)) ──────────────────────────────
        stage = "Sintactico";
        ll1::ParseResult parseResult = ll1::parseTokens(tokens, parseTable_);

        if (!parseResult.accepted) {
            resp.stage = "Sintactico";
            if (parseResult.error) {
                resp.errorMsg = parseResult.error->message;
            } else {
                resp.errorMsg = "Error sintactico desconocido";
            }
            return resp;
        }

        // ── 3. CONSTRUCCIÓN DEL AST ────────────────────────────
        stage = "AST";
        sem::BuildResult buildResult = sem::buildAst(tokens, parseResult.productions);

        if (!buildResult.ok || !buildResult.ast) {
            resp.stage    = "AST";
            resp.errorMsg = buildResult.error;
            return resp;
        }

        // ── 4. ANÁLISIS SEMÁNTICO ──────────────────────────────
        stage = "Semantico";
        sem::SemanticAnalyzer semAnalyzer(catalog_);
        semAnalyzer.analyze(*buildResult.ast);

        if (semAnalyzer.hasErrors()) {
            resp.stage    = "Semantico";
            resp.errorMsg = formatSemDiagnostics(semAnalyzer.diagnostics());
            return resp;
        }

        // ── 5. EJECUCIÓN ───────────────────────────────────────
        stage = "Ejecucion";
        const QueryExecutor executor(catalog_);
        resp.result = executor.execute(*buildResult.ast);

        if (!resp.result.ok) {
            resp.stage    = "Ejecucion";
            resp.errorMsg = resp.result.error;
            return resp;
        }

        resp.ok = true;
        return resp;
    }

    sem::CatalogManager      catalog_;
    const ll1::ParseTable&   parseTable_;

    static std::string formatDiagnostics(const std::vector<Diagnostic>& diags)
    {
        std::ostringstream out;
        for (const auto& d : diags)
            out << severityToString(d.severity) << " [" << d.line << ":" << d.column << "] "
                << d.message << "\n";
        return out.str();
    }

    static std::string formatSemDiagnostics(const std::vector<sem::SemanticDiagnostic>& diags)
    {
        std::ostringstream out;
        for (const auto& d : diags)
            out << sem::format(d) << "\n";
        return out.str();
    }
};

} // namespace db::sql
