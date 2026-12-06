#pragma once

// ============================================================
// ExpressionEvaluator.hpp
// Evalua el WHERE (AST ya decorado por el analizador semantico)
// contra UNA tupla.
//
// Es SIN ESTADO: son funciones puras que solo leen el AST y la
// tupla. Por eso varios hilos pueden evaluar el mismo AST a la vez
// sin locks, y ademas no reserva memoria (usa string_view).
//
// Reglas de comparacion:
//   INT   vs INT    -> exacta en int64 (sin pasar por double)
//   INT/FLOAT mixto -> se promueve a double SOLO si hay un FLOAT
//   VARCHAR         -> orden lexicografico por bytes
//   BOOLEAN         -> solo = y <> (el semantico ya rechaza el resto)
// ============================================================

#include "../semantic_analyzer/ast.h"
#include "../storage/Tuple.hpp"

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

} // namespace detail

// Lee el valor de un nodo hoja (columna o literal).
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

// true si la tupla cumple la expresion. Lanza std::runtime_error si el AST
// y los datos son inconsistentes (nunca devuelve un resultado silenciosamente falso).
inline bool evaluatePredicate(const sem::ExprNode& expr, const storage::Tuple& tuple)
{
    if (expr.kind() != sem::NodeKind::BINARY_EXPR) {
        throw std::runtime_error("El WHERE debe ser una expresion booleana");
    }
    const auto& bin = static_cast<const sem::BinaryExprNode&>(expr);

    if (sem::isLogical(bin.op)) {
        const bool l = evaluatePredicate(*bin.left, tuple);
        if (bin.op == sem::BinaryOp::AND) return l && evaluatePredicate(*bin.right, tuple);
        return l || evaluatePredicate(*bin.right, tuple);
    }

    const Operand l = operandOf(*bin.left, tuple);
    const Operand r = operandOf(*bin.right, tuple);
    using K = Operand::Kind;

    if (l.kind == K::Int && r.kind == K::Int)     return detail::compareWith(bin.op, l.i, r.i);
    if ((l.kind == K::Int || l.kind == K::Float) &&
        (r.kind == K::Int || r.kind == K::Float)) return detail::compareWith(bin.op, detail::asDouble(l), detail::asDouble(r));
    if (l.kind == K::Str && r.kind == K::Str)     return detail::compareWith(bin.op, l.s, r.s);
    if (l.kind == K::Bool && r.kind == K::Bool) {
        if (bin.op == sem::BinaryOp::EQ)  return l.b == r.b;
        if (bin.op == sem::BinaryOp::NEQ) return l.b != r.b;
        throw std::runtime_error("BOOLEAN solo admite = y <>");
    }
    throw std::runtime_error("Tipos incompatibles al evaluar la comparacion (datos distintos al catalogo)");
}

} // namespace db::sql
