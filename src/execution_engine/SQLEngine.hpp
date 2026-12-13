#pragma once

// ============================================================
// SQLEngine.hpp
// Fachada del SQL Server: recibe una cadena SQL, la pasa por
// Lexer → Parser LL(1) → AST Builder → Analizador Semántico
// → Executor, y devuelve el resultado o los errores.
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

#include "../storage/RecordManager.hpp"
#include "InsertExecutor.hpp"
#include "TableRegistry.hpp"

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
    // catalog: catálogo de tablas/columnas (puede cargarse desde archivo).
    // records: instancia del RecordManager del motor de almacenamiento.
    // index: índice B-Tree opcional para búsquedas O(log n).
    // Modo DISCO (principal): cada tabla se lee de TableInfo::storage y, si tiene
    // clave primaria INT en disco, construye su indice B-Tree al iniciar.
    explicit SQLEngine(sem::CatalogManager catalog,
                       bool enableDiskIndexes = true,
                       std::size_t indexDegree = 64)
        : catalog_(std::move(catalog))
        , registry_(catalog_, enableDiskIndexes, indexDegree)
        , parseTable_(ll1::defaultParseTable())
    {}

    // Modo LEGACY (demo en memoria con B-Tree).
    SQLEngine(sem::CatalogManager catalog,
              storage::RecordManager& records,
              const index::BTree* index = nullptr,
              std::string indexedColumn = "id")
        : catalog_(std::move(catalog))
        , records_(&records)
        , index_(index)
        , indexedColumn_(std::move(indexedColumn))
        , parseTable_(ll1::defaultParseTable())
    {}

    void setIndex(const index::BTree* index, std::string indexedColumn = "id")
    {
        index_ = index;
        indexedColumn_ = std::move(indexedColumn);
    }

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

    // Acceso de solo lectura al catalogo (para agregar tablas en runtime)
    sem::CatalogManager     catalog_;
    TableRegistry           registry_;
    storage::RecordManager* records_{nullptr};

    std::size_t indexCount() const { return registry_.indexCount(); }
    bool hasIndex(const std::string& table) const { return registry_.hasIndex(table); }
    bool indexLoadedFromDisk(const std::string& table) const { return registry_.indexLoadedFromDisk(table); }
    std::size_t loadedIndexCount() const { return registry_.loadedIndexCount(); }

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
        sem::StatementBuildResult built = sem::buildStatement(tokens, parseResult.productions);
        if (!built.ok || (!built.select && !built.insert)) {
            resp.stage    = "AST";
            resp.errorMsg = built.error;
            return resp;
        }

        // ── 4. ANÁLISIS SEMÁNTICO ──────────────────────────────
        stage = "Semantico";
        sem::SemanticAnalyzer semAnalyzer(catalog_);
        if (built.insert) semAnalyzer.analyze(*built.insert);
        else              semAnalyzer.analyze(*built.select);

        if (semAnalyzer.hasErrors()) {
            resp.stage    = "Semantico";
            resp.errorMsg = formatSemDiagnostics(semAnalyzer.diagnostics());
            return resp;
        }

        // ── 5. EJECUCIÓN ───────────────────────────────────────
        stage = "Ejecucion";
        if (built.insert) {
            if (records_) {
                resp.stage    = "Ejecucion";
                resp.errorMsg = "INSERT no esta soportado en el modo demo en memoria";
                return resp;
            }
            const InsertExecutor executor(catalog_, registry_);
            resp.result = executor.execute(*built.insert);
        } else {
            const QueryExecutor executor = records_
                ? QueryExecutor(catalog_, *records_, index_, indexedColumn_)
                : QueryExecutor(catalog_, &registry_);
            resp.result = executor.execute(*built.select);
        }

        if (!resp.result.ok) {
            resp.stage    = "Ejecucion";
            resp.errorMsg = resp.result.error;
            return resp;
        }

        resp.ok = true;
        return resp;
    }

    index::TableIndexMap     diskIndexes_;
    const index::BTree*      index_{nullptr};
    std::string              indexedColumn_{"id"};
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
