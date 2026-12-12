#pragma once

#include "Page.hpp"
#include "RowID.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <stdexcept>
#include <string>
#include <vector>

namespace storage {

enum class Durability { Flush, Fsync };

class DiskManager {
public:
  enum class OpenMode { ReadWriteCreate, ReadOnly };
  using Durability = storage::Durability;

  static constexpr std::size_t PAGE_SIZE = Page::DEFAULT_SIZE;

  explicit DiskManager(const std::string& path,
                       OpenMode mode = OpenMode::ReadWriteCreate,
                       Durability durability = Durability::Flush)
    : m_path(path), m_mode(mode), m_durability(durability)
  {
    if (m_mode == OpenMode::ReadWriteCreate) {
      { std::ofstream create(path, std::ios::binary | std::ios::app); }
      m_file.open(path, std::ios::binary | std::ios::in | std::ios::out);
    } else {
      m_file.open(path, std::ios::binary | std::ios::in);
    }
    if (!m_file) {
      throw std::runtime_error("DiskManager: no se pudo abrir " + path);
    }
    m_file.seekg(0, std::ios::end);
    const auto endPos = m_file.tellg();
    if (endPos < 0 || !m_file) {
      throw std::runtime_error("DiskManager: no se pudo leer tamaño de " + path);
    }
    const auto bytes = static_cast<std::size_t>(endPos);
    if (bytes % PAGE_SIZE != 0) {
      throw std::runtime_error("DiskManager: tamaño de archivo corrupto");
    }
    m_pageCount = bytes / PAGE_SIZE;

    if (m_mode == OpenMode::ReadWriteCreate && m_durability == Durability::Fsync) {
      // fsync trabaja sobre el archivo (inodo), no sobre el descriptor: un fd propio sirve.
      m_syncFd = ::open(path.c_str(), O_RDWR);
      if (m_syncFd < 0) {
        throw std::runtime_error("DiskManager: no se pudo abrir descriptor de sincronizacion: " +
                                 std::string(std::strerror(errno)));
      }
      syncParentDirectory();   // que la entrada del archivo nuevo tambien quede en disco
    } 
  }

  ~DiskManager()
  {
    if (m_syncFd >= 0) ::close(m_syncFd);
  }

  Page readPage(PageID id)
  {
    if (id == INVALID_PAGE_ID || id > m_pageCount) {
      throw std::out_of_range("DiskManager: la pagina no existe");
    }
    std::vector<std::uint8_t> bytes(PAGE_SIZE);
    m_file.clear();
    m_file.seekg(offsetOf(id));
    m_file.read(reinterpret_cast<char*>(bytes.data()),
                static_cast<std::streamsize>(PAGE_SIZE));
    if (!m_file) throw std::runtime_error("DiskManager: fallo de lectura");
    return Page(std::move(bytes));
  }

  void writePage(PageID id, const Page& page)
  {
    if (m_mode == OpenMode::ReadOnly) {
      throw std::logic_error("DiskManager: abierto en solo lectura");
    }
    if (id == INVALID_PAGE_ID || id > m_pageCount + 1) {
      throw std::out_of_range("DiskManager: PageID invalido o con hueco");
    }
    if (page.size() != PAGE_SIZE) {
      throw std::invalid_argument("DiskManager: tamaño de pagina incorrecto");
    }
    m_file.clear();
    m_file.seekp(offsetOf(id));
    m_file.write(reinterpret_cast<const char*>(page.raw().data()),
                 static_cast<std::streamsize>(PAGE_SIZE));
    m_file.flush();
    if (!m_file) throw std::runtime_error("DiskManager: fallo de escritura");
    if (m_durability == Durability::Fsync) sync();
    if (id == m_pageCount + 1) ++m_pageCount;
  }

  void reset()
  {
    if (m_mode == OpenMode::ReadOnly) {
      throw std::logic_error("DiskManager: abierto en solo lectura");
    }
    m_file.close();
    { std::ofstream truncate(m_path, std::ios::binary | std::ios::trunc); }
    m_file.clear();
    m_file.open(m_path, std::ios::binary | std::ios::in | std::ios::out);
    if (!m_file) throw std::runtime_error("DiskManager: no se pudo reabrir");
    m_pageCount = 0;
  }

  [[nodiscard]] std::size_t pageCount() const { return m_pageCount; }

  void sync()
  {
    if (m_syncFd < 0) return;
    if (::fsync(m_syncFd) != 0) {
      throw std::runtime_error("DiskManager: fallo fsync: " + std::string(std::strerror(errno)));
    }
  }
private:
  static std::streamoff offsetOf(PageID id)
  {
    return static_cast<std::streamoff>(id - 1) *
           static_cast<std::streamoff>(PAGE_SIZE);
  }
  
  void syncParentDirectory() const
  {
    const auto parent = std::filesystem::path(m_path).parent_path();
    const std::string dir = parent.empty() ? std::string(".") : parent.string();
    const int dfd = ::open(dir.c_str(), O_RDONLY);
    if (dfd >= 0) {
      (void)::fsync(dfd);
      ::close(dfd);
    }
  }

  std::string m_path;
  OpenMode m_mode{OpenMode::ReadWriteCreate};
  Durability m_durability{Durability::Flush};   // Antes de m_file
  std::fstream m_file;
  std::size_t m_pageCount{0};
  int m_syncFd{-1};
};

}  // namespace storage
