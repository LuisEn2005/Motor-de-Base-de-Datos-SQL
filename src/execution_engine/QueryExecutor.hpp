#pragma once

// ============================================================
// QueryExecutor.hpp
// Ejecuta el plan validado (SelectStmtNode decorado por el
// analizador semantico) leyendo la tabla del catalogo desde DISCO:
//
//   * Full Table Scan: un TableScanner propio de cada consulta
//     (una pagina en memoria a la vez, sin cursor compartido, sin locks).
//   * (E6 agregara aqui el Index Scan por clave primaria.)
//
// El WHERE se evalua con ExpressionEvaluator (sin estado). Las posiciones
// de las columnas proyectadas se resuelven UNA vez por consulta, antes de
// leer la primera fila. Cada fila leida se valida contra el esquema: una
// fila corrupta lanza std::runtime_error (SQLEngine la convierte en error
// de etapa Ejecucion) en vez de producir vacios silenciosos.
// ============================================================

#include "ExpressionEvaluator.hpp"
#include "../semantic_analyzer/ast.h"
#include "../semantic_analyzer/catalog.h"
#include "../storage/TableScanner.hpp"
#include "../storage/Tuple.hpp"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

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
    std::string               executionPlan; // "Full Table Scan (disco)"
    std::size_t               pageAccesses = 0;
    double                    elapsedMs = 0.0;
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
    // Las tablas se leen de TableInfo::storage.
    // El catalogo es de solo lectura y debe vivir mas que el ejecutor.
    explicit QueryExecutor(const sem::CatalogManager& catalog)
        : catalog_(catalog) {}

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
        // Las posiciones se resuelven y validan UNA vez aqui, no por cada fila.
        std::vector<std::size_t> projection;
        projection.reserve(plan.selectList.size());
        for (const auto& item : plan.selectList) {
            if (item->kind() != sem::NodeKind::COLUMN) {
                result.error = "El plan contiene un elemento de proyeccion sin resolver";
                return result;
            }
            const auto* col = static_cast<const sem::ColumnNode*>(item.get());
            if (col->ordinal < 0 || static_cast<std::size_t>(col->ordinal) >= table->columns.size()) {
                result.error = "La columna '" + col->columnName + "' no tiene posicion valida en la tabla " + table->name;
                return result;
            }
            result.columnNames.push_back(col->columnName);
            projection.push_back(static_cast<std::size_t>(col->ordinal));
        }

        const sem::ExprNode* where = plan.whereClause.get();
        auto consider = [&](const storage::Tuple& tuple) {
            if (where) {
                if (!evaluatePredicate(*where, tuple, *table)) return;   // tambien valida la fila
            } else {
                validateTuple(tuple, *table);
            }
            ResultRow row;
            row.columns.reserve(projection.size());
            for (std::size_t k = 0; k < projection.size(); ++k) {
                row.columns.emplace_back(result.columnNames[k], valueToString(tuple[projection[k]]));
            }
            result.rows.push_back(std::move(row));
        };

        // Full Table Scan con un lector propio de esta consulta.
        storage::TableScanner scanner(table->storage);
        storage::Record record;
        while (scanner.next(record)) consider(record.tuple);
        result.executionPlan = "Full Table Scan (disco)";
        result.pageAccesses = scanner.pageAccesses();

        result.elapsedMs = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - start).count();
        result.ok = true;
        return result;
    }

private:
    const sem::CatalogManager&     catalog_;
};

} // namespace db::sql
