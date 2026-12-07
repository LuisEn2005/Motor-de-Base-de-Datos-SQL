#pragma once

// ============================================================
// ExpressionEvaluator.hpp
// Evalua el WHERE (AST ya decorado por el analizador semantico)
// contra UNA tupla.
//
// Es SIN ESTADO: son funciones puras que solo leen el AST, la tupla
// y el esquema. Por eso varios hilos pueden evaluar el mismo AST a la
// vez sin locks, y ademas no reserva memoria (usa string_view).
//
// Contrato congelado (guia del trabajo final):
//   storage::Value evaluateOperand(const ExprNode&, const Tuple&, const TableInfo&);
//   bool           evaluatePredicate(const ExprNode&, const Tuple&, const TableInfo&);
//
// Recorrido en POSTORDEN: primero se evaluan los dos hijos y luego se
// combinan en el nodo (a OR b AND c = a OR (b AND c), porque el AST ya
// trae AND por debajo de OR). No hay cortocircuito: asi una fila corrupta
// siempre se detecta, aunque el otro lado del OR/AND ya decida el resultado.
//
// Reglas de comparacion:
//   INT   vs INT    -> exacta en int64 (sin pasar por double)
//   INT/FLOAT mixto -> se promueve a double SOLO si hay un FLOAT
//   VARCHAR         -> orden lexicografico por bytes
//   BOOLEAN         -> solo = y <> (el semantico ya rechaza el resto)
//
// Las posiciones de columna NO se buscan por fila: el analizador semantico
// ya dejo ColumnNode::ordinal resuelto una vez por consulta.
// ============================================================

#include "../semantic_analyzer/ast.h"
#include "../semantic_analyzer/catalog.h"
#include "../storage/Tuple.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>

namespace db::sql {

// Valor intermedio de un operando (columna o literal). No posee memoria.
struct Operand {
    enum class Kind { Int, Float, Str, Bool } kind = Kind::Int;
    std::int64_t     i = 0;
    double           d = 0.0;
    std::string_view s;
    bool             b = false;
};

namespace detail {

template <typename T>
inline bool compareWith(sem::BinaryOp op, const T& a, const T& b)
{
    switch (op) {
        case sem::BinaryOp::EQ:  return a == b;
        case sem::BinaryOp::NEQ: return a != b;
        case sem::BinaryOp::LT:  return a <  b;
        case sem::BinaryOp::GT:  return a >  b;
        case sem::BinaryOp::LE:  return a <= b;
        case sem::BinaryOp::GE:  return a >= b;
        default: break;
    }
    throw std::runtime_error("Operador relacional invalido en el evaluador");
}

inline double asDouble(const Operand& o)
{
    return o.kind == Operand::Kind::Int ? static_cast<double>(o.i) : o.d;
}

inline bool valueMatchesType(const storage::Value& v, sem::DataType type)
{
    switch (type) {
        case sem::DataType::INT:     return std::holds_alternative<std::int64_t>(v);
        case sem::DataType::FLOAT:   return std::holds_alternative<double>(v);
        case sem::DataType::VARCHAR: return std::holds_alternative<std::string>(v);
        case sem::DataType::BOOLEAN: return std::holds_alternative<bool>(v);
        case sem::DataType::UNKNOWN: break;
    }
    return false;
}

} // namespace detail

// Comprueba que la fila leida de disco coincide con el esquema del catalogo:
// mismo numero de columnas y mismo tipo en cada posicion. Si no, lanza
// std::runtime_error ("archivo corrupto"): nunca se devuelve un vacio o un
// false silencioso por una fila con menos columnas de las esperadas.
inline void validateTuple(const storage::Tuple& tuple, const sem::TableInfo& table)
{
    if (tuple.size() != table.columns.size()) {
        throw std::runtime_error("Archivo de datos corrupto en '" + table.name + "': una fila tiene " +
                                 std::to_string(tuple.size()) + " columnas y el catalogo define " +
                                 std::to_string(table.columns.size()));
    }
    for (std::size_t i = 0; i < tuple.size(); ++i) {
        if (!detail::valueMatchesType(tuple[i], table.columns[i].type)) {
            throw std::runtime_error("Archivo de datos corrupto en '" + table.name + "': la columna '" +
                                     table.columns[i].name + "' deberia ser " +
                                     sem::toString(table.columns[i].type) + " y la fila trae otro tipo");
        }
    }
}

// Lee el valor de un nodo hoja (columna o literal) sin copiar cadenas.
inline Operand operandOf(const sem::ExprNode& node, const storage::Tuple& tuple)
{
    Operand out;
    if (node.kind() == sem::NodeKind::COLUMN) {
        const auto& col = static_cast<const sem::ColumnNode&>(node);
        if (col.ordinal < 0 || static_cast<std::size_t>(col.ordinal) >= tuple.size()) {
            throw std::runtime_error("La columna '" + col.columnName +
                                     "' no existe en la tupla leida (catalogo y datos no coinciden)");
        }
        const storage::Value& v = tuple[static_cast<std::size_t>(col.ordinal)];
        if (const auto* x = std::get_if<std::int64_t>(&v)) {
            out.kind = Operand::Kind::Int;  out.i = *x;
        } else if (const auto* x = std::get_if<double>(&v)) {
            out.kind = Operand::Kind::Float; out.d = *x;
        } else if (const auto* x = std::get_if<bool>(&v)) {
            out.kind = Operand::Kind::Bool;  out.b = *x;
        } else {
            out.kind = Operand::Kind::Str;   out.s = std::get<std::string>(v);
        }
        return out;
    }
    if (node.kind() == sem::NodeKind::LITERAL) {
        const auto& lit = static_cast<const sem::LiteralNode&>(node);
        switch (lit.literalType) {
            case sem::DataType::INT:     out.kind = Operand::Kind::Int;   out.i = lit.intValue;   break;
            case sem::DataType::FLOAT:   out.kind = Operand::Kind::Float; out.d = lit.floatValue; break;
            case sem::DataType::BOOLEAN: out.kind = Operand::Kind::Bool;  out.b = lit.boolValue;  break;
            default:                     out.kind = Operand::Kind::Str;   out.s = lit.value;      break;
        }
        return out;
    }
    throw std::runtime_error("Operando no soportado en una comparacion");
}

// Contrato: valor de un operando (columna o literal) para una tupla del esquema dado.
// Devuelve una copia (Value posee su memoria); el camino rapido del WHERE usa Operand.
inline storage::Value evaluateOperand(const sem::ExprNode& node,
                                      const storage::Tuple& tuple,
                                      const sem::TableInfo& table)
{
    validateTuple(tuple, table);
    const Operand o = operandOf(node, tuple);
    switch (o.kind) {
        case Operand::Kind::Int:   return o.i;
        case Operand::Kind::Float: return o.d;
        case Operand::Kind::Bool:  return o.b;
        case Operand::Kind::Str:   break;
    }
    return std::string(o.s);
}

namespace detail {

// Postorden: hijos primero, el nodo despues. Sin estado y sin validar la tupla
// (la valida una sola vez el punto de entrada).
inline bool evalPostorder(const sem::ExprNode& expr, const storage::Tuple& tuple)
{
    if (expr.kind() != sem::NodeKind::BINARY_EXPR) {
        throw std::runtime_error("El WHERE debe ser una expresion booleana");
    }
    const auto& bin = static_cast<const sem::BinaryExprNode&>(expr);

    if (sem::isLogical(bin.op)) {
        const bool l = evalPostorder(*bin.left, tuple);
        const bool r = evalPostorder(*bin.right, tuple);
        return bin.op == sem::BinaryOp::AND ? (l && r) : (l || r);
    }

    const Operand l = operandOf(*bin.left, tuple);
    const Operand r = operandOf(*bin.right, tuple);
    using K = Operand::Kind;

    if (l.kind == K::Int && r.kind == K::Int)     return compareWith(bin.op, l.i, r.i);
    if ((l.kind == K::Int || l.kind == K::Float) &&
        (r.kind == K::Int || r.kind == K::Float)) return compareWith(bin.op, asDouble(l), asDouble(r));
    if (l.kind == K::Str && r.kind == K::Str)     return compareWith(bin.op, l.s, r.s);
    if (l.kind == K::Bool && r.kind == K::Bool) {
        if (bin.op == sem::BinaryOp::EQ)  return l.b == r.b;
        if (bin.op == sem::BinaryOp::NEQ) return l.b != r.b;
        throw std::runtime_error("BOOLEAN solo admite = y <>");
    }
    throw std::runtime_error("Tipos incompatibles al evaluar la comparacion (datos distintos al catalogo)");
}

} // namespace detail

// Contrato: true si la tupla cumple la expresion. Lanza std::runtime_error si el AST,
// el esquema y los datos son inconsistentes (nunca devuelve un falso silencioso).
inline bool evaluatePredicate(const sem::ExprNode& expr,
                              const storage::Tuple& tuple,
                              const sem::TableInfo& table)
{
    validateTuple(tuple, table);
    return detail::evalPostorder(expr, tuple);
}

} // namespace db::sql
