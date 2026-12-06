#include "catalog.h"
#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <iostream>

namespace sem {

  namespace {

    std::string trimAscii(const std::string& value) {
      std::size_t start = 0;
      while (start < value.size() &&
             std::isspace(static_cast<unsigned char>(value[start]))) {
        ++start;
      }
      std::size_t end = value.size();
      while (end > start &&
             std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
      }
      return value.substr(start, end - start);
    }

    std::vector<std::string> splitCsvLine(const std::string& line) {
      std::vector<std::string> fields;
      std::size_t start = 0;
      while (true) {
        const auto pos = line.find(',', start);
        if (pos == std::string::npos) {
          fields.push_back(trimAscii(line.substr(start)));
          break;
        }
        fields.push_back(trimAscii(line.substr(start, pos - start)));
        start = pos + 1;
      }
      return fields;
    }

    bool parsePrimaryKeyFlag(const std::string& raw, bool& out) {
      std::string low = raw;
      for (char& c : low) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (low == "true" || low == "1") {
        out = true;
        return true;
      }
      if (low == "false" || low == "0") {
        out = false;
        return true;
      }
      return false;
    }

  }  // namespace

  bool CatalogManager::addTable(const std::string& name, const std::string& storage, std::string& error) {
    if (name.empty() || storage.empty()) {
      error = "Nombre de tabla o ruta de almacenamiento vacio";
      return false;
    }
    if (tables.find(name) != tables.end()) {
      error = "La tabla ya existe: " + name;
      return false;
    }
    TableInfo t;
    t.name = name;
    t.storage = storage;
    tables[name] = t;
    return true;
  }

  bool CatalogManager::addColumn(const std::string& table, const std::string& name, DataType type,
      bool primaryKey, bool nullable, std::string& error) {
    if (name.empty()) {
      error = "Nombre de columna vacio en tabla " + table;
      return false;
    }
    if (type == DataType::UNKNOWN) {
      error = "Tipo de dato UNKNOWN no permitido en " + table + "." + name;
      return false;
    }
    auto it = tables.find(table);
    if (it == tables.end()) {
      error = "Tabla no encontrada: " + table;
      return false;
    }

    TableInfo& tInfo = it->second;
    if (tInfo.columnIndex.find(name) != tInfo.columnIndex.end()) {
      error = "La columna " + name + " ya existe en la tabla " + table;
      return false;
    }

    ColumnInfo cInfo;
    cInfo.name = name;
    cInfo.table = table;
    cInfo.type = type;
    cInfo.primaryKey = primaryKey;
    cInfo.nullable = nullable;
    cInfo.ordinal = static_cast<int>(tInfo.columns.size());

    tInfo.columnIndex[name] = tInfo.columns.size();
    tInfo.columns.push_back(cInfo);

    return true;
  }

  bool CatalogManager::loadFromFile(const std::string& path, std::string& error,
      const std::string& tablesDir) {
    std::ifstream file(path);
    if (!file.is_open()) {
      error = "No se pudo abrir el archivo: " + path;
      return false;
    }

    std::stringstream buffer;
    buffer << file.rdbuf();
    return loadFromString(buffer.str(), error, tablesDir);
  }

  bool CatalogManager::loadFromString(const std::string& text, std::string& error,
      const std::string& tablesDir) {
    std::istringstream file(text);
    std::string line;
    bool isFirstLine = true;
    std::size_t lineNumber = 0;

    while (std::getline(file, line)) {
      ++lineNumber;
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (trimAscii(line).empty()) continue;

      const auto fields = splitCsvLine(line);
      if (fields.size() != 4) {
        error = "Catalogo corrupto en linea " + std::to_string(lineNumber) +
                ": se esperaban 4 columnas";
        return false;
      }

      if (isFirstLine) {
        isFirstLine = false;
        continue;
      }

      const std::string& tName = fields[0];
      const std::string& cName = fields[1];
      const std::string& typeStr = fields[2];
      const std::string& pkStr = fields[3];

      if (tName.empty() || cName.empty() || typeStr.empty() || pkStr.empty()) {
        error = "Catalogo corrupto en linea " + std::to_string(lineNumber) +
                ": campos vacios";
        return false;
      }

      auto dtypeOpt = parseDataType(typeStr);
      if (!dtypeOpt) {
        error = "Tipo de dato desconocido '" + typeStr + "' en linea " +
                std::to_string(lineNumber);
        return false;
      }

      bool isPk = false;
      if (!parsePrimaryKeyFlag(pkStr, isPk)) {
        error = "Valor invalido para is_primary_key '" + pkStr + "' en linea " +
                std::to_string(lineNumber);
        return false;
      }

      if (tables.find(tName) == tables.end()) {
        if (!addTable(tName, tablesDir + "/" + tName + ".dat", error)) {
          return false;
        }
      }

      if (!addColumn(tName, cName, *dtypeOpt, isPk, !isPk, error)) {
        return false;
      }
    }
    return true;
  }

  std::vector<std::string> CatalogManager::tableNames() const {
    std::vector<std::string> names;
    for (const auto& kv : tables) names.push_back(kv.first);
    std::sort(names.begin(), names.end());
    return names;
  }

  const TableInfo* CatalogManager::findTable(const std::string& name) const {
    auto it = tables.find(name);
    return (it != tables.end()) ? &it->second : nullptr;
  }

  const ColumnInfo* CatalogManager::findColumn(const std::string& table, const std::string& column) const {
    auto tIt = tables.find(table);
    if (tIt != tables.end()) {
      auto cIt = tIt->second.columnIndex.find(column);
      if (cIt != tIt->second.columnIndex.end()) {
        return &tIt->second.columns[cIt->second];
      }
    }
    return nullptr;
  }
}
