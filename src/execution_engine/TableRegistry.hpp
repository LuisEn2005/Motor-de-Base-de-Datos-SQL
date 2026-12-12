#pragma once

// Estado en tiempo de ejecucion de cada tabla: el candado lectores/escritor, su indice
// B-Tree y el escritor de disco. El MAPA se fija en el constructor y no cambia despues,
// de modo que buscar en el es seguro sin locks; lo mutable vive dentro de cada
// TableRuntime y se protege con SU mutex.

#include "../index/TableIndex.hpp"
#include "../semantic_analyzer/catalog.h"
#include "../storage/RecordManager.hpp"

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace db::sql {

struct TableRuntime {
    std::shared_mutex mutex;                          // SELECT: shared; INSERT: unique
    std::optional<index::TableIndex> index;           // protegido por 'mutex'
    bool indexRebuildTried = false;                   // solo lo toca el escritor
    std::unique_ptr<storage::RecordManager> writer;   // solo lo toca el escritor (lazy)
};

class TableRegistry {
public:
    TableRegistry() = default;

    TableRegistry(const sem::CatalogManager& catalog, bool useIndexes, std::size_t degree)
        : useIndexes_(useIndexes), degree_(degree) {
        for (const auto& name : catalog.tableNames()) {
            const sem::TableInfo* table = catalog.findTable(name);
            if (!table) continue;
            auto runtime = std::make_unique<TableRuntime>();
            if (useIndexes_) {
                if (auto idx = index::buildTableIndex(*table, degree_)) {
                    runtime->index.emplace(std::move(*idx));
                }
            }
            tables_.emplace(name, std::move(runtime));
        }
    }

    // El puntero devuelto es mutable aunque el registro sea const: lo que protege el
    // estado es el mutex de la tabla, no la constancia.
    TableRuntime* find(const std::string& name) const {
        const auto it = tables_.find(name);
        return it == tables_.end() ? nullptr : it->second.get();
    }

    bool useIndexes() const noexcept { return useIndexes_; }
    std::size_t degree() const noexcept { return degree_; }

    bool hasIndex(const std::string& name) const {
        TableRuntime* rt = find(name);
        if (!rt) return false;
        std::shared_lock<std::shared_mutex> lock(rt->mutex);
        return rt->index.has_value();
    }

    std::size_t indexCount() const {
        std::size_t n = 0;
        for (const auto& kv : tables_) {
            std::shared_lock<std::shared_mutex> lock(kv.second->mutex);
            if (kv.second->index) ++n;
        }
        return n;
    }

private:
    bool useIndexes_{false};
    std::size_t degree_{64};
    std::unordered_map<std::string, std::unique_ptr<TableRuntime>> tables_;
};

} // namespace db::sql