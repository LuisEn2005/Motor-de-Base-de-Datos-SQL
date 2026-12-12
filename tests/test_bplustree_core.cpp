#include "test_framework.hpp"

#include "../index/BPlusTree.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <vector>

namespace {

using db::index::BPlusNode;
using db::index::BPlusTree;
using db::index::Entry;
using db::index::Key;

storage::RowID rowIdFor(std::int64_t key) {
  return static_cast<storage::RowID>(key) * 10 + 1;
}

std::unique_ptr<BPlusNode> makeLeaf(std::vector<std::int64_t> keys) {
  auto node = std::make_unique<BPlusNode>(true);
  for (auto key : keys) node->entries().push_back(Entry{key, rowIdFor(key)});
  return node;
}

std::unique_ptr<BPlusNode> makeInternal(std::vector<std::int64_t> keys) {
  auto node = std::make_unique<BPlusNode>(false);
  node->keys() = std::move(keys);
  return node;
}

// raiz {10, 20}  ->  hojas [1,5] [10,15] [20,30,40]
BPlusTree smallTree() {
  BPlusTree tree(2);
  auto root = makeInternal({10, 20});
  root->children().push_back(makeLeaf({1, 5}));
  root->children().push_back(makeLeaf({10, 15}));
  root->children().push_back(makeLeaf({20, 30, 40}));
  tree.setRoot(std::move(root));
  tree.setSize(7);
  return tree;
}

std::vector<Key> collect(const BPlusTree& tree, std::optional<Key> low, bool lowInc,
                         std::optional<Key> high, bool highInc) {
  std::vector<Key> out;
  tree.scanRange(low, lowInc, high, highInc, [&](Key key, db::index::RowID) { out.push_back(key); });
  return out;
}

BPlusTree shuffledTree(std::size_t degree, int count, int step) {
  std::vector<std::int64_t> keys(static_cast<std::size_t>(count));
  for (int i = 0; i < count; ++i) keys[static_cast<std::size_t>(i)] = std::int64_t{i} * step;
  std::mt19937 gen(7);
  std::shuffle(keys.begin(), keys.end(), gen);
  BPlusTree tree(degree);
  for (auto key : keys) tree.insert(key, rowIdFor(key));
  return tree;
}

}  // namespace

TEST_CASE(bplustree_rejects_degree_below_two) {
  bool rejected = false;
  try { BPlusTree tree(1); } catch (const std::invalid_argument&) { rejected = true; }
  EXPECT_TRUE(rejected);
}

TEST_CASE(bplustree_starts_as_an_empty_valid_leaf) {
  BPlusTree tree(3);
  EXPECT_TRUE(tree.empty());
  EXPECT_EQ(tree.height(), 1U);
  EXPECT_EQ(tree.maxKeys(), 5U);
  EXPECT_EQ(tree.minKeys(), 2U);
  EXPECT_TRUE(tree.validate());
  const auto result = tree.search(42);
  EXPECT_TRUE(!result.found);
  EXPECT_EQ(result.rowId, storage::INVALID_ROW_ID);
  EXPECT_EQ(result.pageAccesses, 1U);
}

TEST_CASE(leaf_locate_and_internal_child_index) {
  const auto leaf = makeLeaf({10, 20, 30});
  EXPECT_TRUE(leaf->locate(20).found);
  EXPECT_EQ(leaf->locate(20).index, 1U);
  EXPECT_TRUE(!leaf->locate(5).found);
  EXPECT_EQ(leaf->locate(5).index, 0U);
  EXPECT_EQ(leaf->locate(25).index, 2U);
  EXPECT_EQ(leaf->locate(99).index, 3U);

  const auto internal = makeInternal({10, 20});
  EXPECT_EQ(internal->childIndex(5), 0U);
  EXPECT_EQ(internal->childIndex(10), 1U);   // la clave igual al separador va a la DERECHA
  EXPECT_EQ(internal->childIndex(15), 1U);
  EXPECT_EQ(internal->childIndex(20), 2U);
  EXPECT_EQ(internal->childIndex(99), 2U);
}

TEST_CASE(node_capacity_follows_minimum_degree) {
  const auto node = makeLeaf({1, 2, 3});
  EXPECT_TRUE(node->isFull(2));
  EXPECT_TRUE(!node->isFull(3));
  EXPECT_TRUE(node->hasMinimum(3));
  EXPECT_TRUE(!node->hasMinimum(5));
}

TEST_CASE(search_always_reaches_a_leaf_even_for_separator_keys) {
  const auto tree = smallTree();
  EXPECT_TRUE(tree.validate());
  EXPECT_EQ(tree.height(), 2U);
  for (std::int64_t key : {1, 5, 10, 15, 20, 30, 40}) {
    const auto result = tree.search(key);
    EXPECT_TRUE(result.found);
    EXPECT_EQ(result.rowId, rowIdFor(key));
    EXPECT_EQ(result.pageAccesses, 2U);      // 10 y 20 son separadores, pero se leen en la hoja
  }
  for (std::int64_t key : {0, 7, 11, 25, 99}) {
    EXPECT_TRUE(!tree.search(key).found);
  }
}

TEST_CASE(leaf_split_copies_the_separator_up) {
  BPlusTree tree(2);
  for (std::int64_t key : {10, 20, 30, 40}) tree.insert(key, rowIdFor(key));
  EXPECT_EQ(tree.height(), 2U);
  EXPECT_EQ(tree.root()->keys().size(), 1U);
  EXPECT_EQ(tree.root()->keys()[0], 30);                          // sube una COPIA
  EXPECT_EQ(tree.root()->children()[1]->entries().front().key, 30);  // y sigue en la hoja
  EXPECT_TRUE(tree.search(30).found);
  EXPECT_TRUE(tree.validate());
}

TEST_CASE(insert_rejects_duplicates) {
  BPlusTree tree(2);
  EXPECT_TRUE(tree.insert(5, 50));
  EXPECT_TRUE(!tree.insert(5, 99));
  EXPECT_EQ(tree.size(), 1U);
  EXPECT_EQ(tree.search(5).rowId, static_cast<storage::RowID>(50));
}

TEST_CASE(search_cost_equals_height_and_stays_logarithmic) {
  BPlusTree tree(2);
  for (std::int64_t key = 0; key < 1023; ++key) tree.insert(key, rowIdFor(key));
  EXPECT_EQ(tree.size(), 1023U);
  EXPECT_TRUE(tree.validate());
  EXPECT_TRUE(tree.height() >= 5U);
  EXPECT_TRUE(tree.height() <= 11U);
  for (std::int64_t key = 0; key < 1023; ++key) {
    const auto result = tree.search(key);
    EXPECT_TRUE(result.found);
    EXPECT_EQ(result.pageAccesses, tree.height());
  }
  EXPECT_TRUE(!tree.search(-1).found);
  EXPECT_TRUE(!tree.search(1023).found);
}

TEST_CASE(leaf_chain_visits_every_key_in_order) {
  for (std::size_t degree : {2U, 3U, 8U}) {
    const auto tree = shuffledTree(degree, 500, 3);
    EXPECT_TRUE(tree.validate());
    std::vector<Key> keys;
    for (const BPlusNode* leaf = tree.firstLeaf(); leaf != nullptr; leaf = leaf->next()) {
      for (const auto& entry : leaf->entries()) keys.push_back(entry.key);
    }
    EXPECT_EQ(keys.size(), 500U);
    EXPECT_TRUE(std::is_sorted(keys.begin(), keys.end()));
    EXPECT_TRUE(std::adjacent_find(keys.begin(), keys.end()) == keys.end());
  }
}

TEST_CASE(range_scan_honours_inclusive_and_exclusive_bounds) {
  const auto tree = shuffledTree(2, 100, 5);     // 0, 5, ..., 495
  using O = std::optional<Key>;

  auto r = collect(tree, O{100}, true, O{200}, true);
  EXPECT_EQ(r.size(), 21U);
  EXPECT_EQ(r.front(), 100);
  EXPECT_EQ(r.back(), 200);

  r = collect(tree, O{100}, false, O{200}, false);
  EXPECT_EQ(r.size(), 19U);
  EXPECT_EQ(r.front(), 105);
  EXPECT_EQ(r.back(), 195);

  EXPECT_EQ(collect(tree, O{101}, true, O{104}, true).size(), 0U);        // entre dos claves
  EXPECT_EQ(collect(tree, O{480}, true, std::nullopt, true).size(), 4U);  // solo cota inferior
  EXPECT_EQ(collect(tree, std::nullopt, true, O{10}, false).size(), 2U);  // solo cota superior
  EXPECT_EQ(collect(tree, std::nullopt, true, std::nullopt, true).size(), 100U);
  EXPECT_EQ(collect(tree, O{200}, true, O{100}, true).size(), 0U);        // invertido
  EXPECT_EQ(collect(tree, O{-50}, true, O{-1}, true).size(), 0U);
  EXPECT_EQ(collect(tree, O{500}, true, O{600}, true).size(), 0U);
  EXPECT_EQ(tree.range(100, 110).size(), 3U);
}

TEST_CASE(range_scan_cost_is_descent_plus_leaves_touched) {
  const auto tree = shuffledTree(4, 1000, 1);
  std::size_t seen = 0;
  const auto point = tree.scanRange(500, true, 500, true,
                                    [&](Key, db::index::RowID) { ++seen; });
  EXPECT_EQ(seen, 1U);
  EXPECT_TRUE(point.pageAccesses >= tree.height());
  EXPECT_TRUE(point.pageAccesses <= tree.height() + 1U);

  const auto wide = tree.scanRange(std::nullopt, true, std::nullopt, true,
                                   [&](Key, db::index::RowID) {});
  EXPECT_EQ(wide.entries, 1000U);
  EXPECT_TRUE(wide.pageAccesses > point.pageAccesses);
}

TEST_CASE(validate_detects_structural_violations) {
  {   // hojas a distinta profundidad
    BPlusTree tree(2);
    auto root = makeInternal({10, 20});
    auto deep = makeInternal({3});
    deep->children().push_back(makeLeaf({1, 2}));
    deep->children().push_back(makeLeaf({3, 4}));
    root->children().push_back(std::move(deep));
    root->children().push_back(makeLeaf({10, 15}));
    root->children().push_back(makeLeaf({20, 30}));
    tree.setRoot(std::move(root));
    tree.setSize(8);
    EXPECT_TRUE(!tree.validate());
  }
  {   // clave de la hoja izquierda fuera de su rango
    BPlusTree tree(2);
    auto root = makeInternal({10});
    root->children().push_back(makeLeaf({1, 11}));
    root->children().push_back(makeLeaf({30, 40}));
    tree.setRoot(std::move(root));
    tree.setSize(4);
    EXPECT_TRUE(!tree.validate());
  }
  {   // hoja desordenada
    BPlusTree tree(2);
    tree.setRoot(makeLeaf({5, 3}));
    tree.setSize(2);
    EXPECT_TRUE(!tree.validate());
  }
  {   // numero de hijos incorrecto
    BPlusTree tree(2);
    auto root = makeInternal({10, 20});
    root->children().push_back(makeLeaf({1, 5}));
    root->children().push_back(makeLeaf({12, 15}));
    tree.setRoot(std::move(root));
    tree.setSize(4);
    EXPECT_TRUE(!tree.validate());
  }
  {   // hijo nulo
    BPlusTree tree(2);
    auto root = makeInternal({10});
    root->children().push_back(makeLeaf({1, 5}));
    root->children().push_back(nullptr);
    tree.setRoot(std::move(root));
    tree.setSize(2);
    EXPECT_TRUE(!tree.validate());
  }
}

TEST_CASE(validate_detects_capacity_size_and_chain_errors) {
  {   // hoja bajo el minimo
    BPlusTree tree(3);
    auto root = makeInternal({50});
    root->children().push_back(makeLeaf({1}));
    root->children().push_back(makeLeaf({60, 70}));
    tree.setRoot(std::move(root));
    tree.setSize(3);
    EXPECT_TRUE(!tree.validate());
  }
  {   // hoja sobre el maximo
    BPlusTree tree(2);
    tree.setRoot(makeLeaf({1, 2, 3, 4}));
    tree.setSize(4);
    EXPECT_TRUE(!tree.validate());
  }
  {   // contador distinto de las entradas reales
    auto tree = smallTree();
    tree.setSize(6);
    EXPECT_TRUE(!tree.validate());
  }
  {   // cadena de hojas rota
    auto tree = smallTree();
    EXPECT_TRUE(tree.validate());
    tree.root()->children()[0]->setNext(nullptr);
    EXPECT_TRUE(!tree.validate());
  }
  {   // un nodo interno no debe guardar entradas
    auto tree = smallTree();
    tree.root()->entries().push_back(Entry{1, 1});
    EXPECT_TRUE(!tree.validate());
  }
}