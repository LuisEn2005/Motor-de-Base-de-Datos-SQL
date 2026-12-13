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
#include <algorithm>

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

struct IndexRange {
    std::optional<std::int64_t> low;
    std::optional<std::int64_t> high;
    bool lowInclusive  = true;
    bool highInclusive = true;

    bool bounded() const { return low.has_value() || high.has_value(); }
    bool isPoint() const {
        return low && high && *low == *high && lowInclusive && highInclusive;
    }
    void tightenLow(std::int64_t v, bool inclusive) {
        if (!low || v > *low || (v == *low && !inclusive)) { low = v; lowInclusive = inclusive; }
    }
    void tightenHigh(std::int64_t v, bool inclusive) {
        if (!high || v < *high || (v == *high && !inclusive)) { high = v; highInclusive = inclusive; }
    }
};

inline sem::BinaryOp flipComparison(sem::BinaryOp op)
{
    switch (op) {
        case sem::BinaryOp::LT: return sem::BinaryOp::GT;
        case sem::BinaryOp::GT: return sem::BinaryOp::LT;
        case sem::BinaryOp::LE: return sem::BinaryOp::GE;
        case sem::BinaryOp::GE: return sem::BinaryOp::LE;
        default:                return op;
    }
}

inline void collectIndexBounds(const sem::ExprNode* expr, const std::string& indexCol,
                               IndexRange& range)
{
    if (!expr || expr->kind() != sem::NodeKind::BINARY_EXPR) return;
    const auto* bin = static_cast<const sem::BinaryExprNode*>(expr);

    if (bin->op == sem::BinaryOp::AND) {
        collectIndexBounds(bin->left.get(), indexCol, range);
        collectIndexBounds(bin->right.get(), indexCol, range);
        return;
    }
    if (bin->op == sem::BinaryOp::OR || bin->op == sem::BinaryOp::NEQ) return;

    const sem::ExprNode* a = bin->left.get();
    const sem::ExprNode* b = bin->right.get();
    sem::BinaryOp op = bin->op;
    if (a->kind() == sem::NodeKind::LITERAL) { std::swap(a, b); op = flipComparison(op); }
    if (a->kind() != sem::NodeKind::COLUMN || b->kind() != sem::NodeKind::LITERAL) return;

    const auto* col = static_cast<const sem::ColumnNode*>(a);
    const auto* lit = static_cast<const sem::LiteralNode*>(b);
    if (col->columnName != indexCol || lit->literalType != sem::DataType::INT) return;

    const std::int64_t v = lit->intValue;
    switch (op) {
        case sem::BinaryOp::EQ: range.tightenLow(v, true);  range.tightenHigh(v, true);  break;
        case sem::BinaryOp::GT: range.tightenLow(v, false); break;
        case sem::BinaryOp::GE: range.tightenLow(v, true);  break;
        case sem::BinaryOp::LT: range.tightenHigh(v, false); break;
        case sem::BinaryOp::LE: range.tightenHigh(v, true);  break;
        default: break;
    }
}

inline IndexRange extractIndexRange(const sem::ExprNode* expr, const std::string& indexCol)
{
    IndexRange range;
    collectIndexBounds(expr, indexCol, range);
    return range;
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

            IndexRange range;
            const index::TableIndex* tableIndex = nullptr;
            if (runtime && registry_->useIndexes() && runtime->index && where &&
                runtime->indexIsFresh()) {
                tableIndex = &*runtime->index;
                range = extractIndexRange(where, tableIndex->columnName);
            }

            if (tableIndex != nullptr && range.isPoint()) {
                result.executionPlan = "Index Scan (B+Tree, disco)";
                const auto found = tableIndex->tree.search(*range.low);
                result.pageAccesses = found.pageAccesses;
                if (found.found) {
                    if (auto rec = storage::TableScanner::readRecord(table->storage, found.rowId)) {
                        ++result.pageAccesses;
                        consider(rec->tuple);
                    }
                }
            } else if (tableIndex != nullptr && range.bounded()) {
                // B+Tree: un descenso hasta la hoja inicial y recorrido por la cadena de hojas.
                result.executionPlan = "Index Range Scan (B+Tree, disco)";
                std::vector<storage::RowID> ids;
                const auto stats = tableIndex->tree.scanRange(
                    range.low, range.lowInclusive, range.high, range.highInclusive,
                    [&](index::Key, storage::RowID id) { ids.push_back(id); });
                // Orden de almacenamiento = mismo orden de filas que un Full Table Scan.
                std::sort(ids.begin(), ids.end());
                std::size_t dataPages = 0;
                for (const auto& rec :
                     storage::TableScanner::readRecords(table->storage, ids, dataPages)) {
                    consider(rec.tuple);
                }
                result.pageAccesses = stats.pageAccesses + dataPages;
            } else {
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
