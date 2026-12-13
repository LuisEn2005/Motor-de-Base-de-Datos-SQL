#ifndef DISKBPLUSTREE_H
#define DISKBPLUSTREE_H

// B+Tree persistente: los nodos viven en paginas de 4096 bytes dentro de un archivo .idx.
//
// Archivo:
//   pagina 0     : cabecera (magic, grado, raiz, paginas, entradas, altura, marca de limpio,
//                  huella del .dat) + checksum
//   paginas 1..  : nodos (hoja o interno) con checksum
//
// Protocolo de seguridad: el .dat es la fuente de verdad. El indice solo se considera valido
// si fue guardado con checkpoint() (marca "limpio") Y la huella del .dat coincide. Cualquier
// otro caso (caida, .dat cambiado, archivo danado) = reconstruir.
//
// Concurrencia: search/scanRange son const y solo hacen pread (sin cursor compartido).
// insert/createEmpty/checkpoint requieren exclusion externa (unique_lock de la tabla).

#include "BPlusTree.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace db::index {

using PageId = std::uint32_t;

// "Huella" del .dat al momento de guardar el indice.
struct Fingerprint {
  std::uint64_t dataSize{0};
  std::int64_t dataMtimeNs{0};
  bool operator==(const Fingerprint& o) const {
    return dataSize == o.dataSize && dataMtimeNs == o.dataMtimeNs;
  }
  bool operator!=(const Fingerprint& o) const { return !(*this == o); }
};

inline std::optional<Fingerprint> fingerprintOf(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return std::nullopt;
  Fingerprint fp;
  fp.dataSize = static_cast<std::uint64_t>(st.st_size);
  fp.dataMtimeNs = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                   static_cast<std::int64_t>(st.st_mtim.tv_nsec);
  return fp;
}

namespace disk_detail {

inline void put16(std::uint8_t* p, std::uint16_t v) {
  p[0] = static_cast<std::uint8_t>(v & 0xFF);
  p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
}
inline void put32(std::uint8_t* p, std::uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
}
inline void put64(std::uint8_t* p, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
}
inline std::uint16_t get16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}
inline std::uint32_t get32(const std::uint8_t* p) {
  std::uint32_t v = 0;
  for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
  return v;
}
inline std::uint64_t get64(const std::uint8_t* p) {
  std::uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
  return v;
}

// FNV-1a de 32 bits: detecta paginas danadas o a medio escribir.
inline std::uint32_t checksum(const std::uint8_t* data, std::size_t n) {
  std::uint32_t h = 2166136261u;
  for (std::size_t i = 0; i < n; ++i) {
    h ^= data[i];
    h *= 16777619u;
  }
  return h;
}

}  // namespace disk_detail

// Archivo de paginas con pread/pwrite (sin cursor compartido) y bloqueo exclusivo.
class PagedFile {
  public:
    static constexpr std::size_t kPageSize = 4096;

    PagedFile() = default;
    ~PagedFile() { close(); }
    PagedFile(const PagedFile&) = delete;
    PagedFile& operator=(const PagedFile&) = delete;
    PagedFile(PagedFile&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    PagedFile& operator=(PagedFile&& other) noexcept {
      if (this != &other) {
        close();
        fd_ = std::exchange(other.fd_, -1);
      }
      return *this;
    }

    // Abre (o crea) el archivo y toma un bloqueo exclusivo. Lanza si otro lo tiene abierto.
    void open(const std::string& path) {
      fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
      if (fd_ < 0) {
        throw std::runtime_error("PagedFile: no se pudo abrir " + path + ": " +
                                 std::strerror(errno));
      }
      if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
        const int e = errno;
        close();
        throw std::runtime_error("PagedFile: " + path +
                                 " esta en uso por otro indice o proceso (" +
                                 std::strerror(e) + ")");
      }
    }

    void close() noexcept {
      if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
      }
    }

    std::uint64_t sizeBytes() const {
      struct stat st {};
      if (::fstat(fd_, &st) != 0) {
        throw std::runtime_error(std::string("PagedFile: fstat fallo: ") + std::strerror(errno));
      }
      return static_cast<std::uint64_t>(st.st_size);
    }

    // false si la pagina no existe (fin de archivo antes de completarla).
    bool readPage(PageId id, std::uint8_t* buffer) const {
      const off_t base = static_cast<off_t>(id) * static_cast<off_t>(kPageSize);
      std::size_t done = 0;
      while (done < kPageSize) {
        const ssize_t r = ::pread(fd_, buffer + done, kPageSize - done,
                                  base + static_cast<off_t>(done));
        if (r > 0) {
          done += static_cast<std::size_t>(r);
          continue;
        }
        if (r == 0) return false;
        if (errno == EINTR) continue;
        throw std::runtime_error(std::string("PagedFile: error de lectura: ") +
                                 std::strerror(errno));
      }
      return true;
    }

    void writePage(PageId id, const std::uint8_t* buffer) {
      const off_t base = static_cast<off_t>(id) * static_cast<off_t>(kPageSize);
      std::size_t done = 0;
      while (done < kPageSize) {
        const ssize_t w = ::pwrite(fd_, buffer + done, kPageSize - done,
                                   base + static_cast<off_t>(done));
        if (w > 0) {
          done += static_cast<std::size_t>(w);
          continue;
        }
        if (w < 0 && errno == EINTR) continue;
        throw std::runtime_error(std::string("PagedFile: error de escritura: ") +
                                 std::strerror(errno));
      }
    }

    void truncate() {
      if (::ftruncate(fd_, 0) != 0) {
        throw std::runtime_error(std::string("PagedFile: ftruncate fallo: ") +
                                 std::strerror(errno));
      }
    }

    void sync() {
      if (::fsync(fd_) != 0) {
        throw std::runtime_error(std::string("PagedFile: fsync fallo: ") + std::strerror(errno));
      }
    }

  private:
    int fd_{-1};
};

// Nodo decodificado en memoria (una pagina).
struct DiskNode {
  bool leaf{true};
  std::vector<Entry> entries;      // hoja: (clave, RowID)
  std::vector<Key> keys;           // interno: separadores
  std::vector<PageId> children;    // interno: keys.size() + 1 paginas hijas
  PageId next{0};                  // hoja: siguiente hoja (0 = ninguna)

  std::size_t keyCount() const { return leaf ? entries.size() : keys.size(); }
  Key keyAt(std::size_t i) const { return leaf ? entries[i].key : keys[i]; }
};

class DiskBPlusTree {
  public:
    static constexpr std::size_t kPageSize = PagedFile::kPageSize;
    static constexpr std::size_t kPageHeader = 16;
    static constexpr std::size_t kLeafCapacity = (kPageSize - kPageHeader) / 16;          // 255
    static constexpr std::size_t kInternalCapacity = (kPageSize - kPageHeader - 4) / 12;  // 339
    static constexpr std::size_t kChildrenOffset = kPageHeader + 8 * kInternalCapacity;
    static constexpr std::size_t kMaxDegree = 127;   // 2t-1 claves caben en una hoja

    static_assert(2 * kMaxDegree <= kLeafCapacity, "una hoja debe aguantar 2t entradas");
    static_assert(2 * kMaxDegree <= kInternalCapacity, "un interno debe aguantar 2t claves");
    static_assert(kChildrenOffset + 4 * (kInternalCapacity + 1) <= kPageSize,
                  "los hijos deben caber en la pagina");

    // Abre o crea el archivo (con bloqueo exclusivo). Queda "sin cargar": use tryLoad o createEmpty.
    DiskBPlusTree(const std::string& path, std::size_t minimumDegree)
        : t_(minimumDegree), path_(path) {
      if (t_ < 2 || t_ > kMaxDegree) {
        throw std::invalid_argument("el grado minimo t debe estar entre 2 y 127");
      }
      file_.open(path);
    }

    std::size_t degree() const { return t_; }
    std::size_t maxKeys() const { return 2 * t_ - 1; }
    std::size_t minKeys() const { return t_ - 1; }
    std::size_t size() const { return size_; }
    std::size_t height() const { return height_; }
    std::size_t pageCount() const { return pageCount_; }
    std::size_t splitCount() const { return splitCount_; }
    bool empty() const { return size_ == 0; }
    bool loaded() const { return loaded_; }
    bool dirty() const { return dirty_; }
    const std::string& path() const { return path_; }

    // Carga un indice existente. true solo si esta limpio, coincide con el grado y con la huella
    // esperada del .dat, y supera la validacion completa. Si devuelve false, el arbol queda sin cargar.
    bool tryLoad(const Fingerprint& expected) {
      loaded_ = false;
      failed_ = false;
      try {
        const std::uint64_t bytes = file_.sizeBytes();
        if (bytes < 2 * kPageSize || bytes % kPageSize != 0) return false;

        std::array<std::uint8_t, kPageSize> page{};
        if (!file_.readPage(0, page.data())) return false;
        using namespace disk_detail;
        if (get32(page.data()) != checksum(page.data() + 4, kPageSize - 4)) return false;
        if (std::memcmp(page.data() + 4, kMagic, 8) != 0) return false;
        if (get32(page.data() + 12) != kVersion) return false;
        if (get32(page.data() + 16) != kPageSize) return false;
        if (get32(page.data() + 20) != t_) return false;
        if ((get32(page.data() + 44) & 1U) != 0) return false;            // quedo sucio

        const PageId root = get32(page.data() + 24);
        const std::uint32_t pages = get32(page.data() + 28);
        if (pages != bytes / kPageSize || root == 0 || root >= pages) return false;
        Fingerprint saved;
        saved.dataSize = get64(page.data() + 48);
        saved.dataMtimeNs = static_cast<std::int64_t>(get64(page.data() + 56));
        if (saved != expected) return false;                              // el .dat cambio

        root_ = root;
        pageCount_ = pages;
        size_ = static_cast<std::size_t>(get64(page.data() + 32));
        height_ = get32(page.data() + 40);
        splitCount_ = 0;
        dirty_ = false;
        loaded_ = true;
        if (!validate()) {
          loaded_ = false;
          return false;
        }
        return true;
      } catch (const std::exception&) {
        loaded_ = false;
        return false;
      }
    }

    // Vacia el archivo y deja un indice vacio (una hoja raiz). Queda marcado como sucio.
    void createEmpty() {
      file_.truncate();
      root_ = 1;
      pageCount_ = 2;
      height_ = 1;
      size_ = 0;
      splitCount_ = 0;
      failed_ = false;
      writeNode(1, DiskNode{});
      writeHeader(true, Fingerprint{});
      file_.sync();
      dirty_ = true;
      loaded_ = true;
    }

    // Guarda todo: paginas a disco, luego cabecera "limpia" con la huella del .dat.
    void checkpoint(const Fingerprint& dataFingerprint) {
      requireUsable();
      if (!dirty_) return;
      file_.sync();
      writeHeader(false, dataFingerprint);
      file_.sync();
      dirty_ = false;
    }

    SearchResult search(Key key) const {
      requireUsable();
      SearchResult result;
      PageId id = root_;
      for (std::size_t guard = 0; guard <= pageCount_; ++guard) {
        const DiskNode node = readNode(id);
        ++result.pageAccesses;
        if (node.leaf) {
          const std::size_t pos = lowerBound(node.entries, key);
          if (pos < node.entries.size() && node.entries[pos].key == key) {
            result.found = true;
            result.rowId = node.entries[pos].rowId;
          }
          return result;
        }
        const std::size_t child = childIndex(node, key);
        if (child >= node.children.size()) throw corrupt("hijo fuera de rango");
        id = node.children[child];
      }
      throw corrupt("ciclo al descender");
    }

    bool contains(Key key) const { return search(key).found; }

    // Un descenso hasta la hoja inicial y recorrido por la cadena de hojas.
    template <typename Visitor>
    RangeScanStats scanRange(std::optional<Key> low, bool lowInclusive,
                             std::optional<Key> high, bool highInclusive,
                             Visitor&& visit) const {
      requireUsable();
      RangeScanStats stats;
      DiskNode node = readNode(root_);
      ++stats.pageAccesses;
      for (std::size_t guard = 0; !node.leaf; ++guard) {
        if (guard > pageCount_) throw corrupt("ciclo al descender");
        const std::size_t child = low ? childIndex(node, *low) : 0;
        if (child >= node.children.size()) throw corrupt("hijo fuera de rango");
        node = readNode(node.children[child]);
        ++stats.pageAccesses;
      }

      std::size_t position = low ? lowerBound(node.entries, *low) : 0;
      if (low && !lowInclusive && position < node.entries.size() &&
          node.entries[position].key == *low) {
        ++position;
      }

      std::size_t hops = 0;
      while (true) {
        for (; position < node.entries.size(); ++position) {
          const Entry& entry = node.entries[position];
          if (high && (entry.key > *high || (entry.key == *high && !highInclusive))) {
            return stats;
          }
          visit(entry.key, entry.rowId);
          ++stats.entries;
        }
        if (node.next == 0) break;
        if (++hops > pageCount_) throw corrupt("ciclo en la cadena de hojas");
        node = readNode(node.next);
        ++stats.pageAccesses;
        position = 0;
      }
      return stats;
    }

    std::vector<Entry> range(Key low, Key high) const {
      std::vector<Entry> out;
      scanRange(low, true, high, true,
                [&](Key key, RowID rowId) { out.push_back(Entry{key, rowId}); });
      return out;
    }

    // Recorre TODAS las paginas y verifica las invariantes del B+Tree. Nunca lanza.
    bool validate() const {
      if (!loaded_) return false;
      try {
        std::vector<bool> seen(pageCount_, false);
        std::vector<PageId> leaves;
        std::vector<PageId> nexts;
        std::size_t leafDepth = 0;
        std::size_t count = 0;
        if (!validateNode(root_, std::nullopt, std::nullopt, 1, leafDepth, count, true, seen,
                          leaves, nexts)) {
          return false;
        }
        if (count != size_ || leafDepth != height_) return false;
        for (std::size_t i = 0; i < leaves.size(); ++i) {
          const PageId expected = i + 1 < leaves.size() ? leaves[i + 1] : 0;
          if (nexts[i] != expected) return false;
        }
        return true;
      } catch (const std::exception&) {
        return false;
      }
    }

    // Falso si la clave ya existe. Todo cambio se prepara en memoria y se escribe al final.
    bool insert(Key key, RowID rowId) {
      requireUsable();

      struct Frame {
        PageId id;
        DiskNode node;
        std::size_t child;
      };
      std::vector<Frame> path;

      PageId pid = root_;
      DiskNode node = readNode(pid);
      while (!node.leaf) {
        const std::size_t child = childIndex(node, key);
        if (child >= node.children.size()) throw corrupt("hijo fuera de rango");
        const PageId nextId = node.children[child];
        path.push_back(Frame{pid, std::move(node), child});
        if (path.size() > pageCount_) throw corrupt("ciclo al descender");
        pid = nextId;
        node = readNode(pid);
      }

      const std::size_t position = lowerBound(node.entries, key);
      if (position < node.entries.size() && node.entries[position].key == key) {
        return false;                       // duplicada: no se toca nada ni se ensucia el archivo
      }

      ensureDirty();                        // primera modificacion desde la ultima carga limpia
      node.entries.insert(node.entries.begin() + static_cast<std::ptrdiff_t>(position),
                          Entry{key, rowId});

      std::vector<std::pair<PageId, DiskNode>> writes;
      PageId nextPage = static_cast<PageId>(pageCount_);
      PageId newRoot = root_;
      std::size_t newHeight = height_;
      std::size_t splits = 0;

      if (node.entries.size() <= maxKeys()) {
        writes.emplace_back(pid, std::move(node));
      } else {
        // Hoja con 2t entradas -> t y t. El separador se COPIA al padre.
        DiskNode right;
        right.leaf = true;
        const std::size_t middle = node.entries.size() / 2;
        right.entries.assign(node.entries.begin() + static_cast<std::ptrdiff_t>(middle),
                             node.entries.end());
        node.entries.erase(node.entries.begin() + static_cast<std::ptrdiff_t>(middle),
                           node.entries.end());
        const PageId rightId = nextPage++;
        right.next = node.next;
        node.next = rightId;
        Key promoted = right.entries.front().key;
        PageId leftPage = pid;
        PageId rightPage = rightId;
        writes.emplace_back(pid, std::move(node));
        writes.emplace_back(rightId, std::move(right));
        ++splits;

        while (true) {
          if (path.empty()) {                         // se divide la raiz: crece el arbol
            DiskNode rootNode;
            rootNode.leaf = false;
            rootNode.keys.push_back(promoted);
            rootNode.children.push_back(leftPage);
            rootNode.children.push_back(rightPage);
            newRoot = nextPage++;
            writes.emplace_back(newRoot, std::move(rootNode));
            ++newHeight;
            break;
          }
          Frame frame = std::move(path.back());
          path.pop_back();
          const PageId frameId = frame.id;
          frame.node.keys.insert(
              frame.node.keys.begin() + static_cast<std::ptrdiff_t>(frame.child), promoted);
          frame.node.children.insert(
              frame.node.children.begin() + static_cast<std::ptrdiff_t>(frame.child) + 1,
              rightPage);
          if (frame.node.keys.size() <= maxKeys()) {
            writes.emplace_back(frameId, std::move(frame.node));
            break;
          }
          // Interno con 2t claves -> t y t-1, y la clave del medio SUBE.
          DiskNode upRight;
          upRight.leaf = false;
          const std::size_t mid = frame.node.keys.size() / 2;
          const Key up = frame.node.keys[mid];
          upRight.keys.assign(frame.node.keys.begin() + static_cast<std::ptrdiff_t>(mid) + 1,
                              frame.node.keys.end());
          upRight.children.assign(
              frame.node.children.begin() + static_cast<std::ptrdiff_t>(mid) + 1,
              frame.node.children.end());
          frame.node.keys.resize(mid);
          frame.node.children.resize(mid + 1);
          const PageId upRightId = nextPage++;
          writes.emplace_back(frameId, std::move(frame.node));
          writes.emplace_back(upRightId, std::move(upRight));
          ++splits;
          promoted = up;
          leftPage = frameId;
          rightPage = upRightId;
        }
      }

      try {
        for (const auto& w : writes) writeNode(w.first, w.second);
      } catch (...) {
        failed_ = true;                     // indice a medias: se descarta al reiniciar
        throw;
      }
      root_ = newRoot;
      height_ = newHeight;
      pageCount_ = nextPage;
      ++size_;
      splitCount_ += splits;
      return true;
    }

  private:
    using Bound = std::optional<Key>;

    static constexpr char kMagic[8] = {'B', 'P', 'I', 'D', 'X', '0', '0', '1'};
    static constexpr std::uint32_t kVersion = 1;
    static constexpr std::uint8_t kTypeLeaf = 1;
    static constexpr std::uint8_t kTypeInternal = 2;

    static std::runtime_error corrupt(const std::string& what) {
      return std::runtime_error("DiskBPlusTree: indice corrupto (" + what + ")");
    }

    void requireUsable() const {
      if (!loaded_) throw std::logic_error("DiskBPlusTree: indice no cargado");
      if (failed_) {
        throw std::runtime_error("DiskBPlusTree: indice danado por un error previo; reinicie");
      }
    }

    static std::size_t lowerBound(const std::vector<Entry>& entries, Key key) {
      const auto it = std::lower_bound(entries.begin(), entries.end(), key,
                                       [](const Entry& e, Key k) { return e.key < k; });
      return static_cast<std::size_t>(it - entries.begin());
    }

    // Hijo donde buscar 'key': cantidad de separadores <= key.
    static std::size_t childIndex(const DiskNode& node, Key key) {
      return static_cast<std::size_t>(
          std::upper_bound(node.keys.begin(), node.keys.end(), key) - node.keys.begin());
    }

    DiskNode readNode(PageId id) const {
      if (id == 0 || id >= pageCount_) {
        throw corrupt("pagina " + std::to_string(id) + " fuera de rango");
      }
      std::array<std::uint8_t, kPageSize> page{};
      if (!file_.readPage(id, page.data())) {
        throw corrupt("pagina " + std::to_string(id) + " truncada");
      }
      return decodeNode(page.data(), id);
    }

    void writeNode(PageId id, const DiskNode& node) {
      std::array<std::uint8_t, kPageSize> page{};
      encodeNode(node, page.data());
      file_.writePage(id, page.data());
    }

    static void encodeNode(const DiskNode& node, std::uint8_t* page) {
      using namespace disk_detail;
      std::memset(page, 0, kPageSize);
      const std::size_t count = node.keyCount();
      page[4] = node.leaf ? kTypeLeaf : kTypeInternal;
      put16(page + 6, static_cast<std::uint16_t>(count));
      put32(page + 8, node.next);
      if (node.leaf) {
        if (count > kLeafCapacity) throw std::logic_error("DiskBPlusTree: hoja desbordada");
        for (std::size_t i = 0; i < count; ++i) {
          put64(page + kPageHeader + 16 * i, static_cast<std::uint64_t>(node.entries[i].key));
          put64(page + kPageHeader + 16 * i + 8, node.entries[i].rowId);
        }
      } else {
        if (count > kInternalCapacity || node.children.size() != count + 1) {
          throw std::logic_error("DiskBPlusTree: nodo interno invalido");
        }
        for (std::size_t i = 0; i < count; ++i) {
          put64(page + kPageHeader + 8 * i, static_cast<std::uint64_t>(node.keys[i]));
        }
        for (std::size_t j = 0; j <= count; ++j) {
          put32(page + kChildrenOffset + 4 * j, node.children[j]);
        }
      }
      put32(page, checksum(page + 4, kPageSize - 4));
    }

    static DiskNode decodeNode(const std::uint8_t* page, PageId id) {
      using namespace disk_detail;
      if (get32(page) != checksum(page + 4, kPageSize - 4)) {
        throw corrupt("checksum invalido en la pagina " + std::to_string(id));
      }
      DiskNode node;
      const std::size_t count = get16(page + 6);
      node.next = get32(page + 8);
      if (page[4] == kTypeLeaf) {
        if (count > kLeafCapacity) throw corrupt("hoja con demasiadas entradas");
        node.leaf = true;
        node.entries.resize(count);
        for (std::size_t i = 0; i < count; ++i) {
          node.entries[i].key = static_cast<Key>(get64(page + kPageHeader + 16 * i));
          node.entries[i].rowId = get64(page + kPageHeader + 16 * i + 8);
        }
      } else if (page[4] == kTypeInternal) {
        if (count > kInternalCapacity) throw corrupt("nodo interno con demasiadas claves");
        node.leaf = false;
        node.keys.resize(count);
        node.children.resize(count + 1);
        for (std::size_t i = 0; i < count; ++i) {
          node.keys[i] = static_cast<Key>(get64(page + kPageHeader + 8 * i));
        }
        for (std::size_t j = 0; j <= count; ++j) {
          node.children[j] = get32(page + kChildrenOffset + 4 * j);
        }
      } else {
        throw corrupt("tipo de pagina desconocido");
      }
      return node;
    }

    void writeHeader(bool dirtyFlag, const Fingerprint& fp) {
      using namespace disk_detail;
      std::array<std::uint8_t, kPageSize> page{};
      std::uint8_t* p = page.data();
      std::memcpy(p + 4, kMagic, 8);
      put32(p + 12, kVersion);
      put32(p + 16, static_cast<std::uint32_t>(kPageSize));
      put32(p + 20, static_cast<std::uint32_t>(t_));
      put32(p + 24, root_);
      put32(p + 28, static_cast<std::uint32_t>(pageCount_));
      put64(p + 32, static_cast<std::uint64_t>(size_));
      put32(p + 40, static_cast<std::uint32_t>(height_));
      put32(p + 44, dirtyFlag ? 1U : 0U);
      put64(p + 48, fp.dataSize);
      put64(p + 56, static_cast<std::uint64_t>(fp.dataMtimeNs));
      put32(p, checksum(p + 4, kPageSize - 4));
      file_.writePage(0, p);
    }

    // Antes de la primera modificacion: la cabecera en disco pasa a "sucio" (con fsync),
    // de modo que una caida a mitad de camino obligue a reconstruir.
    void ensureDirty() {
      if (dirty_) return;
      writeHeader(true, Fingerprint{});
      file_.sync();
      dirty_ = true;
    }

    bool validateNode(PageId id, Bound low, Bound high, std::size_t depth,
                      std::size_t& leafDepth, std::size_t& count, bool isRoot,
                      std::vector<bool>& seen, std::vector<PageId>& leaves,
                      std::vector<PageId>& nexts) const {
      if (id == 0 || id >= pageCount_ || seen[id]) return false;
      seen[id] = true;
      const DiskNode node = readNode(id);
      const std::size_t n = node.keyCount();
      if (n > maxKeys()) return false;
      if (!isRoot && n < minKeys()) return false;
      if (!node.leaf && n == 0) return false;

      for (std::size_t i = 0; i < n; ++i) {
        const Key k = node.keyAt(i);
        if (i > 0 && !(node.keyAt(i - 1) < k)) return false;
        if (low && k < *low) return false;
        if (high && !(k < *high)) return false;
      }

      if (node.leaf) {
        count += n;
        leaves.push_back(id);
        nexts.push_back(node.next);
        if (leafDepth == 0) leafDepth = depth;
        return leafDepth == depth;
      }
      for (std::size_t i = 0; i < node.children.size(); ++i) {
        const Bound childLow = i == 0 ? low : Bound{node.keys[i - 1]};
        const Bound childHigh = i == n ? high : Bound{node.keys[i]};
        if (!validateNode(node.children[i], childLow, childHigh, depth + 1, leafDepth, count,
                          false, seen, leaves, nexts)) {
          return false;
        }
      }
      return true;
    }

    std::size_t t_;
    std::string path_;
    PagedFile file_;
    PageId root_{0};
    std::size_t pageCount_{0};
    std::size_t height_{0};
    std::size_t size_{0};
    std::size_t splitCount_{0};
    bool loaded_{false};
    bool dirty_{false};     // la cabecera en disco esta marcada como sucia
    bool failed_{false};
};

}  // namespace db::index

#endif // DISKBPLUSTREE_H