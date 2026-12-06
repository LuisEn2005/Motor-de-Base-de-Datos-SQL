#pragma once

#include "BTree.hpp"
#include "../semantic_analyzer/catalog.h"
#include "../storage/Record.hpp"
#include "../storage/TableScanner.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <variant>

namespace db::index {

struct TableIndex {
    std::string columnName;
    std::size_t columnOrdinal{0};
    BTree tree;

    TableIndex(std::string col, std::size_t ordinal, std::size_t degree)
        : columnName(std::move(col)), columnOrdinal(ordinal), tree(degree) {}
};

using TableIndexMap = std::unordered_map<std::string, TableIndex>;

// Construye un indice B-Tree en memoria por cada tabla del catalogo que tenga
// clave primaria INT y cuyo archivo .dat exista en disco. Guarda el RowID real
// de cada fila para permitir lecturas puntuales thread-safe via TableScanner::readRecord.
inline TableIndexMap buildTableIndexes(const sem::CatalogManager& catalog,
                                       std::size_t degree = 64) {
    TableIndexMap indexes;
    for (const auto& tableName : catalog.tableNames()) {
        const sem::TableInfo* table = catalog.findTable(tableName);
        if (!table || table->storage.empty()) {
            continue;
        }

        const sem::ColumnInfo* pk = nullptr;
        for (const auto& col : table->columns) {
            if (col.primaryKey && col.type == sem::DataType::INT) {
                pk = &col;
                break;
            }
        }
        if (!pk || pk->ordinal < 0) {
            continue;
        }

        std::error_code ec;
        if (!std::filesystem::exists(table->storage, ec) || ec) {
            continue;
        }

        try {
            storage::TableScanner scanner(table->storage);
            TableIndex idx(pk->name, static_cast<std::size_t>(pk->ordinal), degree);
            storage::Record rec;
            bool ok = true;
            while (scanner.next(rec)) {
                if (idx.columnOrdinal >= rec.tuple.size() ||
                    !std::holds_alternative<std::int64_t>(rec.tuple[idx.columnOrdinal])) {
                    ok = false;
                    break;
                }
                const auto key = std::get<std::int64_t>(rec.tuple[idx.columnOrdinal]);
                if (!idx.tree.insert(key, rec.id)) {
                    // Claves duplicadas: dejamos la tabla sin indice para que SeqScan
                    // conserve todas las filas coincidentes.
                    ok = false;
                    break;
                }
            }
            if (ok && idx.tree.validate()) {
                indexes.emplace(table->name, std::move(idx));
            }
        } catch (const std::exception&) {
            // Si el archivo esta corrupto o no es legible, se omite el indice y
            // la consulta fallara ordenadamente al ejecutar TableScanner.
        }
    }
    return indexes;
}

} // namespace db::index
