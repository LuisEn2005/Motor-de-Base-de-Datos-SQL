#pragma once

// ============================================================
// QueryExecutor.hpp
// Ejecuta el plan validado (SelectStmtNode decorado por el
// analizador semantico). Dos modos:
//
//  * DISCO (principal): lee la tabla del catalogo con TableScanner
//    (un lector privado por consulta, sin locks). Es lo que usara
//    el servidor concurrente.
//  * LEGACY (demo): RecordManager en memoria + indice B-Tree opcional.
//
// El WHERE se evalua con ExpressionEvaluator (sin estado).
// ============================================================

#include "ExpressionEvaluator.hpp"
#include "../semantic_analyzer/ast.h"
#include "../semantic_analyzer/catalog.h"
#include "../storage/RecordManager.hpp"
#include "../storage/TableScanner.hpp"
#include "../storage/Tuple.hpp"
#include "../index/BTree.hpp"
#include "../index/KeyExtractor.hpp"
#include "TableRegistry.hpp"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <shared_mutex>

namespace db::sql {

// Una fila de resultado: pares (nombre_columna, valor_string)
struct ResultRow {
    std::vector<std::pair<std::string, std::string>> columns;
};

struct QueryResult {
    std::vector<std::string>  columnNames;   // encabezado
    std::vector<ResultRow>    rows;
    std::string               error;         // vacio si todo OK
    bool                      ok = false;
    std::string               executionPlan; // "Index Scan (B-Tree)" o "Full Table Scan"
    std::size_t               pageAccesses = 0;
    double                    elapsedMs = 0.0;
    std::size_t               affectedRows = 0;   // INSERT: filas afectadas
    std::string               message;            // INSERT: texto para el cliente
};

// Convierte un Value a texto para mostrar. FLOAT usa la representacion
// mas corta que recupera el mismo double (1.5 -> "1.5", 100.0 -> "100.0").
inline std::string valueToString(const storage::Value& v)
{
    return std::visit([](const auto& x) -> std::string {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, std::int64_t>) {
            return std::to_string(x);
        } else if constexpr (std::is_same_v<T, double>) {
            char buf[64];
            const auto res = std::to_chars(buf, buf + sizeof(buf), x);
            std::string s(buf, res.ptr);
            if (s.find_first_of(".en") == std::string::npos) s += ".0"; // entero, no inf/nan/exp
            return s;
        } else if constexpr (std::is_same_v<T, bool>) {
            return x ? "true" : "false";
        } else {
            return x;   // std::string
        }
    }, v);
}

// Busca "columna_indexada = literal_entero" en el WHERE (descendiendo por AND).
inline std::optional<std::int64_t> extractIndexKey(const sem::ExprNode* expr, const std::string& indexCol)
{
    if (!expr || expr->kind() != sem::NodeKind::BINARY_EXPR) return std::nullopt;
    const auto* bin = static_cast<const sem::BinaryExprNode*>(expr);

    if (bin->op == sem::BinaryOp::AND) {
        if (auto k = extractIndexKey(bin->left.get(), indexCol)) return k;
        return extractIndexKey(bin->right.get(), indexCol);
    }
    if (bin->op != sem::BinaryOp::EQ) return std::nullopt;

    const sem::ExprNode* a = bin->left.get();
    const sem::ExprNode* b = bin->right.get();
    if (a->kind() == sem::NodeKind::LITERAL) std::swap(a, b);   // literal = columna
    if (a->kind() == sem::NodeKind::COLUMN && b->kind() == sem::NodeKind::LITERAL) {
        const auto* col = static_cast<const sem::ColumnNode*>(a);
        const auto* lit = static_cast<const sem::LiteralNode*>(b);
        if (col->columnName == indexCol && lit->literalType == sem::DataType::INT) return lit->intValue;
    }
    return std::nullopt;
}

class QueryExecutor {
public:
    // Modo DISCO: las tablas se leen de TableInfo::storage (con indice B-Tree opcional).
    explicit QueryExecutor(const sem::CatalogManager& catalog,
                           const TableRegistry* registry = nullptr)
        : catalog_(catalog), registry_(registry) {}

    // Modo LEGACY: tabla unica en memoria + indice opcional.
    QueryExecutor(const sem::CatalogManager& catalog,
                  const storage::RecordManager& records,
                  const index::BTree* index = nullptr,
                  std::string indexedColumn = "id")
        : catalog_(catalog), records_(&records), index_(index)
        , indexedColumn_(std::move(indexedColumn)) {}

    // No modifica el AST; puede lanzar std::exception (SQLEngine la captura).
    QueryResult execute(const sem::SelectStmtNode& plan) const
    {
        QueryResult result;
        const auto start = std::chrono::steady_clock::now();

        if (!plan.fromTable) {
            result.error = "El plan no tiene clausula FROM";
            return result;
        }
        const sem::TableInfo* table = catalog_.findTable(plan.fromTable->tableName);
        if (!table) {
            result.error = "La tabla no existe en el catalogo: " + plan.fromTable->tableName;
            return result;
        }

        // Proyeccion: nodos COLUMN ya expandidos (SELECT * incluido) por el semantico.
        std::vector<const sem::ColumnNode*> projection;
        for (const auto& item : plan.selectList) {
            if (item->kind() != sem::NodeKind::COLUMN) {
                result.error = "El plan contiene un elemento de proyeccion sin resolver";
                return result;
            }
            const auto* col = static_cast<const sem::ColumnNode*>(item.get());
            result.columnNames.push_back(col->columnName);
            projection.push_back(col);
        }

        const sem::ExprNode* where = plan.whereClause.get();
        auto consider = [&](const storage::Tuple& tuple) {
            if (where && !evaluatePredicate(*where, tuple)) return;
            ResultRow row;
            row.columns.reserve(projection.size());
            for (const auto* col : projection) {
                if (col->ordinal < 0 || static_cast<std::size_t>(col->ordinal) >= tuple.size()) {
                    throw std::runtime_error("La columna '" + col->columnName + "' no existe en la tupla leida");
                }
                row.columns.emplace_back(col->columnName, valueToString(tuple[static_cast<std::size_t>(col->ordinal)]));
            }
            result.rows.push_back(std::move(row));
        };

        if (records_ == nullptr) {
            // A4: lectores concurrentes; un INSERT sobre esta tabla espera a que terminemos.
            TableRuntime* runtime = registry_ ? registry_->find(table->name) : nullptr;
            std::shared_lock<std::shared_mutex> readLock;
            if (runtime) readLock = std::shared_lock<std::shared_mutex>(runtime->mutex);

            std::optional<std::int64_t> key;
            const index::TableIndex* tableIndex = nullptr;
            if (runtime && registry_->useIndexes() && runtime->index && where) {
                tableIndex = &*runtime->index;
                key = extractIndexKey(where, tableIndex->columnName);
            }

            if (key && tableIndex != nullptr) {
                result.executionPlan = "Index Scan (B-Tree, disco)";
                const auto found = tableIndex->tree.search(*key);
                result.pageAccesses = found.pageAccesses;
                if (found.found) {
                    if (auto rec = storage::TableScanner::readRecord(table->storage, found.rowId)) {
                        ++result.pageAccesses;
                        consider(rec->tuple);
                    }
                }
            } else {
                // === DISCO: Full Table Scan con un lector propio de esta consulta ===
                storage::TableScanner scanner(table->storage);
                storage::Record record;
                while (scanner.next(record)) consider(record.tuple);
                result.executionPlan = "Full Table Scan (disco)";
                result.pageAccesses = scanner.pageAccesses();
            }
        } else {
            std::optional<std::int64_t> key;
            if (index_ != nullptr && where) key = extractIndexKey(where, indexedColumn_);

            if (key) {
                result.executionPlan = "Index Scan (B-Tree)";
                const auto found = index_->search(*key);
                result.pageAccesses = found.pageAccesses;
                if (found.found) {
                    if (auto rec = records_->get(found.rowId)) {
                        ++result.pageAccesses;
                        consider(rec->tuple);   // el WHERE completo se re-evalua (ej. id = 5 AND x > 2)
                    }
                }
            } else {
                result.executionPlan = "Full Table Scan";
                result.pageAccesses = records_->pageCount();
                for (const auto& record : records_->scan()) consider(record.tuple);
            }
        }

        result.elapsedMs = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - start).count();
        result.ok = true;
        return result;
    }

private:
    const sem::CatalogManager&     catalog_;
    const TableRegistry*           registry_{nullptr};
    const storage::RecordManager*  records_{nullptr};
    const index::BTree*            index_{nullptr};
    std::string                    indexedColumn_{"id"};
};

} // namespace db::sql
