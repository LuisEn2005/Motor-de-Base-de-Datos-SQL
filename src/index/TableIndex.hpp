#pragma once

#include "DiskBPlusTree.hpp"
#include "../semantic_analyzer/catalog.h"
#include "../storage/Record.hpp"
#include "../storage/TableScanner.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>

namespace db::index {

// data/tables/estudiantes.dat -> data/tables/estudiantes.idx
inline std::string indexPathFor(const std::string& dataPath) {
    std::filesystem::path p(dataPath);
    p.replace_extension(".idx");
    return p.string();
}

struct TableIndex {
    std::string columnName;
    std::size_t columnOrdinal{0};
    DiskBPlusTree tree;
    bool loadedFromDisk{false};   // true: se cargo el .idx guardado; false: se reconstruyo

    TableIndex(std::string col, std::size_t ordinal, const std::string& indexPath,
               std::size_t degree)
        : columnName(std::move(col)), columnOrdinal(ordinal), tree(indexPath, degree) {}
};

using TableIndexMap = std::unordered_map<std::string, TableIndex>;

// Devuelve el indice de UNA tabla con PK INT: lo carga de su .idx si es de confianza
// (limpio + misma huella del .dat + valido); si no, lo reconstruye escaneando el .dat y lo guarda.
// nullopt si: no hay PK INT, falta el .dat, hay claves duplicadas, el .idx esta en uso por otro
// proceso o algo es ilegible (la consulta seguira funcionando con Full Table Scan).
inline std::optional<TableIndex> buildTableIndex(const sem::TableInfo& table,
                                                 std::size_t degree = 64) {
    if (table.storage.empty()) return std::nullopt;

    const sem::ColumnInfo* pk = nullptr;
    for (const auto& col : table.columns) {
        if (col.primaryKey && col.type == sem::DataType::INT) { pk = &col; break; }
    }
    if (!pk || pk->ordinal < 0) return std::nullopt;

    std::error_code ec;
    if (!std::filesystem::exists(table.storage, ec) || ec) return std::nullopt;

    try {
        const std::size_t t = std::min(degree, DiskBPlusTree::kMaxDegree);
        TableIndex idx(pk->name, static_cast<std::size_t>(pk->ordinal),
                       indexPathFor(table.storage), t);

        const auto before = fingerprintOf(table.storage);
        if (before && idx.tree.tryLoad(*before)) {
            idx.loadedFromDisk = true;
            return std::optional<TableIndex>(std::move(idx));
        }

        // Reconstruccion: el .dat es la fuente de verdad.
        idx.tree.createEmpty();
        storage::TableScanner scanner(table.storage);
        storage::Record rec;
        while (scanner.next(rec)) {
            if (idx.columnOrdinal >= rec.tuple.size() ||
                !std::holds_alternative<std::int64_t>(rec.tuple[idx.columnOrdinal])) {
                return std::nullopt;
            }
            const auto key = std::get<std::int64_t>(rec.tuple[idx.columnOrdinal]);
            if (!idx.tree.insert(key, rec.id)) return std::nullopt;   // claves duplicadas
        }
        if (!idx.tree.validate()) return std::nullopt;
        if (const auto after = fingerprintOf(table.storage)) idx.tree.checkpoint(*after);
        return std::optional<TableIndex>(std::move(idx));
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

inline TableIndexMap buildTableIndexes(const sem::CatalogManager& catalog,
                                       std::size_t degree = 64) {
    TableIndexMap indexes;
    for (const auto& tableName : catalog.tableNames()) {
        const sem::TableInfo* table = catalog.findTable(tableName);
        if (!table) continue;
        if (auto idx = buildTableIndex(*table, degree)) {
            indexes.emplace(table->name, std::move(*idx));
        }
    }
    return indexes;
}

} // namespace db::index