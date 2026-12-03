#include "test_framework.hpp"

#include "semantic_analyzer/catalog.h"
#include "storage/DiskManager.hpp"
#include "storage/Page.hpp"
#include "storage/RecordManager.hpp"
#include "storage/TableScanner.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

struct TempPath {
  std::string path;
  explicit TempPath(const std::string& name)
    : path((std::filesystem::temp_directory_path() / name).string())
  {
    std::remove(path.c_str());
  }
  ~TempPath() { std::remove(path.c_str()); }
};

void writeU16(std::vector<std::uint8_t>& buf, std::size_t pos, std::uint16_t v)
{
  buf[pos] = static_cast<std::uint8_t>(v & 0xFF);
  buf[pos + 1] = static_cast<std::uint8_t>(v >> 8);
}

}  // namespace

TEST_CASE(table_scanner_fails_on_missing_or_corrupt_size_file) {
  TempPath missing("db_test_missing_scanner.dat");
  bool missingRejected = false;
  try {
    storage::TableScanner scanner(missing.path);
  } catch (const std::runtime_error&) {
    missingRejected = true;
  }
  EXPECT_TRUE(missingRejected);
  EXPECT_TRUE(!std::filesystem::exists(missing.path));

  bool diskReadOnlyRejected = false;
  try {
    storage::DiskManager disk(missing.path, storage::DiskManager::OpenMode::ReadOnly);
  } catch (const std::runtime_error&) {
    diskReadOnlyRejected = true;
  }
  EXPECT_TRUE(diskReadOnlyRejected);
  EXPECT_TRUE(!std::filesystem::exists(missing.path));

  TempPath badSize("db_test_bad_size_scanner.dat");
  {
    std::ofstream out(badSize.path, std::ios::binary);
    out.write("abc", 3);
  }
  bool badSizeRejected = false;
  try {
    storage::TableScanner scanner(badSize.path);
  } catch (const std::runtime_error&) {
    badSizeRejected = true;
  }
  EXPECT_TRUE(badSizeRejected);
}

TEST_CASE(page_rejects_corrupted_slot_offsets_and_lengths) {
  storage::Page valid;
  const auto slot = valid.insert(storage::Page::Buffer(20, 0xAB));
  EXPECT_TRUE(slot.has_value());

  const std::size_t entryPos = valid.size() - storage::Page::ENTRY_SIZE;

  // Caso 1: offset apunta dentro de la cabecera (< HEADER_SIZE)
  {
    auto raw = valid.raw();
    writeU16(raw, entryPos, 0);
    bool rejected = false;
    try {
      storage::Page bad(std::move(raw));
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    EXPECT_TRUE(rejected);
  }

  // Caso 2: offset + length excede freeStart / limite de pagina
  {
    auto raw = valid.raw();
    writeU16(raw, entryPos + 2, 5000);
    bool rejected = false;
    try {
      storage::Page bad(std::move(raw));
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    EXPECT_TRUE(rejected);
  }
}

TEST_CASE(catalog_loads_storage_paths_and_rejects_invalid_schemas) {
  sem::CatalogManager catalog;
  std::string err;
  EXPECT_TRUE(catalog.loadFromFile("data/catalog.csv", err));

  const auto* est = catalog.findTable("estudiantes");
  const auto* cur = catalog.findTable("cursos");
  const auto* mat = catalog.findTable("matriculas");
  EXPECT_TRUE(est != nullptr);
  EXPECT_TRUE(cur != nullptr);
  EXPECT_TRUE(mat != nullptr);
  EXPECT_EQ(est->storage, std::string("data/tables/estudiantes.dat"));
  EXPECT_EQ(cur->storage, std::string("data/tables/cursos.dat"));
  EXPECT_EQ(mat->storage, std::string("data/tables/matriculas.dat"));
  EXPECT_EQ(est->columns.size(), 8U);
  EXPECT_EQ(cur->columns.size(), 6U);
  EXPECT_EQ(mat->columns.size(), 7U);

  // Rechaza tipo desconocido
  {
    sem::CatalogManager bad;
    std::string badErr;
    EXPECT_TRUE(!bad.loadFromString(
      "table_name,column_name,data_type,is_primary_key\n"
      "t,c,TEXTO,false\n",
      badErr));
  }

  // Rechaza fila incompleta (antes se ignoraba en silencio)
  {
    sem::CatalogManager bad;
    std::string badErr;
    EXPECT_TRUE(!bad.loadFromString(
      "table_name,column_name,data_type,is_primary_key\n"
      "t,c,INT\n",
      badErr));
  }

  // Rechaza valor booleano invalido en is_primary_key
  {
    sem::CatalogManager bad;
    std::string badErr;
    EXPECT_TRUE(!bad.loadFromString(
      "table_name,column_name,data_type,is_primary_key\n"
      "t,c,INT,quizas\n",
      badErr));
  }
}

TEST_CASE(table_scanner_reads_all_live_records_across_pages_and_reopens) {
  TempPath file("db_test_scanner_reopen.dat");

  // Archivo vacio valido (0 bytes -> 0 paginas)
  {
    storage::RecordManager emptyWriter(file.path);
  }
  {
    storage::TableScanner emptyScanner(file.path);
    storage::Record rec;
    EXPECT_EQ(emptyScanner.pageCount(), 0U);
    EXPECT_TRUE(!emptyScanner.next(rec));
    EXPECT_EQ(emptyScanner.pageAccesses(), 0U);
  }

  std::vector<storage::Record> expected;
  {
    storage::RecordManager writer(file.path);
    std::vector<storage::RowID> allIds;
    for (int i = 0; i < 400; ++i) {
      const storage::Tuple t{
        static_cast<std::int64_t>(i + 1),
        static_cast<double>(i) * 0.25,
        std::string("registro_") + std::to_string(i),
        (i % 2 == 0)};
      const auto id = writer.insert(t);
      allIds.push_back(id);
      if (i % 17 != 0) {
        expected.push_back({id, t});
      }
    }
    for (int i = 0; i < 400; i += 17) {
      EXPECT_TRUE(writer.erase(allIds[static_cast<std::size_t>(i)]));
    }
    EXPECT_TRUE(writer.pageCount() > 1U);
  }

  for (int pass = 0; pass < 2; ++pass) {
    storage::TableScanner scanner(file.path);
    std::vector<storage::Record> actual;
    storage::Record rec;
    while (scanner.next(rec)) {
      actual.push_back(rec);
    }
    EXPECT_TRUE(!scanner.next(rec));
    EXPECT_EQ(scanner.pageAccesses(), scanner.pageCount());
    EXPECT_EQ(actual.size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(actual[i].id, expected[i].id);
      EXPECT_TRUE(actual[i].tuple == expected[i].tuple);
    }
  }

  const auto hit = storage::TableScanner::readRecord(file.path, expected[0].id);
  EXPECT_TRUE(hit.has_value());
  EXPECT_TRUE(hit->tuple == expected[0].tuple);
  const auto miss = storage::TableScanner::readRecord(
    file.path, storage::makeRowID(999, 0));
  EXPECT_TRUE(!miss.has_value());
}

TEST_CASE(table_scanner_is_thread_safe_across_eight_concurrent_threads) {
  TempPath file("db_test_scanner_threads.dat");
  {
    storage::RecordManager writer(file.path);
    for (int i = 0; i < 1050; ++i) {
      writer.insert(storage::Tuple{
        static_cast<std::int64_t>(9007199254740992LL + i),
        static_cast<double>(i) / 8.0,
        std::string("fila_concurrente_") + std::to_string(i),
        (i % 3 == 0)});
    }
  }

  std::vector<storage::Record> oracle;
  {
    storage::TableScanner scanner(file.path);
    storage::Record rec;
    while (scanner.next(rec)) {
      oracle.push_back(rec);
    }
  }
  EXPECT_EQ(oracle.size(), 1050U);

  constexpr int kThreads = 8;
  std::vector<std::vector<storage::Record>> perThread(kThreads);
  std::vector<std::string> errors(kThreads);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);

  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      try {
        storage::TableScanner scanner(file.path);
        storage::Record rec;
        while (scanner.next(rec)) {
          perThread[t].push_back(rec);
        }
      } catch (const std::exception& ex) {
        errors[t] = ex.what();
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }

  for (int t = 0; t < kThreads; ++t) {
    EXPECT_TRUE(errors[t].empty());
    EXPECT_EQ(perThread[t].size(), oracle.size());
    for (std::size_t i = 0; i < oracle.size(); ++i) {
      EXPECT_EQ(perThread[t][i].id, oracle[i].id);
      EXPECT_TRUE(perThread[t][i].tuple == oracle[i].tuple);
    }
  }
}
