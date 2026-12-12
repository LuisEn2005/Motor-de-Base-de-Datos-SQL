#ifndef AST_BUILDER_H
#define AST_BUILDER_H

#include <memory>
#include <string>
#include <vector>

#include "ast.h"
#include "../lexer/token.h"

namespace sem {

  struct BuildResult {
    std::unique_ptr<SelectStmtNode> ast;
    bool ok = false;
    std::string error;
  };

  struct StatementBuildResult {
    std::unique_ptr<SelectStmtNode> select;   // exactamente uno de los dos si ok
    std::unique_ptr<InsertStmtNode> insert;
    bool ok = false;
    std::string error;
  };

  StatementBuildResult buildStatement(const std::vector<Token>& tokens, const std::vector<int>& productions);
  BuildResult buildAst(const std::vector<Token>& tokens, const std::vector<int>& productions);

}

#endif // AST_BUILDER_H
