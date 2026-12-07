#include "benchmark/ScanBenchmark.hpp"
#include "demo/DemoEngine.hpp"
#include "execution_engine/SQLEngine.hpp"
#include "semantic_analyzer/catalog.h"
#include "storage/RecordManager.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void showMenu()
{
  std::cout << "\n=== MOTOR DE BASE DE DATOS — FASE 2 ===\n"
            << "1. Carga e insercion masiva\n"
            << "2. Mostrar splits y estructura del B-Tree\n"
            << "3. Comparar Index Scan vs Full Table Scan\n"
            << "4. Modo SQL interactivo\n"
            << "5. Salir\n"
            << "========================================\n"
            << "Seleccione una opcion: ";
}

std::size_t readPositive(const std::string& prompt)
{
  std::cout << prompt;
  std::size_t value = 0;
  if (!(std::cin >> value) || value == 0) {
    std::cin.clear();
    std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    throw std::invalid_argument("se esperaba un entero positivo");
  }
  return value;
}

void printMetric(const char* name, const db::benchmark::ScanMetrics& metric)
{
  std::cout << std::left << std::setw(20) << name << std::right
            << std::setw(14) << db::benchmark::milliseconds(metric.elapsed)
            << std::setw(16) << metric.pageAccesses
            << std::setw(14) << metric.found << '\n';
}

// ── Imprime una tabla de resultados de forma alineada ──────────
// Siempre muestra el encabezado (aun con 0 filas), el total de filas y el tiempo.
void printQueryResult(const db::sql::QueryResult& res)
{
  std::vector<std::size_t> widths(res.columnNames.size(), 0);
  for (std::size_t i = 0; i < res.columnNames.size(); ++i)
    widths[i] = res.columnNames[i].size();
  for (const auto& row : res.rows)
    for (std::size_t i = 0; i < row.columns.size() && i < widths.size(); ++i)
      widths[i] = std::max(widths[i], row.columns[i].second.size());

  auto printSep = [&]() {
    std::cout << '+';
    for (auto w : widths) std::cout << std::string(w + 2, '-') << '+';
    std::cout << '\n';
  };

  printSep();
  std::cout << '|';
  for (std::size_t i = 0; i < res.columnNames.size(); ++i)
    std::cout << ' ' << std::left << std::setw(static_cast<int>(widths[i]))
              << res.columnNames[i] << " |";
  std::cout << '\n';
  printSep();

  for (const auto& row : res.rows) {
    std::cout << '|';
    for (std::size_t i = 0; i < row.columns.size(); ++i)
      std::cout << ' ' << std::left << std::setw(static_cast<int>(widths[i]))
                << row.columns[i].second << " |";
    std::cout << '\n';
  }
  printSep();
  std::cout << res.rows.size() << " fila(s)";
  if (!res.executionPlan.empty()) {
    std::cout << " — Plan: " << res.executionPlan
              << " | I/O: " << res.pageAccesses << " pag";
  }
  std::cout << " | Tiempo: " << std::fixed << std::setprecision(3)
            << res.elapsedMs << " ms\n";
}

// true si 'sql' ya contiene una sentencia completa: termina en ';' y ese ';'
// no esta dentro de comillas (en 'a;b' el ';' no termina la consulta).
bool endsStatement(const std::string& sql)
{
  const auto last = sql.find_last_not_of(" \t\r\n");
  if (last == std::string::npos || sql[last] != ';') return false;
  std::size_t quotes = 0;
  for (std::size_t i = 0; i < last; ++i) if (sql[i] == '\'') ++quotes;
  return quotes % 2 == 0;
}

// ── Modo SQL interactivo ───────────────────────────────────────
// Consulta las MISMAS tablas en disco que db_server (data/tables/<tabla>.dat,
// generadas con ./db_seed); no depende de la carga en memoria del menu.
void runSQLMode()
{
  sem::CatalogManager catalog;
  std::string catError;
  if (!catalog.loadFromFile("data/catalog.csv", catError)) {
    std::cout << "No se pudo cargar data/catalog.csv: " << catError << '\n';
    return;
  }

  std::vector<std::string> names = catalog.tableNames();
  std::sort(names.begin(), names.end());
  std::string available, missing;
  for (const auto& name : names) {
    const sem::TableInfo* table = catalog.findTable(name);
    if (table != nullptr && std::filesystem::exists(table->storage)) {
      available += (available.empty() ? "" : ", ") + name;
    } else {
      missing += (missing.empty() ? "" : ", ") + name;
    }
  }
  if (available.empty()) {
    std::cout << "No hay archivos de datos en data/tables/. Ejecute primero ./db_seed.\n";
    return;
  }

  const db::sql::SQLEngine engine(std::move(catalog));

  std::cout << "\n=== SQL Server — modo interactivo (tablas en disco) ===\n"
            << "Tablas con datos: " << available << '\n';
  if (!missing.empty())
    std::cout << "Sin archivo de datos (daran error de Ejecucion): " << missing << '\n';
  std::cout << "Todas las consultas usan Full Table Scan sobre disco.\n"
            << "Termine cada consulta con ';' (o con una linea vacia).\n"
            << "Escriba 'exit' para volver al menu principal.\n\n";

  std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');

  while (true) {
    std::cout << "sql> " << std::flush;
    std::string line, sql;
    while (std::getline(std::cin, line)) {
      if (line == "exit") return;
      if (line.empty()) break;
      sql += line + " ";
      if (endsStatement(sql)) break;
      std::cout << "...> " << std::flush;
    }
    if (!sql.empty()) {
      const auto resp = engine.query(sql);
      if (resp.ok) {
        printQueryResult(resp.result);
      } else {
        std::cout << "[Error " << resp.stage << "] " << resp.errorMsg << '\n';
      }
    }
    // Fin de entrada (Ctrl+D / pipe cerrado): salir en vez de repetir "sql>" sin fin.
    if (!std::cin) return;
  }
}

}  // namespace

int main()
{
  db::demo::DemoEngine demo;
  bool running = true;
  while (running) {
    showMenu();
    int option = 0;
    if (!(std::cin >> option)) {
      std::cout << "\nEntrada finalizada.\n";
      break;
    }

    try {
      switch (option) {
      case 1: {
        const auto count = readPositive("Cantidad de registros: ");
        const auto degree = readPositive("Grado minimo t (>= 2): ");
        const auto tuples = db::demo::DemoEngine::makeWorkload(count);
        const auto summary = demo.load(tuples, degree, 256);
        std::cout << "\n[Carga completada]\n"
                  << "Tuplas insertadas: " << summary.load.inserted << '\n'
                  << "Tuplas rechazadas: " << summary.load.rejected << '\n'
                  << "Paginas de datos: " << summary.pages << '\n'
                  << "Altura del B-Tree: " << summary.height << '\n'
                  << "Splits: " << summary.splits << '\n'
                  << "Tiempo: " << std::fixed << std::setprecision(3)
                  << db::benchmark::milliseconds(summary.load.elapsed)
                  << " ms\n";
        break;
      }
      case 2:
        std::cout << '\n' << demo.splitReport() << demo.treeReport();
        break;
      case 3: {
        const auto queries = readPositive("Cantidad de consultas: ");
        const auto result = demo.benchmarkScans(queries);
        std::cout << '\n' << std::left << std::setw(20) << "Metodo" << std::right
                  << std::setw(14) << "Tiempo (ms)" << std::setw(16)
                  << "Paginas I/O" << std::setw(14) << "Encontrados" << '\n';
        printMetric("Index Scan", result.indexScan);
        printMetric("Full Table Scan", result.fullTableScan);
        break;
      }
      case 4:
        runSQLMode();
        break;
      case 5:
        running = false;
        break;
      default:
        std::cout << "Opcion no valida.\n";
      }
    } catch (const std::exception& error) {
      std::cout << "Error: " << error.what() << '\n';
    }
  }
  return 0;
}
