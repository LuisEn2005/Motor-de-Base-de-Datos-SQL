#ifndef TOKEN_H
#define TOKEN_H

#include <string>

enum class TokenType {
    KEYWORD_SELECT,
    KEYWORD_FROM,
    KEYWORD_WHERE,
    KEYWORD_AND,
    KEYWORD_OR,
    KEYWORD_INSERT,
    KEYWORD_INTO,
    KEYWORD_VALUES,

    IDENTIFIER,
    INTEGER_LITERAL,
    FLOAT_LITERAL,
    STRING_LITERAL,
    BOOLEAN_LITERAL,   // TRUE / FALSE (value normalizado: "true" o "false")

    EQUAL,            // =
    NOT_EQUAL,        // <> o !=
    LESS_THAN,        // <
    GREATER_THAN,     // >
    LESS_EQUAL,       // <=
    GREATER_EQUAL,    // >=

    COMMA,            // ,
    SEMICOLON,        // ;
    STAR,             // *
    LEFT_PAREN,       // (
    RIGHT_PAREN,      // )

    TOKEN_EOF,        // Fin de entrada
};

struct Token {
    TokenType type;
    std::string lexeme;
    std::string value;
    int line;
    int column;
};

enum class Severity {
  WARNING,
  ERROR
};

struct Diagnostic {
  Severity severity;
  std::string message;
  int line;
  int column;
};

std::string tokenTypeToString(TokenType type);
std::string severityToString(Severity severity);

#endif // TOKEN_H
