#pragma once

#include "Page.hpp"
#include "Record.hpp"
#include "RowID.hpp"
#include "TupleSerializer.hpp"

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace storage {

// Lector secuencial de solo lectura por consulta.
// Cada instancia mantiene su propio std::ifstream y como maximo una pagina en memoria;
// nunca se comparte entre hilos.
class TableScanner {
public:
  static constexpr std::size_t PAGE_SIZE = Page::DEFAULT_SIZE;

  explicit TableScanner(const std::string& path)
    : m_path(path), m_file(path, std::ios::binary | std::ios::in)
  {
    if (!m_file.is_open()) {
      throw std::runtime_error("TableScanner: no se pudo abrir " + path);
    }
    m_file.seekg(0, std::ios::end);
    const auto endPos = m_file.tellg();
    if (endPos < 0 || !m_file) {
      throw std::runtime_error("TableScanner: no se pudo leer tamaño de " + path);
    }
    const auto bytes = static_cast<std::size_t>(endPos);
    if (bytes % PAGE_SIZE != 0) {
      throw std::runtime_error("TableScanner: tamaño de archivo invalido: " + path);
    }
    m_pageCount = bytes / PAGE_SIZE;
    m_file.seekg(0, std::ios::beg);
  }

  TableScanner(const TableScanner&) = delete;
  TableScanner& operator=(const TableScanner&) = delete;
  TableScanner(TableScanner&&) noexcept = default;
  TableScanner& operator=(TableScanner&&) noexcept = default;

  bool next(Record& out)
  {
    while (true) {
      while (!m_currentPage || m_nextSlot >= m_currentPage->slotCount()) {
        if (m_nextPage > m_pageCount) {
          m_currentPage.reset();
          return false;
        }
        m_currentPage = loadPage(static_cast<PageID>(m_nextPage));
        ++m_pageAccesses;
        m_currentPageId = static_cast<PageID>(m_nextPage);
        ++m_nextPage;
        m_nextSlot = 0;
      }

      const auto slot = static_cast<SlotID>(m_nextSlot++);
      const auto bytes = m_currentPage->get(slot);
      if (!bytes) continue;

      out.id = makeRowID(m_currentPageId, slot);
      out.tuple = TupleSerializer::deserialize(*bytes);
      return true;
    }
  }

  // Lectura puntual de solo lectura usando un flujo propio (sin compartir cursor).
  [[nodiscard]] static std::optional<Record> readRecord(const std::string& path,
                                                        RowID id)
  {
    if (!isValidRowID(id)) return std::nullopt;
    std::ifstream file(path, std::ios::binary | std::ios::in);
    if (!file.is_open()) {
      throw std::runtime_error("TableScanner: no se pudo abrir " + path);
    }
    file.seekg(0, std::ios::end);
    const auto endPos = file.tellg();
    if (endPos < 0 || !file) {
      throw std::runtime_error("TableScanner: no se pudo leer tamaño de " + path);
    }
    const auto totalBytes = static_cast<std::size_t>(endPos);
    if (totalBytes % PAGE_SIZE != 0) {
      throw std::runtime_error("TableScanner: tamaño de archivo invalido: " + path);
    }
    const auto totalPages = totalBytes / PAGE_SIZE;
    const auto pId = pageID(id);
    if (pId > totalPages) return std::nullopt;

    std::vector<std::uint8_t> raw(PAGE_SIZE);
    file.seekg(offsetOf(pId));
    file.read(reinterpret_cast<char*>(raw.data()),
              static_cast<std::streamsize>(PAGE_SIZE));
    if (!file || file.gcount() != static_cast<std::streamsize>(PAGE_SIZE)) {
      throw std::runtime_error("TableScanner: fallo de lectura de pagina");
    }
    const Page page(std::move(raw));
    const auto bytes = page.get(slotID(id));
    if (!bytes) return std::nullopt;
    return Record{id, TupleSerializer::deserialize(*bytes)};
  }

  [[nodiscard]] static std::vector<Record> readRecords(const std::string& path,
                                                       const std::vector<RowID>& ids,
                                                       std::size_t& pagesRead)
  {
    pagesRead = 0;
    std::vector<Record> out;
    if (ids.empty()) return out;

    std::ifstream file(path, std::ios::binary | std::ios::in);
    if (!file.is_open()) {
      throw std::runtime_error("TableScanner: no se pudo abrir " + path);
    }
    file.seekg(0, std::ios::end);
    const auto endPos = file.tellg();
    if (endPos < 0 || !file) {
      throw std::runtime_error("TableScanner: no se pudo leer tamaño de " + path);
    }
    const auto totalBytes = static_cast<std::size_t>(endPos);
    if (totalBytes % PAGE_SIZE != 0) {
      throw std::runtime_error("TableScanner: tamaño de archivo invalido: " + path);
    }
    const auto totalPages = totalBytes / PAGE_SIZE;

    std::optional<Page> current;
    PageID currentId = INVALID_PAGE_ID;
    for (const RowID id : ids) {
      if (!isValidRowID(id)) continue;
      const auto pId = pageID(id);
      if (pId > totalPages) continue;
      if (!current || pId != currentId) {
        std::vector<std::uint8_t> raw(PAGE_SIZE);
        file.clear();
        file.seekg(offsetOf(pId));
        file.read(reinterpret_cast<char*>(raw.data()),
                  static_cast<std::streamsize>(PAGE_SIZE));
        if (!file || file.gcount() != static_cast<std::streamsize>(PAGE_SIZE)) {
          throw std::runtime_error("TableScanner: fallo de lectura de pagina");
        }
        current.emplace(std::move(raw));
        currentId = pId;
        ++pagesRead;
      }
      const auto bytes = current->get(slotID(id));
      if (!bytes) continue;
      out.push_back(Record{id, TupleSerializer::deserialize(*bytes)});
    }
    return out;
  }

  [[nodiscard]] const std::string& path() const noexcept { return m_path; }
  [[nodiscard]] std::size_t pageCount() const noexcept { return m_pageCount; }
  [[nodiscard]] std::size_t pageAccesses() const noexcept { return m_pageAccesses; }

private:
  static std::streamoff offsetOf(PageID id) noexcept
  {
    return static_cast<std::streamoff>(id - 1) *
           static_cast<std::streamoff>(PAGE_SIZE);
  }

  Page loadPage(PageID id)
  {
    std::vector<std::uint8_t> bytes(PAGE_SIZE);
    m_file.clear();
    m_file.seekg(offsetOf(id));
    m_file.read(reinterpret_cast<char*>(bytes.data()),
                static_cast<std::streamsize>(PAGE_SIZE));
    if (!m_file || m_file.gcount() != static_cast<std::streamsize>(PAGE_SIZE)) {
      throw std::runtime_error("TableScanner: fallo de lectura en " + m_path);
    }
    return Page(std::move(bytes));
  }

  std::string m_path;
  std::ifstream m_file;
  std::size_t m_pageCount{0};
  std::size_t m_nextPage{1};
  PageID m_currentPageId{INVALID_PAGE_ID};
  std::size_t m_nextSlot{0};
  std::size_t m_pageAccesses{0};
  std::optional<Page> m_currentPage;
};

}  // namespace storage
