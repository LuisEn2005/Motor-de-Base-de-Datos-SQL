#pragma once

// Estado en tiempo de ejecucion de cada tabla: candado lectores/escritor, indice B+Tree
// persistente y escritor de disco. El MAPA se fija en el constructor; lo mutable vive dentro de
// cada TableRuntime y se protege con SU mutex.
//
// Al destruirse (apagado ordenado) hace checkpoint de cada indice: queda "limpio" y el proximo
// arranque lo carga sin escanear. Si el proceso muere antes, el .idx queda "sucio" y se reconstruye.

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
    std::string dataPath;                             // ruta del .dat (para la huella)
    std::optional<index::TableIndex> index;           // protegido por 'mutex'
    bool indexRebuildTried = false;                   // solo lo toca el escritor
    std::unique_ptr<storage::RecordManager> writer;   // solo lo toca el escritor (lazy)
    std::optional<index::Fingerprint> knownFp;
    
    bool dataUnchanged() const {
            if (!knownFp) return false;
            const auto now = index::fingerprintOf(dataPath);
            return now && *now == *knownFp;
        }
    bool indexIsFresh() const { return index.has_value() && dataUnchanged(); }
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
            runtime->dataPath = table->storage;
            if (useIndexes_) {
                if (auto idx = index::buildTableIndex(*table, degree_)) {
                    runtime->index.emplace(std::move(*idx));
                }
            }
            runtime->knownFp = index::fingerprintOf(table->storage);
            tables_.emplace(name, std::move(runtime));
        }
    }

    ~TableRegistry() { checkpointAll(); }

    TableRegistry(const TableRegistry&) = delete;
    TableRegistry& operator=(const TableRegistry&) = delete;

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

    bool indexLoadedFromDisk(const std::string& name) const {
        TableRuntime* rt = find(name);
        if (!rt) return false;
        std::shared_lock<std::shared_mutex> lock(rt->mutex);
        return rt->index && rt->index->loadedFromDisk;
    }

    std::size_t indexCount() const {
        std::size_t n = 0;
        for (const auto& kv : tables_) {
            std::shared_lock<std::shared_mutex> lock(kv.second->mutex);
            if (kv.second->index) ++n;
        }
        return n;
    }

    std::size_t loadedIndexCount() const {
        std::size_t n = 0;
        for (const auto& kv : tables_) {
            std::shared_lock<std::shared_mutex> lock(kv.second->mutex);
            if (kv.second->index && kv.second->index->loadedFromDisk) ++n;
        }
        return n;
    }

    void checkpointAll() noexcept {
        for (auto& kv : tables_) {
            TableRuntime& rt = *kv.second;
            try {
                std::unique_lock<std::shared_mutex> lock(rt.mutex);
                // Solo se sella un indice que sigue al dia con el .dat. Si el archivo cambio
                // por fuera, el indice queda "sucio" y se reconstruira en el proximo arranque.
                if (rt.indexIsFresh()) rt.index->tree.checkpoint(*rt.knownFp);
            } catch (...) {
            }
        }
    }

private:
    bool useIndexes_{false};
    std::size_t degree_{64};
    std::unordered_map<std::string, std::unique_ptr<TableRuntime>> tables_;
};

} // namespace db::sql