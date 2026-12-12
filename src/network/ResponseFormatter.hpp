#pragma once

#include "../execution_engine/SQLEngine.hpp"
#include "Protocol.hpp"

#include <algorithm>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace db::net {

namespace detail {

// Ancho visible en columnas de terminal: cuenta caracteres UTF-8 (no bytes), para que
// "María" mida 5 y no 6 al alinear la tabla.
inline std::size_t displayWidth(const std::string& text) {
    std::size_t w = 0;
    for (unsigned char c : text) {
        if ((c & 0xC0) != 0x80) {
            ++w;
        }
    }
    return w;
}

inline void appendRepeated(std::string& out, char ch, std::size_t count) {
    out.append(count, ch);
}

inline void appendPaddedCell(std::string& out, const std::string& text, std::size_t width) {
    out.push_back(' ');
    out.append(text);
    const std::size_t w = displayWidth(text);
    if (w < width) {
        out.append(width - w, ' ');
    }
    out.append(" |");
}

inline void appendSeparator(std::string& out, const std::vector<std::size_t>& widths) {
    out.push_back('+');
    for (std::size_t w : widths) {
        appendRepeated(out, '-', w + 2);
        out.push_back('+');
    }
    out.push_back('\n');
}

} // namespace detail

// Formatea la respuesta segun el protocolo de la guia:
//  - Exito: "OK <filas> <ms>\n" seguido de la tabla formateada
//  - Error: "ERROR <etapa>\n" seguido del diagnostico
// Si el resultado supera kMaxResponseBytes (16 MiB), devuelve un error claro.
inline std::string formatSQLResponse(const db::sql::SQLResponse& resp) {
    if (!resp.ok) {
        const std::string stage = resp.stage.empty() ? "Interno" : resp.stage;
        std::string out = "ERROR " + stage + "\n";
        if (resp.errorMsg.empty()) {
            out += "Error sin detalle\n";
        } else {
            out += resp.errorMsg;
            if (out.back() != '\n') {
                out.push_back('\n');
            }
        }
        if (out.size() > kMaxResponseBytes) {
            out.resize(kMaxResponseBytes - 1);
            out.push_back('\n');
        }
        return out;
    }

    const auto& res = resp.result;
    std::ostringstream msStream;
    msStream << std::fixed << std::setprecision(3) << res.elapsedMs;
    const std::string msStr = msStream.str();

    const std::size_t reported = res.message.empty() ? res.rows.size() : res.affectedRows;
    std::string out;
    out.reserve(256 + res.rows.size() * 64);
    out += "OK ";
    out += std::to_string(reported);
    out += ' ';
    out += msStr;
    out += '\n';
    
    if (!res.message.empty()) {               // respuesta de INSERT: sin tabla
        out += res.message;
        out += " -- Plan: " + res.executionPlan + " | Tiempo: " + msStr + " ms\n";
        return out;
    }

    if (!res.columnNames.empty()) {
        std::vector<std::size_t> widths(res.columnNames.size(), 0);
        for (std::size_t i = 0; i < res.columnNames.size(); ++i) {
            widths[i] = detail::displayWidth(res.columnNames[i]);
        }
        for (const auto& row : res.rows) {
            for (std::size_t i = 0; i < row.columns.size() && i < widths.size(); ++i) {
                widths[i] = std::max(widths[i], detail::displayWidth(row.columns[i].second));
            }
        }

        detail::appendSeparator(out, widths);
        out.push_back('|');
        for (std::size_t i = 0; i < res.columnNames.size(); ++i) {
            detail::appendPaddedCell(out, res.columnNames[i], widths[i]);
        }
        out.push_back('\n');
        detail::appendSeparator(out, widths);

        for (const auto& row : res.rows) {
            out.push_back('|');
            for (std::size_t i = 0; i < widths.size(); ++i) {
                const std::string& val =
                    (i < row.columns.size()) ? row.columns[i].second : std::string();
                detail::appendPaddedCell(out, val, widths[i]);
            }
            out.push_back('\n');
            if (out.size() > kMaxResponseBytes) {
                return "ERROR Ejecucion\nLa respuesta supera el limite de 16 MiB\n";
            }
        }

        if (!res.rows.empty()) {
            detail::appendSeparator(out, widths);
        }
    }

    if (res.rows.empty()) {
        out += "(0 filas)";
    } else {
        out += std::to_string(res.rows.size()) + " fila(s)";
    }
    if (!res.executionPlan.empty()) {
        out += " -- Plan: " + res.executionPlan +
               " | I/O: " + std::to_string(res.pageAccesses) + " pag" +
               " | Tiempo: " + msStr + " ms";
    }
    out.push_back('\n');

    if (out.size() > kMaxResponseBytes) {
        return "ERROR Ejecucion\nLa respuesta supera el limite de 16 MiB\n";
    }
    return out;
}

} // namespace db::net
