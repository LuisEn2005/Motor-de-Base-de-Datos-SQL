#ifndef BPLUSTREE_H
#define BPLUSTREE_H

#include "BPlusNode.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace db::index {

  struct SearchResult {
    bool found{false};
    RowID rowId{storage::INVALID_ROW_ID};
    std::size_t pageAccesses{0};
  };

  struct SplitEvent {
    Key promotedKey{};            // separador que sube (en hojas: copia de la 1a clave de la derecha)
    std::size_t parentKeyCount{0};
    std::size_t leftKeyCount{0};
    std::size_t rightKeyCount{0};
    std::size_t treeHeight{0};
    bool leaf{false};             // true: se dividio una hoja; false: un nodo interno
  };

  struct RangeScanStats {
    std::size_t pageAccesses{0};  // nodos visitados: descenso + hojas recorridas
    std::size_t entries{0};       // pares entregados al visitante
  };

  class BPlusTree {
    public:
      explicit BPlusTree(std::size_t minimumDegree) : t_(minimumDegree) {
        if (t_ < 2) {
          throw std::invalid_argument("el grado minimo t debe ser >= 2");
        }
        root_ = std::make_unique<BPlusNode>(true);
      }

      std::size_t degree() const { return t_; }
      std::size_t maxKeys() const { return 2 * t_ - 1; }
      std::size_t minKeys() const { return t_ - 1; }
      std::size_t size() const { return size_; }
      std::size_t splitCount() const { return splitCount_; }
      bool empty() const { return size_ == 0; }

      void setSplitObserver(std::function<void(const SplitEvent&)> observer) {
        splitObserver_ = std::move(observer);
      }

      std::size_t height() const {
        std::size_t levels = 1;
        for (const BPlusNode* node = root_.get(); !node->isLeaf();
             node = node->children().front().get()) {
          ++levels;
        }
        return levels;
      }

      // Siempre desciende hasta una hoja: pageAccesses == height() en un arbol valido.
      SearchResult search(Key key) const {
        SearchResult result;
        const BPlusNode* node = root_.get();
        while (node != nullptr) {
          ++result.pageAccesses;
          if (node->isLeaf()) {
            const auto position = node->locate(key);
            if (position.found) {
              result.found = true;
              result.rowId = node->entries()[position.index].rowId;
            }
            return result;
          }
          const auto child = node->childIndex(key);
          if (child >= node->children().size()) return result;
          node = node->children()[child].get();
        }
        return result;
      }

      bool contains(Key key) const { return search(key).found; }

      // Recorre las hojas desde 'low' hasta 'high' (ausente = sin limite), en orden de clave.
      // visit(key, rowId) se invoca por cada par dentro del rango.
      template <typename Visitor>
      RangeScanStats scanRange(std::optional<Key> low, bool lowInclusive,
                               std::optional<Key> high, bool highInclusive,
                               Visitor&& visit) const {
        RangeScanStats stats;
        const BPlusNode* node = root_.get();
        while (node != nullptr && !node->isLeaf()) {
          ++stats.pageAccesses;
          const std::size_t child = low ? node->childIndex(*low) : 0;
          if (child >= node->children().size()) return stats;
          node = node->children()[child].get();
        }
        if (node == nullptr) return stats;
        ++stats.pageAccesses;                         // hoja inicial

        std::size_t position = low ? node->locate(*low).index : 0;
        if (low && !lowInclusive && position < node->entries().size() &&
            node->entries()[position].key == *low) {
          ++position;
        }

        while (node != nullptr) {
          const auto& entries = node->entries();
          for (; position < entries.size(); ++position) {
            const Entry& entry = entries[position];
            if (high && (entry.key > *high || (entry.key == *high && !highInclusive))) {
              return stats;
            }
            visit(entry.key, entry.rowId);
            ++stats.entries;
          }
          node = node->next();
          position = 0;
          if (node != nullptr) ++stats.pageAccesses;  // cada hoja enlazada es otra pagina
        }
        return stats;
      }

      // Comodidad: todas las entradas con low <= clave <= high.
      std::vector<Entry> range(Key low, Key high) const {
        std::vector<Entry> out;
        scanRange(low, true, high, true,
                  [&](Key key, RowID rowId) { out.push_back(Entry{key, rowId}); });
        return out;
      }

      const BPlusNode* firstLeaf() const {
        const BPlusNode* node = root_.get();
        while (node != nullptr && !node->isLeaf()) {
          node = node->children().empty() ? nullptr : node->children().front().get();
        }
        return node;
      }

      bool validate() const {
        std::size_t leafDepth = 0;
        std::size_t count = 0;
        std::vector<const BPlusNode*> leaves;
        if (!validateNode(root_.get(), std::nullopt, std::nullopt, 1, leafDepth, count, true,
                          leaves)) {
          return false;
        }
        if (count != size_) return false;
        for (std::size_t i = 0; i < leaves.size(); ++i) {   // la cadena de hojas es exacta
          const BPlusNode* expected = i + 1 < leaves.size() ? leaves[i + 1] : nullptr;
          if (leaves[i]->next() != expected) return false;
        }
        return true;
      }

      // Falso si la clave ya existe. Se inserta en la hoja y los desbordes se resuelven hacia arriba.
      bool insert(Key key, RowID rowId) {
        struct Step { BPlusNode* node; std::size_t child; };
        std::vector<Step> path;

        BPlusNode* node = root_.get();
        while (!node->isLeaf()) {
          const std::size_t child = node->childIndex(key);
          path.push_back({node, child});
          node = node->children()[child].get();
        }

        const auto position = node->locate(key);
        if (position.found) {
          return false;
        }
        node->entries().insert(node->entries().begin() + position.index, Entry{key, rowId});
        ++size_;
        if (node->keyCount() <= maxKeys()) {
          return true;
        }

        Key promoted{};
        bool splittingLeaf = true;
        std::unique_ptr<BPlusNode> right = splitLeaf(*node, promoted);
        std::size_t leftCount = node->keyCount();
        std::size_t rightCount = right->keyCount();

        while (true) {
          if (path.empty()) {                              // se divide la raiz: crece el arbol
            auto newRoot = std::make_unique<BPlusNode>(false);
            newRoot->keys().push_back(promoted);
            newRoot->children().push_back(std::move(root_));
            newRoot->children().push_back(std::move(right));
            root_ = std::move(newRoot);
            notifySplit(promoted, 1, leftCount, rightCount, splittingLeaf);
            return true;
          }
          const Step step = path.back();
          path.pop_back();
          BPlusNode* parent = step.node;
          parent->keys().insert(parent->keys().begin() + step.child, promoted);
          parent->children().insert(parent->children().begin() + step.child + 1,
                                    std::move(right));
          notifySplit(promoted, parent->keyCount(), leftCount, rightCount, splittingLeaf);
          if (parent->keyCount() <= maxKeys()) {
            return true;
          }
          splittingLeaf = false;
          right = splitInternal(*parent, promoted);
          leftCount = parent->keyCount();
          rightCount = right->keyCount();
        }
      }

      BPlusNode* root() { return root_.get(); }
      const BPlusNode* root() const { return root_.get(); }

      // Reemplaza la raiz (pruebas con arboles armados a mano) y reconstruye la cadena de hojas.
      void setRoot(std::unique_ptr<BPlusNode> newRoot) {
        if (!newRoot) {
          throw std::invalid_argument("la raiz no puede ser nula");
        }
        root_ = std::move(newRoot);
        relinkLeaves();
      }
      void setSize(std::size_t newSize) { size_ = newSize; }

    private:
      using Bound = std::optional<Key>;

      // Hoja con 2t entradas -> izquierda t, derecha t. El separador se COPIA al padre.
      static std::unique_ptr<BPlusNode> splitLeaf(BPlusNode& node, Key& promoted) {
        auto right = std::make_unique<BPlusNode>(true);
        auto& entries = node.entries();
        const std::size_t middle = entries.size() / 2;
        right->entries().assign(entries.begin() + middle, entries.end());
        entries.erase(entries.begin() + middle, entries.end());
        right->setNext(node.next());
        node.setNext(right.get());
        promoted = right->entries().front().key;
        return right;
      }

      // Interno con 2t claves -> izquierda t, derecha t-1, y la clave del medio SUBE.
      static std::unique_ptr<BPlusNode> splitInternal(BPlusNode& node, Key& promoted) {
        auto right = std::make_unique<BPlusNode>(false);
        auto& keys = node.keys();
        auto& children = node.children();
        const std::size_t middle = keys.size() / 2;
        promoted = keys[middle];
        right->keys().assign(keys.begin() + middle + 1, keys.end());
        for (std::size_t i = middle + 1; i < children.size(); ++i) {
          right->children().push_back(std::move(children[i]));
        }
        keys.resize(middle);
        children.resize(middle + 1);
        return right;
      }

      void notifySplit(Key promoted, std::size_t parentKeys, std::size_t left,
                       std::size_t right, bool leaf) {
        ++splitCount_;
        if (splitObserver_) {
          splitObserver_(SplitEvent{promoted, parentKeys, left, right, height(), leaf});
        }
      }

      static void collectLeaves(BPlusNode* node, std::vector<BPlusNode*>& out) {
        if (node == nullptr) return;
        if (node->isLeaf()) {
          out.push_back(node);
          return;
        }
        for (auto& child : node->children()) collectLeaves(child.get(), out);
      }

      void relinkLeaves() {
        std::vector<BPlusNode*> leaves;
        collectLeaves(root_.get(), leaves);
        for (std::size_t i = 0; i < leaves.size(); ++i) {
          leaves[i]->setNext(i + 1 < leaves.size() ? leaves[i + 1] : nullptr);
        }
      }

      // Invariantes: capacidad, orden, rango [low, high) de cada subarbol, hojas a igual
      // profundidad, internos con n+1 hijos y sin entradas, hojas sin hijos ni separadores.
      bool validateNode(const BPlusNode* node, Bound low, Bound high, std::size_t depth,
                        std::size_t& leafDepth, std::size_t& count, bool isRoot,
                        std::vector<const BPlusNode*>& leaves) const {
        if (node == nullptr) return false;
        const std::size_t n = node->keyCount();
        if (n > maxKeys()) return false;
        if (!isRoot && n < minKeys()) return false;
        if (!node->isLeaf() && n == 0) return false;

        for (std::size_t i = 0; i < n; ++i) {
          const Key k = node->keyAt(i);
          if (i > 0 && !(node->keyAt(i - 1) < k)) return false;
          if (low && k < *low) return false;
          if (high && !(k < *high)) return false;
        }

        if (node->isLeaf()) {
          if (!node->children().empty() || !node->keys().empty()) return false;
          count += n;
          leaves.push_back(node);
          if (leafDepth == 0) leafDepth = depth;
          return leafDepth == depth;
        }

        if (!node->entries().empty()) return false;
        const auto& children = node->children();
        if (children.size() != n + 1) return false;
        for (std::size_t i = 0; i < children.size(); ++i) {
          const Bound childLow = i == 0 ? low : Bound{node->keyAt(i - 1)};
          const Bound childHigh = i == n ? high : Bound{node->keyAt(i)};
          if (!validateNode(children[i].get(), childLow, childHigh, depth + 1, leafDepth,
                            count, false, leaves)) {
            return false;
          }
        }
        return true;
      }

      std::size_t t_;
      std::size_t size_{0};
      std::size_t splitCount_{0};
      std::unique_ptr<BPlusNode> root_;
      std::function<void(const SplitEvent&)> splitObserver_;
  };

}

#endif // BPLUSTREE_H