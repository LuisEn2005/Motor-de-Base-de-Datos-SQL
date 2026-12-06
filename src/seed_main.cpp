#include "semantic_analyzer/catalog.h"
#include "storage/RecordManager.hpp"
#include "storage/TableScanner.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

constexpr std::uint64_t kSeed = 20261203ULL;
constexpr std::size_t kEstudiantesRows = 1200;
constexpr std::size_t kCursosRows = 1000;
constexpr std::size_t kMatriculasRows = 1500;

bool matchesSchema(const storage::Tuple& tuple,
                   const sem::TableInfo& table,
                   std::string& error)
{
  if (tuple.size() != table.columns.size()) {
    error = "Numero de columnas incorrecto en " + table.name;
    return false;
  }
  for (std::size_t i = 0; i < table.columns.size(); ++i) {
    const auto expected = table.columns[i].type;
    const auto& val = tuple[i];
    bool ok = false;
    switch (expected) {
    case sem::DataType::INT:
      ok = std::holds_alternative<std::int64_t>(val);
      break;
    case sem::DataType::FLOAT:
      ok = std::holds_alternative<double>(val);
      break;
    case sem::DataType::VARCHAR:
      ok = std::holds_alternative<std::string>(val);
      break;
    case sem::DataType::BOOLEAN:
      ok = std::holds_alternative<bool>(val);
      break;
    case sem::DataType::UNKNOWN:
      ok = false;
      break;
    }
    if (!ok) {
      error = "Tipo incompatible en " + table.name + "." + table.columns[i].name;
      return false;
    }
  }
  return true;
}

std::vector<storage::Tuple> buildEstudiantes(std::size_t count, std::mt19937_64& rng)
{
  static const std::array<const char*, 8> kNombres = {
    "Ana", "Luis", "Maria", "Carlos", "Lucia", "Jorge", "Elena", "Diego"};
  static const std::array<const char*, 8> kApellidos = {
    "Quispe", "Torres", "Mendoza", "Flores", "Rojas", "Castro", "Vargas", "Silva"};
  static const std::array<const char*, 5> kCarreras = {
    "Ciencia de la Computacion",
    "Ingenieria de Software",
    "Ingenieria de Sistemas",
    "Ciencia de Datos",
    "Matematica Aplicada"};

  std::uniform_int_distribution<std::size_t> nameDist(0, kNombres.size() - 1);
  std::uniform_int_distribution<std::size_t> lastDist(0, kApellidos.size() - 1);
  std::uniform_int_distribution<std::size_t> careerDist(0, kCarreras.size() - 1);
  std::uniform_int_distribution<std::int64_t> ageDist(16, 35);
  std::uniform_int_distribution<int> avgDist(500, 2000);
  std::uniform_int_distribution<int> boolDist(0, 1);

  std::vector<storage::Tuple> rows;
  rows.reserve(count);

  // Casos limite deterministicos: enteros > 2^53, INT64_MAX/MIN, UTF-8,
  // cadenas con ';' y vacias, FLOAT extremos y las 4 combinaciones de BOOLEAN.
  rows.push_back({std::int64_t{1},
                  std::int64_t{9007199254740992LL},  // 2^53
                  std::string{"Ana Maria Quispe"},
                  std::int64_t{18},
                  std::string{"Ciencia de la Computacion"},
                  18.75,
                  true,
                  true});
  rows.push_back({std::int64_t{2},
                  std::int64_t{9007199254740993LL},  // 2^53 + 1
                  std::string{"Luis; Perez"},
                  std::int64_t{17},
                  std::string{"Ingenieria de Software"},
                  0.0,
                  false,
                  true});
  rows.push_back({std::int64_t{3},
                  std::int64_t{9007199254740994LL},  // 2^53 + 2
                  std::string{"María José Ñañez"},
                  std::int64_t{25},
                  std::string{"Sistemas; Redes"},
                  20.0,
                  true,
                  false});
  rows.push_back({std::int64_t{4},
                  std::numeric_limits<std::int64_t>::max(),
                  std::string{},
                  std::int64_t{30},
                  std::string{"Matematica Aplicada"},
                  13.375,
                  false,
                  false});
  rows.push_back({std::int64_t{5},
                  std::numeric_limits<std::int64_t>::min(),
                  std::string(120, 'A'),
                  std::int64_t{19},
                  std::string{"Inteligencia Artificial"},
                  10.5,
                  true,
                  true});

  for (std::size_t i = rows.size() + 1; i <= count; ++i) {
    const auto id = static_cast<std::int64_t>(i);
    const auto codigo = std::int64_t{20260000} + id;
    const std::string nombre = std::string(kNombres[nameDist(rng)]) + " " +
                               kApellidos[lastDist(rng)] + " #" +
                               std::to_string(i);
    const auto edad = ageDist(rng);
    const std::string carrera = kCarreras[careerDist(rng)];
    const double promedio = static_cast<double>(avgDist(rng)) / 100.0;
    const bool activo = (boolDist(rng) == 1);
    const bool becado = (boolDist(rng) == 1);

    rows.push_back({id, codigo, nombre, edad, carrera, promedio, activo, becado});
  }
  return rows;
}

std::vector<storage::Tuple> buildCursos(std::size_t count, std::mt19937_64& rng)
{
  static const std::array<const char*, 6> kAreas = {
    "Algoritmos", "Bases de Datos", "Redes", "Sistemas Operativos",
    "Compiladores", "Arquitectura"};

  std::uniform_int_distribution<std::size_t> areaDist(0, kAreas.size() - 1);
  std::uniform_int_distribution<std::int64_t> credDist(1, 6);
  std::uniform_int_distribution<int> costDist(10000, 250000);
  std::uniform_int_distribution<int> boolDist(0, 1);

  std::vector<storage::Tuple> rows;
  rows.reserve(count);

  rows.push_back({std::int64_t{101},
                  std::string{"Algoritmos y Estructuras de Datos"},
                  std::int64_t{4},
                  0.0,
                  true,
                  false});
  rows.push_back({std::int64_t{102},
                  std::string{"Bases de Datos; SQL"},
                  std::int64_t{5},
                  1499.95,
                  true,
                  true});
  rows.push_back({std::int64_t{103},
                  std::string{"Compiladores LL(1)"},
                  std::int64_t{4},
                  875.125,
                  false,
                  false});
  rows.push_back({std::int64_t{104},
                  std::string{},
                  std::int64_t{1},
                  9999.99,
                  false,
                  true});

  for (std::size_t i = rows.size(); i < count; ++i) {
    const auto codigo = static_cast<std::int64_t>(101 + i);
    const std::string titulo =
      std::string(kAreas[areaDist(rng)]) + " " + std::to_string(codigo);
    const auto creditos = credDist(rng);
    const double costo = static_cast<double>(costDist(rng)) / 100.0;
    const bool vigente = (boolDist(rng) == 1);
    const bool electivo = (boolDist(rng) == 1);

    rows.push_back({codigo, titulo, creditos, costo, vigente, electivo});
  }
  return rows;
}

std::vector<storage::Tuple> buildMatriculas(std::size_t count,
                                          std::size_t estudiantesCount,
                                          std::size_t cursosCount,
                                          std::mt19937_64& rng)
{
  static const std::array<const char*, 4> kSemestres = {
    "2025-1", "2025-2", "2026-1", "2026-2"};

  std::uniform_int_distribution<std::int64_t> estDist(
    1, static_cast<std::int64_t>(estudiantesCount));
  std::uniform_int_distribution<std::int64_t> curDist(
    101, static_cast<std::int64_t>(100 + cursosCount));
  std::uniform_int_distribution<int> notaDist(0, 2000);
  std::uniform_int_distribution<std::size_t> semDist(0, kSemestres.size() - 1);
  std::uniform_int_distribution<int> boolDist(0, 1);

  std::vector<storage::Tuple> rows;
  rows.reserve(count);

  rows.push_back({std::int64_t{1}, std::int64_t{1}, std::int64_t{101}, 20.0,
                  std::string{"2026-2"}, true, false});
  rows.push_back({std::int64_t{2}, std::int64_t{2}, std::int64_t{102}, 0.0,
                  std::string{"2026-1"}, false, false});
  rows.push_back({std::int64_t{3}, std::int64_t{3}, std::int64_t{103}, 10.5,
                  std::string{"2025-2"}, false, true});
  rows.push_back({std::int64_t{4}, std::int64_t{4}, std::int64_t{104}, 14.25,
                  std::string{}, true, true});

  for (std::size_t i = rows.size() + 1; i <= count; ++i) {
    const auto id = static_cast<std::int64_t>(i);
    const auto idEst = estDist(rng);
    const auto codCur = curDist(rng);
    const double nota = static_cast<double>(notaDist(rng)) / 100.0;
    const std::string semestre = kSemestres[semDist(rng)];
    const bool aprobado = nota >= 10.5;
    const bool convalidado = (boolDist(rng) == 1) && aprobado;

    rows.push_back({id, idEst, codCur, nota, semestre, aprobado, convalidado});
  }
  return rows;
}

void writeAndVerifyTable(const sem::TableInfo& table,
                         const std::vector<storage::Tuple>& rows)
{
  const std::filesystem::path target(table.storage);
  if (target.has_parent_path()) {
    std::filesystem::create_directories(target.parent_path());
  }
  std::filesystem::remove(target);

  {
    storage::RecordManager manager(table.storage);
    std::string schemaErr;
    for (const auto& tuple : rows) {
      if (!matchesSchema(tuple, table, schemaErr)) {
        throw std::runtime_error(schemaErr);
      }
      manager.insert(tuple);
    }
  }

  storage::TableScanner scanner(table.storage);
  storage::Record rec;
  std::size_t verified = 0;
  while (scanner.next(rec)) {
    if (verified >= rows.size() || !(rec.tuple == rows[verified])) {
      throw std::runtime_error("Verificacion fallida al releer " + table.storage);
    }
    ++verified;
  }
  if (verified != rows.size()) {
    throw std::runtime_error("Conteo inconsistente en " + table.storage);
  }

  std::cout << table.name << ": " << verified << " filas, "
            << scanner.pageCount() << " paginas -> " << table.storage << '\n';
}

}  // namespace

int main(int argc, char* argv[])
{
  std::string catalogPath = "data/catalog.csv";
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--catalog" && i + 1 < argc) {
      catalogPath = argv[++i];
    } else if (arg == "--help" || arg == "-h") {
      std::cout << "Uso: " << argv[0] << " [--catalog data/catalog.csv]\n";
      return 0;
    } else {
      std::cerr << "Argumento no reconocido: " << arg << '\n';
      return 1;
    }
  }

  try {
    sem::CatalogManager catalog;
    std::string error;
    if (!catalog.loadFromFile(catalogPath, error)) {
      std::cerr << "Error cargando catalogo (" << catalogPath << "): " << error
                << '\n';
      return 1;
    }

    const sem::TableInfo* estInfo = catalog.findTable("estudiantes");
    const sem::TableInfo* curInfo = catalog.findTable("cursos");
    const sem::TableInfo* matInfo = catalog.findTable("matriculas");
    if (!estInfo || !curInfo || !matInfo) {
      std::cerr << "El catalogo debe definir estudiantes, cursos y matriculas.\n";
      return 1;
    }

    std::mt19937_64 rng(kSeed);
    const auto estudiantes = buildEstudiantes(kEstudiantesRows, rng);
    const auto cursos = buildCursos(kCursosRows, rng);
    const auto matriculas =
      buildMatriculas(kMatriculasRows, kEstudiantesRows, kCursosRows, rng);

    writeAndVerifyTable(*estInfo, estudiantes);
    writeAndVerifyTable(*curInfo, cursos);
    writeAndVerifyTable(*matInfo, matriculas);
  } catch (const std::exception& ex) {
    std::cerr << "db_seed error: " << ex.what() << '\n';
    return 1;
  }

  return 0;
}
