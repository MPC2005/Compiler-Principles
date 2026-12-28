#ifndef TOYC_SYNTAX_TREE_H
#define TOYC_SYNTAX_TREE_H

#include <memory>
#include <string>
#include <vector>

struct Expr;
struct Stmt;
typedef std::shared_ptr<Expr> ExprPtr;
typedef std::shared_ptr<Stmt> StmtPtr;

struct Expr {
    std::string kind;
    std::string text;
    int line;
    ExprPtr left;
    ExprPtr right;
    std::vector<ExprPtr> arguments;
};

struct Stmt {
    std::string kind;
    std::string name;
    std::string declaredType;
    int line;
    bool isConst = false;
    ExprPtr expression;
    ExprPtr initializer;
    StmtPtr firstBranch;
    StmtPtr secondBranch;
    std::vector<StmtPtr> statements;
};

struct Parameter {
    std::string name;
    int line;
};

struct Function {
    std::string returnType;
    std::string name;
    int line;
    std::vector<Parameter> parameters;
    StmtPtr body;
};


#endif
