#include "test_framework.hpp"

#include "index/DiskBPlusTree.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using db::index::DiskBPlusTree;
using db::index::Fingerprint;
using db::index::Key;
using db::index::RowID;

struct TempIdx {
  std::string path;
  explicit TempIdx(const std::string& name)
    : path((std::filesystem::temp_directory_path() / name).string())
  { std::remove(path.c_str()); }
  ~TempIdx() { std::remove(path.c_str()); }
};

RowID rowIdFor(Key key) { return static_cast<RowID>(key) * 10 + 1; }

std::vector<Key> shuffledKeys(int count, unsigned seed, int step = 1) {
  std::vector<Key> keys(static_cast<std::size_t>(count));
  for (int i = 0; i < count; ++i) keys[static_cast<std::size_t>(i)] = Key{i} * step;
  std::mt19937 gen(seed);
  std::shuffle(keys.begin(), keys.end(), gen);
  return keys;
}

std::vector<Key> collect(const DiskBPlusTree& tree, std::optional<Key> low, bool lowInc,
                         std::optional<Key> high, bool highInc) {
  std::vector<Key> out;
  tree.scanRange(low, lowInc, high, highInc, [&](Key key, RowID) { out.push_back(key); });
  return out;
}

}  // namespace

TEST_CASE(disk_tree_rejects_invalid_degrees) {
  TempIdx file("db_test_bpi_degree.idx");
  bool low = false, high = false;
  try { DiskBPlusTree tree(file.path, 1); } catch (const std::invalid_argument&) { low = true; }
  try { DiskBPlusTree tree(file.path, 128); } catch (const std::invalid_argument&) { high = true; }
  EXPECT_TRUE(low);
  EXPECT_TRUE(high);
}

TEST_CASE(disk_tree_starts_empty_and_valid) {
  TempIdx file("db_test_bpi_empty.idx");
  DiskBPlusTree tree(file.path, 3);
  tree.createEmpty();
  EXPECT_TRUE(tree.empty());
  EXPECT_EQ(tree.height(), 1U);
  EXPECT_EQ(tree.pageCount(), 2U);
  EXPECT_TRUE(tree.validate());
  const auto r = tree.search(42);
  EXPECT_TRUE(!r.found);
  EXPECT_EQ(r.pageAccesses, 1U);
}

TEST_CASE(disk_tree_inserts_in_any_order_and_keeps_invariants) {
  for (std::size_t degree : {2U, 3U, 8U}) {
    TempIdx file("db_test_bpi_order.idx");
    DiskBPlusTree tree(file.path, degree);
    tree.createEmpty();
    std::vector<Key> keys(600);
    for (int i = 0; i < 600; ++i) keys[static_cast<std::size_t>(i)] = i;
    auto desc = keys;
    std::reverse(desc.begin(), desc.end());
    const auto shuffled = shuffledKeys(600, 11);
    const std::vector<std::vector<Key>>* orders[] = {nullptr};
    (void)orders;

    // Tres arboles, tres ordenes de insercion (ascendente, descendente, aleatorio).
    for (const std::vector<Key>* order :
         std::initializer_list<const std::vector<Key>*>{&keys, &desc, &shuffled}) {
      TempIdx f2("db_test_bpi_order2.idx");
      DiskBPlusTree t(f2.path, degree);
      t.createEmpty();
      for (Key key : *order) EXPECT_TRUE(t.insert(key, rowIdFor(key)));
      EXPECT_EQ(t.size(), 600U);
      EXPECT_TRUE(t.validate());
      EXPECT_TRUE(t.height() > 1U);
      EXPECT_TRUE(t.splitCount() > 0U);
      for (Key key = 0; key < 600; ++key) {
        const auto r = t.search(key);
        EXPECT_TRUE(r.found);
        EXPECT_EQ(r.rowId, rowIdFor(key));
        EXPECT_EQ(r.pageAccesses, t.height());
      }
      EXPECT_TRUE(!t.search(-1).found);
      EXPECT_TRUE(!t.search(600).found);
    }
  }
}

TEST_CASE(disk_tree_rejects_duplicates_without_touching_the_file) {
  TempIdx file("db_test_bpi_dup.idx");
  DiskBPlusTree tree(file.path, 2);
  tree.createEmpty();
  EXPECT_TRUE(tree.insert(5, 50));
  EXPECT_TRUE(!tree.insert(5, 99));
  EXPECT_EQ(tree.size(), 1U);
  EXPECT_EQ(tree.search(5).rowId, static_cast<RowID>(50));
  EXPECT_TRUE(tree.validate());
}

TEST_CASE(disk_tree_range_scan_matches_a_std_map_oracle) {
  TempIdx file("db_test_bpi_range.idx");
  DiskBPlusTree tree(file.path, 3);
  tree.createEmpty();
  std::map<Key, RowID> oracle;
  for (Key key : shuffledKeys(300, 5, 5)) {          // 0, 5, ..., 1495
    tree.insert(key, rowIdFor(key));
    oracle[key] = rowIdFor(key);
  }
  using O = std::optional<Key>;

  std::mt19937 gen(99);
  for (int round = 0; round < 200; ++round) {
    const Key a = static_cast<Key>(gen() % 1600) - 50;
    const Key b = static_cast<Key>(gen() % 1600) - 50;
    const bool lowInc = (gen() % 2) == 0;
    const bool highInc = (gen() % 2) == 0;
    std::vector<Key> expected;
    for (const auto& kv : oracle) {
      const bool okLow = lowInc ? kv.first >= a : kv.first > a;
      const bool okHigh = highInc ? kv.first <= b : kv.first < b;
      if (okLow && okHigh) expected.push_back(kv.first);
    }
    EXPECT_TRUE(collect(tree, O{a}, lowInc, O{b}, highInc) == expected);
  }
  EXPECT_EQ(collect(tree, std::nullopt, true, std::nullopt, true).size(), 300U);
  EXPECT_EQ(collect(tree, O{1490}, true, std::nullopt, true).size(), 2U);
  EXPECT_EQ(collect(tree, std::nullopt, true, O{10}, false).size(), 2U);
  EXPECT_EQ(tree.range(100, 110).size(), 3U);
}

TEST_CASE(disk_tree_reloads_after_checkpoint) {
  TempIdx file("db_test_bpi_reload.idx");
  const Fingerprint fp{4096, 777};
  {
    DiskBPlusTree tree(file.path, 3);
    tree.createEmpty();
    for (Key key : shuffledKeys(400, 7)) EXPECT_TRUE(tree.insert(key, rowIdFor(key)));
    tree.checkpoint(fp);
  }
  {
    DiskBPlusTree tree(file.path, 3);
    EXPECT_TRUE(tree.tryLoad(fp));
    EXPECT_EQ(tree.size(), 400U);
    EXPECT_TRUE(tree.validate());
    for (Key key = 0; key < 400; ++key) {
      const auto r = tree.search(key);
      EXPECT_TRUE(r.found);
      EXPECT_EQ(r.rowId, rowIdFor(key));
    }
    EXPECT_EQ(tree.range(10, 19).size(), 10U);
    // Se puede seguir insertando tras cargar.
    EXPECT_TRUE(tree.insert(1000, rowIdFor(1000)));
    EXPECT_TRUE(!tree.insert(10, 1));
    EXPECT_TRUE(tree.validate());
    tree.checkpoint(Fingerprint{4096, 888});
  }
  {
    DiskBPlusTree tree(file.path, 3);
    EXPECT_TRUE(tree.tryLoad(Fingerprint{4096, 888}));
    EXPECT_EQ(tree.size(), 401U);
    EXPECT_TRUE(tree.search(1000).found);
  }
}

TEST_CASE(disk_tree_refuses_dirty_stale_or_mismatched_files) {
  TempIdx file("db_test_bpi_refuse.idx");
  const Fingerprint fp{4096, 555};
  {
    DiskBPlusTree tree(file.path, 3);
    tree.createEmpty();
    for (Key key = 0; key < 100; ++key) tree.insert(key, rowIdFor(key));
    tree.checkpoint(fp);
  }
  {   // huella distinta: el .dat cambio
    DiskBPlusTree tree(file.path, 3);
    EXPECT_TRUE(!tree.tryLoad(Fingerprint{4096, 556}));
    EXPECT_TRUE(!tree.tryLoad(Fingerprint{8192, 555}));
  }
  {   // grado distinto
    DiskBPlusTree tree(file.path, 4);
    EXPECT_TRUE(!tree.tryLoad(fp));
  }
  {   // se modifica y se "cae" antes del checkpoint: queda sucio
    DiskBPlusTree tree(file.path, 3);
    EXPECT_TRUE(tree.tryLoad(fp));
    EXPECT_TRUE(tree.insert(500, rowIdFor(500)));
  }
  {
    DiskBPlusTree tree(file.path, 3);
    EXPECT_TRUE(!tree.tryLoad(fp));
    tree.createEmpty();                          // la reconstruccion siempre es posible
    EXPECT_TRUE(tree.empty());
    EXPECT_TRUE(tree.validate());
  }
}

TEST_CASE(disk_tree_detects_a_corrupted_page_on_load) {
  TempIdx file("db_test_bpi_corrupt.idx");
  const Fingerprint fp{4096, 1};
  {
    DiskBPlusTree tree(file.path, 2);
    tree.createEmpty();
    for (Key key = 0; key < 200; ++key) tree.insert(key, rowIdFor(key));
    tree.checkpoint(fp);
  }
  {   // se altera un byte en medio de la pagina 3
    std::fstream f(file.path, std::ios::binary | std::ios::in | std::ios::out);
    f.seekp(3 * 4096 + 100);
    const char bad = static_cast<char>(0x5A);
    f.write(&bad, 1);
  }
  DiskBPlusTree tree(file.path, 2);
  EXPECT_TRUE(!tree.tryLoad(fp));
}

TEST_CASE(disk_tree_file_has_exactly_the_declared_pages) {
  TempIdx file("db_test_bpi_size.idx");
  DiskBPlusTree tree(file.path, 3);
  tree.createEmpty();
  for (Key key : shuffledKeys(500, 3)) tree.insert(key, rowIdFor(key));
  EXPECT_EQ(std::filesystem::file_size(file.path),
            static_cast<std::uintmax_t>(tree.pageCount()) * 4096U);
}

TEST_CASE(disk_tree_file_is_locked_against_a_second_owner) {
  TempIdx file("db_test_bpi_lock.idx");
  DiskBPlusTree first(file.path, 2);
  bool rejected = false;
  try {
    DiskBPlusTree second(file.path, 2);
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  EXPECT_TRUE(rejected);
}

TEST_CASE(disk_tree_matches_the_in_memory_bplustree) {
  TempIdx file("db_test_bpi_equiv.idx");
  DiskBPlusTree disk(file.path, 4);
  disk.createEmpty();
  db::index::BPlusTree memory(4);
  for (Key key : shuffledKeys(700, 21, 3)) {
    EXPECT_EQ(disk.insert(key, rowIdFor(key)), memory.insert(key, rowIdFor(key)));
  }
  EXPECT_EQ(disk.size(), memory.size());
  EXPECT_EQ(disk.height(), memory.height());
  EXPECT_EQ(disk.splitCount(), memory.splitCount());
  for (Key key = -5; key < 2200; ++key) {
    const auto a = disk.search(key);
    const auto b = memory.search(key);
    EXPECT_EQ(a.found, b.found);
    EXPECT_EQ(a.rowId, b.rowId);
    EXPECT_EQ(a.pageAccesses, b.pageAccesses);
  }
}