#pragma once

// Ejecuta INSERT sobre una tabla en disco. Todo el camino (comprobar PK, escribir fila,
// actualizar indice) ocurre bajo el unique_lock de la tabla: es atomico para los demas hilos.
//
// Orden: 1) disco  2) indice. Si el indice falla, se deshace la fila (erase).

#include "QueryExecutor.hpp"
#include "TableRegistry.hpp"

#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>

namespace db::sql {

class InsertExecutor {
public:
    InsertExecutor(const sem::CatalogManager& catalog, const TableRegistry& registry)
        : catalog_(catalog), registry_(registry) {}

    QueryResult execute(const sem::InsertStmtNode& stmt) const
    {
        QueryResult result;
        const auto start = std::chrono::steady_clock::now();

        const sem::TableInfo* table =
            stmt.table ? catalog_.findTable(stmt.table->tableName) : nullptr;
        if (!table) { result.error = "La tabla no existe en el catalogo"; return result; }

        TableRuntime* rt = registry_.find(table->name);
        if (!rt) { result.error = "La tabla no tiene estado de ejecucion registrado"; return result; }

        // 1) Tupla construida ANTES del lock (trabajo puro, sin tocar estado compartido).
        if (stmt.values.size() != table->columns.size()) {
            result.error = "Cantidad de valores distinta de la cantidad de columnas";
            return result;
        }
        storage::Tuple tuple;
        tuple.reserve(table->columns.size());
        for (std::size_t i = 0; i < table->columns.size(); ++i) {
            if (stmt.values[i]->kind() != sem::NodeKind::LITERAL) {
                result.error = "INSERT solo admite literales";
                return result;
            }
            tuple.push_back(toValue(static_cast<const sem::LiteralNode&>(*stmt.values[i]),
                                    table->columns[i].type));
        }

        // 2) Seccion critica: un solo escritor, sin lectores.
        std::unique_lock<std::shared_mutex> lock(rt->mutex);

        if (!rt->dataUnchanged()) {
            rt->index.reset();
            rt->writer.reset();
            rt->indexRebuildTried = false;
        }
        ensureWriter(*table, *rt);

        // Indice a demanda: tabla que no tenia archivo (o no lo habia podido construir).
        if (registry_.useIndexes() && !rt->index && !rt->indexRebuildTried) {
            rt->indexRebuildTried = true;
            if (auto idx = index::buildTableIndex(*table, registry_.degree())) {
                rt->index.emplace(std::move(*idx));
            }
        }

        // 3) Clave primaria duplicada (comprobacion + insercion son atomicas bajo este lock).
        const sem::ColumnInfo* pk = nullptr;
        for (const auto& c : table->columns) if (c.primaryKey) { pk = &c; break; }

        std::optional<std::int64_t> intKey;
        if (rt->index) {
            intKey = std::get<std::int64_t>(tuple[rt->index->columnOrdinal]);
            if (rt->index->tree.contains(*intKey)) {
                return duplicate(result, rt->index->columnName, valueToString(tuple[rt->index->columnOrdinal]));
            }
        } else if (pk) {
            // Sin indice (PK no INT, claves duplicadas previas o indices desactivados): O(n).
            const auto ord = static_cast<std::size_t>(pk->ordinal);
            if (pkExistsByScan(*table, ord, tuple[ord])) {
                return duplicate(result, pk->name, valueToString(tuple[ord]));
            }
        }

        // 4) Disco primero.
        const storage::RowID id = rt->writer->insert(std::move(tuple));

        // 5) Indice despues; si falla, se deshace la fila.
        if (rt->index) {
            try {
                if (!rt->index->tree.insert(*intKey, id)) {
                    rt->writer->erase(id);
                    result.error = "Inconsistencia: el indice rechazo una clave ya validada";
                    return result;
                }
            } catch (...) {
                rt->writer->erase(id);
                throw;
            }
        }
        
        rt->knownFp = index::fingerprintOf(table->storage);   // nuestra propia escritura no es "externa"
        result.ok = true;
        result.affectedRows = 1;
        result.executionPlan = "Insert (disco)";
        result.message = "1 fila insertada en '" + table->name + "' (RowID: pagina " +
                         std::to_string(storage::pageID(id)) + ", slot " +
                         std::to_string(storage::slotID(id)) + ")";
        result.elapsedMs = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - start).count();
        return result;
    }

private:
    static storage::Value toValue(const sem::LiteralNode& lit, sem::DataType column)
    {
        switch (column) {
            case sem::DataType::INT:     return std::int64_t{lit.intValue};
            case sem::DataType::FLOAT:   return lit.literalType == sem::DataType::INT
                                                    ? static_cast<double>(lit.intValue)
                                                    : lit.floatValue;
            case sem::DataType::VARCHAR: return std::string(lit.value);
            case sem::DataType::BOOLEAN: return lit.boolValue;
            default: break;
        }
        throw std::runtime_error("Tipo de columna no soportado en INSERT");
    }

    static void ensureWriter(const sem::TableInfo& table, TableRuntime& rt)
    {
        if (rt.writer) return;
        const std::filesystem::path path(table.storage);
        std::error_code ec;
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
                rt.writer = std::make_unique<storage::RecordManager>(table.storage,
                                                             storage::Durability::Fsync);  // crea el .dat si falta
    }

    static bool pkExistsByScan(const sem::TableInfo& table, std::size_t ordinal,
                               const storage::Value& key)
    {
        storage::TableScanner scanner(table.storage);
        storage::Record rec;
        while (scanner.next(rec)) {
            if (ordinal < rec.tuple.size() && rec.tuple[ordinal] == key) return true;
        }
        return false;
    }

    static QueryResult duplicate(QueryResult& r, const std::string& column, const std::string& v)
    {
        r.error = "Clave primaria duplicada: " + column + " = " + v;
        return r;
    }

    const sem::CatalogManager& catalog_;
    const TableRegistry&       registry_;
};

} // namespace db::sql