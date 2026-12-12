#ifndef BPLUSNODE_H
#define BPLUSNODE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "../storage/RowID.hpp"

namespace db::index {
  using Key = std::int64_t;
  using RowID = storage::RowID;

  struct Entry {
    Key key{};
    RowID rowId{storage::INVALID_ROW_ID};
  };

  // Hoja: guarda 'entries' (clave + RowID) y enlaza con la hoja siguiente.
  // Interno: guarda 'keys' (separadores) y 'children' (keys.size() + 1 hijos).
  // El hijo i contiene claves k con keys[i-1] <= k < keys[i].
  class BPlusNode {
    public:
      struct Position {
        std::size_t index{0};
        bool found{false};
      };

      explicit BPlusNode(bool leaf) : leaf_(leaf) {}

      bool isLeaf() const { return leaf_; }
      void setLeaf(bool leaf) { leaf_ = leaf; }

      std::size_t keyCount() const { return leaf_ ? entries_.size() : keys_.size(); }
      Key keyAt(std::size_t i) const { return leaf_ ? entries_[i].key : keys_[i]; }

      std::vector<Entry>& entries() { return entries_; }
      const std::vector<Entry>& entries() const { return entries_; }
      std::vector<Key>& keys() { return keys_; }
      const std::vector<Key>& keys() const { return keys_; }
      std::vector<std::unique_ptr<BPlusNode>>& children() { return children_; }
      const std::vector<std::unique_ptr<BPlusNode>>& children() const { return children_; }

      BPlusNode* next() const { return next_; }
      void setNext(BPlusNode* node) { next_ = node; }

      bool isFull(std::size_t t) const { return keyCount() >= 2 * t - 1; }
      bool hasMinimum(std::size_t t) const { return keyCount() >= t - 1; }

      // Solo hojas: posicion de la primera entrada con clave >= key; found si es igual.
      Position locate(Key key) const {
        const auto it = std::lower_bound(
            entries_.begin(), entries_.end(), key,
            [](const Entry& e, Key k) { return e.key < k; });
        const auto index = static_cast<std::size_t>(it - entries_.begin());
        return {index, it != entries_.end() && it->key == key};
      }

      // Solo internos: hijo donde buscar 'key' (cantidad de separadores <= key).
      std::size_t childIndex(Key key) const {
        return static_cast<std::size_t>(
            std::upper_bound(keys_.begin(), keys_.end(), key) - keys_.begin());
      }

    private:
      bool leaf_;
      std::vector<Entry> entries_;
      std::vector<Key> keys_;
      std::vector<std::unique_ptr<BPlusNode>> children_;
      BPlusNode* next_{nullptr};
  };

}

#endif // BPLUSNODE_H