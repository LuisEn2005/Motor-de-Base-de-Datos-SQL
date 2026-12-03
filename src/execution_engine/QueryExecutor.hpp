#pragma once

// ============================================================
// QueryExecutor.hpp
// Conecta el plan validado (SelectStmtNode del analizador
// semántico) con el motor de almacenamiento (RecordManager +
// BTree) para producir resultados reales.
// Soporta tanto Full Table Scan como Index Scan con B-Tree.
// ============================================================

#include "../semantic_analyzer/ast.h"
#include "../semantic_analyzer/catalog.h"
#include "../storage/RecordManager.hpp"
#include "../storage/Tuple.hpp"
#include "../index/BTree.hpp"
#include "../index/KeyExtractor.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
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
    std::string               error;         // vacío si todo OK
    bool                      ok = false;
    std::string               executionPlan; // "Index Scan (B-Tree)" o "Full Table Scan"
    std::size_t               pageAccesses = 0;
    double                    elapsedMs = 0.0;
};

// ----------------------------------------------------------------
// Convierte un Value de Tuple a string para mostrar
// ----------------------------------------------------------------
inline std::string valueToString(const storage::Value& v)
{
    return std::visit([](const auto& x) -> std::string {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, std::int64_t>)
            return std::to_string(x);
        else if constexpr (std::is_same_v<T, double>)
            return std::to_string(x);
        else if constexpr (std::is_same_v<T, bool>)
            return x ? "true" : "false";
        else
            return x;   // std::string
    }, v);
}

// ----------------------------------------------------------------
// Evalúa un predicado WHERE sobre una Tuple.
// Devuelve true si la tupla pasa el filtro.
// ----------------------------------------------------------------
class PredicateEvaluator : public sem::AstVisitor {
public:
    const storage::Tuple& tuple;
    const sem::CatalogManager& catalog;
    const std::string& tableName;

    // resultado de la evaluación del nodo actual
    bool   boolResult  = true;
    double numResult   = 0.0;
    bool   isNum       = false;
    std::string strResult;
    bool   isStr       = false;
    bool   boolValue   = false;   // valor de una columna o literal BOOLEAN
    bool   isBool      = false;

    PredicateEvaluator(const storage::Tuple& t,
                       const sem::CatalogManager& cat,
                       const std::string& tbl)
        : tuple(t), catalog(cat), tableName(tbl) {}

    // Obtiene el valor de una columna de la tupla por nombre
    // storage::Tuple = std::vector<Value>, indexado por orden de columna en el catálogo
    std::optional<storage::Value> columnValue(const std::string& colName) const {
        const sem::TableInfo* tbl = catalog.findTable(tableName);
        if (!tbl) return std::nullopt;
        auto it = tbl->columnIndex.find(colName);
        if (it == tbl->columnIndex.end()) return std::nullopt;
        std::size_t idx = it->second;
        if (idx >= tuple.size()) return std::nullopt;
        return tuple[idx];
    }

    void visit(sem::SelectStmtNode&) override {}
    void visit(sem::TableRefNode&)  override {}
    void visit(sem::StarNode&)      override {}

    void visit(sem::ColumnNode& n) override {
        auto val = columnValue(n.columnName);
        if (!val) { isNum = false; isStr = false; return; }
        std::visit([this](const auto& x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::int64_t>) {
                numResult = static_cast<double>(x); isNum = true; isStr = false;
            } else if constexpr (std::is_same_v<T, double>) {
                numResult = x; isNum = true; isStr = false;
            } else if constexpr (std::is_same_v<T, bool>) {
                boolValue = x; isBool = true; isNum = false; isStr = false;
            } else {
                strResult = x; isStr = true; isNum = false;
            }
        }, *val);
    }

    void visit(sem::LiteralNode& n) override {
        if (n.literalType == sem::DataType::INT) {
            numResult = std::stod(n.value); isNum = true; isStr = false;
        } else if (n.literalType == sem::DataType::FLOAT) {
            numResult = std::stod(n.value); isNum = true; isStr = false;
        } else if (n.literalType == sem::DataType::BOOLEAN) {
            boolValue = (n.value == "true"); isBool = true; isNum = false; isStr = false;
        } else {
            strResult = n.value; isStr = true; isNum = false;
        }
    }

    void visit(sem::BinaryExprNode& n) override {
        if (sem::isLogical(n.op)) {
            PredicateEvaluator left(tuple, catalog, tableName);
            n.left->accept(left);
            PredicateEvaluator right(tuple, catalog, tableName);
            n.right->accept(right);
            if (n.op == sem::BinaryOp::AND)
                boolResult = left.boolResult && right.boolResult;
            else
                boolResult = left.boolResult || right.boolResult;
            isNum = false; isStr = false;
            return;
        }
        // Operador relacional
        PredicateEvaluator left(tuple, catalog, tableName);
        n.left->accept(left);
        PredicateEvaluator right(tuple, catalog, tableName);
        n.right->accept(right);

        if (left.isNum && right.isNum) {
            double l = left.numResult, r = right.numResult;
            switch (n.op) {
                case sem::BinaryOp::EQ:  boolResult = l == r; break;
                case sem::BinaryOp::NEQ: boolResult = l != r; break;
                case sem::BinaryOp::LT:  boolResult = l <  r; break;
                case sem::BinaryOp::GT:  boolResult = l >  r; break;
                case sem::BinaryOp::LE:  boolResult = l <= r; break;
                case sem::BinaryOp::GE:  boolResult = l >= r; break;
                default: boolResult = false;
            }
        } else if (left.isStr && right.isStr) {
            const std::string& l = left.strResult;
            const std::string& r = right.strResult;
            switch (n.op) {
                case sem::BinaryOp::EQ:  boolResult = l == r; break;
                case sem::BinaryOp::NEQ: boolResult = l != r; break;
                case sem::BinaryOp::LT:  boolResult = l <  r; break;
                case sem::BinaryOp::GT:  boolResult = l >  r; break;
                case sem::BinaryOp::LE:  boolResult = l <= r; break;
                case sem::BinaryOp::GE:  boolResult = l >= r; break;
                default: boolResult = false;
            }
        } else if (left.isBool && right.isBool) {
            // El analizador semantico solo deja pasar = y <> entre BOOLEAN.
            switch (n.op) {
                case sem::BinaryOp::EQ:  boolResult = left.boolValue == right.boolValue; break;
                case sem::BinaryOp::NEQ: boolResult = left.boolValue != right.boolValue; break;
                default: boolResult = false;
            }
        } else {
            boolResult = false;
        }
        isNum = false; isStr = false; isBool = false;
    }
};

// ----------------------------------------------------------------
// Extractor de clave de índice desde el AST del WHERE
// ----------------------------------------------------------------
inline std::optional<std::int64_t> extractIndexKey(const sem::ExprNode* expr, const std::string& indexCol)
{
    if (!expr) return std::nullopt;

    if (expr->kind() == sem::NodeKind::BINARY_EXPR) {
        const auto* bin = static_cast<const sem::BinaryExprNode*>(expr);
        if (bin->op == sem::BinaryOp::EQ) {
            // Caso: columna = literal_entero
            if (bin->left->kind() == sem::NodeKind::COLUMN && bin->right->kind() == sem::NodeKind::LITERAL) {
                const auto* col = static_cast<const sem::ColumnNode*>(bin->left.get());
                const auto* lit = static_cast<const sem::LiteralNode*>(bin->right.get());
                if (col->columnName == indexCol && lit->literalType == sem::DataType::INT) {
                    try {
                        return std::stoll(lit->value);
                    } catch (...) {
                        return std::nullopt;
                    }
                }
            }
            // Caso: literal_entero = columna
            if (bin->left->kind() == sem::NodeKind::LITERAL && bin->right->kind() == sem::NodeKind::COLUMN) {
                const auto* lit = static_cast<const sem::LiteralNode*>(bin->left.get());
                const auto* col = static_cast<const sem::ColumnNode*>(bin->right.get());
                if (col->columnName == indexCol && lit->literalType == sem::DataType::INT) {
                    try {
                        return std::stoll(lit->value);
                    } catch (...) {
                        return std::nullopt;
                    }
                }
            }
        } else if (bin->op == sem::BinaryOp::AND) {
            // Con AND podemos buscar si alguna rama tiene la igualdad por clave
            auto leftKey = extractIndexKey(bin->left.get(), indexCol);
            if (leftKey) return leftKey;
            return extractIndexKey(bin->right.get(), indexCol);
        }
    }
    return std::nullopt;
}

// ----------------------------------------------------------------
// QueryExecutor
// ----------------------------------------------------------------
class QueryExecutor {
public:
    explicit QueryExecutor(const sem::CatalogManager& catalog,
                           storage::RecordManager&    records,
                           const index::BTree*        index = nullptr,
                           std::string                indexedColumn = "id")
        : catalog_(catalog)
        , records_(records)
        , index_(index)
        , indexedColumn_(std::move(indexedColumn))
    {}

    QueryResult execute(sem::SelectStmtNode& plan)
    {
        QueryResult result;
        const auto start = std::chrono::high_resolution_clock::now();

        if (!plan.fromTable) {
            result.error = "El plan no tiene clausula FROM";
            return result;
        }
        const std::string& tableName = plan.fromTable->tableName;
        const sem::TableInfo* tblInfo = catalog_.findTable(tableName);

        // 1. Construir encabezado a partir del select list (ya expandido por el semántico)
        for (const auto& item : plan.selectList) {
            if (item->kind() == sem::NodeKind::COLUMN) {
                auto* col = static_cast<sem::ColumnNode*>(item.get());
                result.columnNames.push_back(col->columnName);
            } else if (item->kind() == sem::NodeKind::STAR) {
                result.columnNames.push_back("*");
            }
        }

        // Función auxiliar para proyectar una tupla en ResultRow
        auto projectTuple = [&](const storage::Tuple& tuple) -> ResultRow {
            ResultRow row;
            for (const auto& item : plan.selectList) {
                if (item->kind() == sem::NodeKind::COLUMN) {
                    auto* colNode = static_cast<sem::ColumnNode*>(item.get());
                    std::string val = "NULL";
                    if (tblInfo) {
                        auto it = tblInfo->columnIndex.find(colNode->columnName);
                        if (it != tblInfo->columnIndex.end() && it->second < tuple.size()) {
                            val = valueToString(tuple[it->second]);
                        }
                    }
                    row.columns.push_back({colNode->columnName, val});
                }
            }
            return row;
        };

        // 2. Verificar si podemos usar INDEX SCAN con el B-Tree
        std::optional<std::int64_t> keyOpt;
        if (index_ != nullptr && plan.whereClause) {
            keyOpt = extractIndexKey(plan.whereClause.get(), indexedColumn_);
        }

        if (keyOpt.has_value()) {
            // === PLAN A: INDEX SCAN (B-Tree O(log n)) ===
            result.executionPlan = "Index Scan (B-Tree)";
            const auto searchResult = index_->search(*keyOpt);
            result.pageAccesses = searchResult.pageAccesses;

            if (searchResult.found) {
                // Acceso directo a la página por RowID en O(1)
                auto recordOpt = records_.get(searchResult.rowId);
                if (recordOpt.has_value()) {
                    // Contabilizar lectura de la página de datos
                    ++result.pageAccesses;

                    // Si hay condiciones adicionales en el WHERE (ej. id = 5 AND nombre = 'x')
                    bool matches = true;
                    if (plan.whereClause) {
                        PredicateEvaluator evaluator(recordOpt->tuple, catalog_, tableName);
                        plan.whereClause->accept(evaluator);
                        matches = evaluator.boolResult;
                    }

                    if (matches) {
                        result.rows.push_back(projectTuple(recordOpt->tuple));
                    }
                }
            }
        } else {
            // === PLAN B: FULL TABLE SCAN (O(n)) ===
            result.executionPlan = "Full Table Scan";
            result.pageAccesses = records_.pageCount();

            const auto records = records_.scan();
            for (const auto& record : records) {
                const storage::Tuple& tuple = record.tuple;

                if (plan.whereClause) {
                    PredicateEvaluator evaluator(tuple, catalog_, tableName);
                    plan.whereClause->accept(evaluator);
                    if (!evaluator.boolResult) continue;
                }

                result.rows.push_back(projectTuple(tuple));
            }
        }

        const auto finish = std::chrono::high_resolution_clock::now();
        result.elapsedMs = std::chrono::duration<double, std::milli>(finish - start).count();
        result.ok = true;
        return result;
    }

private:
    const sem::CatalogManager& catalog_;
    storage::RecordManager&    records_;
    const index::BTree*        index_{nullptr};
    std::string                indexedColumn_{"id"};
};

} // namespace db::sql
