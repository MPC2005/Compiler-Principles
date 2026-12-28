#include "tree.h"

#include <fstream>

ASTNodePtr makeASTNode(const std::string& kind) {
    return std::make_shared<ASTNode>(kind);
}

void addASTAttribute(const ASTNodePtr& node, const std::string& name,
                     const std::string& value) {
    if (node) {
        node->attributes.push_back(std::make_pair(name, value));
    }
}

static void printASTNode(std::ostream& out, const ASTNodePtr& node,
                         const std::string& prefix, bool last, int& serial,
                         bool root) {
    if (!node) return;
    if (root) {
        out << '[' << serial++ << "] " << node->kind;
    } else {
        out << prefix << (last ? "`-- " : "|-- ")
            << '[' << serial++ << "] " << node->kind;
    }
    for (const std::pair<std::string, std::string>& attribute : node->attributes) {
        out << ' ' << attribute.first << '=' << attribute.second;
    }
    out << '\n';
    const std::string childPrefix = root ? "    " : prefix + (last ? "    " : "|   ");
    for (std::size_t i = 0; i < node->children.size(); ++i) {
        printASTNode(out, node->children[i], childPrefix,
                     i + 1 == node->children.size(), serial, false);
    }
}

void writeASTTree(const ASTNodePtr& root, const std::string& path) {
    std::ofstream out(path.c_str(), std::ios::binary);
    if (out) {
        int serial = 0;
        printASTNode(out, root, "", true, serial, true);
    }
}



static void printExpression(std::ostream& out, const ExprPtr& expression, int depth) {
    if (!expression) {
        return;
    }
    const std::string indent(static_cast<std::size_t>(depth) * 2, ' ');
    if (expression->kind == "Binary") {
        out << indent << "BinaryExpr " << expression->text << '\n';
        printExpression(out, expression->left, depth + 1);
        printExpression(out, expression->right, depth + 1);
    } else if (expression->kind == "Unary") {
        out << indent << "UnaryExpr " << expression->text << '\n';
        printExpression(out, expression->left, depth + 1);
    } else if (expression->kind == "Call") {
        out << indent << "Call " << expression->text << '\n';
        for (const ExprPtr& argument : expression->arguments) {
            printExpression(out, argument, depth + 1);
        }
    } else {
        out << indent << expression->kind << ' ' << expression->text
            << " [??" << expression->line << "]\n";
    }
}

static void printStatement(std::ostream& out, const StmtPtr& statement, int depth) {
    if (!statement) {
        return;
    }
    const std::string indent(static_cast<std::size_t>(depth) * 2, ' ');
    if (statement->kind == "Block") {
        out << indent << "Block\n";
        for (const StmtPtr& child : statement->statements) {
            printStatement(out, child, depth + 1);
        }
    } else if (statement->kind == "Declaration") {
        out << indent << (statement->isConst ? "ConstDecl " : "VarDecl ")
            << statement->name << " [??" << statement->line << "]\n";
        printExpression(out, statement->initializer, depth + 1);
    } else if (statement->kind == "Assignment") {
        out << indent << "Assign " << statement->name << '\n';
        printExpression(out, statement->expression, depth + 1);
    } else if (statement->kind == "Expression") {
        out << indent << "ExprStmt\n";
        printExpression(out, statement->expression, depth + 1);
    } else if (statement->kind == "If") {
        out << indent << "If\n" << indent << "  Condition\n";
        printExpression(out, statement->expression, depth + 2);
        out << indent << "  Then\n";
        printStatement(out, statement->firstBranch, depth + 2);
        if (statement->secondBranch) {
            out << indent << "  Else\n";
            printStatement(out, statement->secondBranch, depth + 2);
        }
    } else if (statement->kind == "While") {
        out << indent << "While\n" << indent << "  Condition\n";
        printExpression(out, statement->expression, depth + 2);
        printStatement(out, statement->firstBranch, depth + 1);
    } else if (statement->kind == "Return") {
        out << indent << "Return\n";
        printExpression(out, statement->expression, depth + 1);
    } else {
        out << indent << statement->kind << " [??" << statement->line << "]\n";
    }
}

bool writeTree(const std::vector<Function>& functions) {
    std::ofstream tree("tree.txt");
    if (!tree) {
        return false;
    }

    tree << "CompUnit\n";
    for (const Function& function : functions) {
        tree << "  FuncDef " << function.returnType << ' ' << function.name
             << " [??" << function.line << "]\n";
        tree << "    Parameters\n";
        for (const Parameter& parameter : function.parameters) {
            tree << "      int " << parameter.name << " [??"
                 << parameter.line << "]\n";
        }
        printStatement(tree, function.body, 2);
    }
    return true;
}

static ASTNodePtr buildASTExpression(const ExprPtr& expression) {
    if (!expression) return ASTNodePtr();
    ASTNodePtr node;
    if (expression->kind == "Binary") {
        node = makeASTNode("Binary");
        addASTAttribute(node, "op", expression->text);
        node->children.push_back(buildASTExpression(expression->left));
        node->children.push_back(buildASTExpression(expression->right));
    } else if (expression->kind == "Unary") {
        node = makeASTNode("Unary");
        addASTAttribute(node, "op", expression->text);
        node->children.push_back(buildASTExpression(expression->left));
    } else if (expression->kind == "Call") {
        node = makeASTNode("Call");
        addASTAttribute(node, "name", expression->text);
        for (const ExprPtr& argument : expression->arguments) {
            node->children.push_back(buildASTExpression(argument));
        }
    } else if (expression->kind == "Number") {
        node = makeASTNode("Number");
        addASTAttribute(node, "value", expression->text);
    } else {
        node = makeASTNode("Variable");
        addASTAttribute(node, "name", expression->text);
    }
    return node;
}

static ASTNodePtr buildASTStatement(const StmtPtr& statement) {
    if (!statement) return ASTNodePtr();
    ASTNodePtr node;
    if (statement->kind == "Block") {
        node = makeASTNode("Block");
        for (const StmtPtr& child : statement->statements) {
            node->children.push_back(buildASTStatement(child));
        }
    } else if (statement->kind == "Declaration") {
        node = makeASTNode("Decl");
        addASTAttribute(node, "name", statement->name);
        addASTAttribute(node, "is_const", statement->isConst ? "true" : "false");
        node->children.push_back(buildASTExpression(statement->initializer));
    } else if (statement->kind == "Assignment") {
        node = makeASTNode("Assign");
        addASTAttribute(node, "name", statement->name);
        node->children.push_back(buildASTExpression(statement->expression));
    } else if (statement->kind == "Expression") {
        node = buildASTExpression(statement->expression);
    } else if (statement->kind == "If") {
        node = makeASTNode("If");
        node->children.push_back(buildASTExpression(statement->expression));
        node->children.push_back(buildASTStatement(statement->firstBranch));
        node->children.push_back(buildASTStatement(statement->secondBranch));
    } else if (statement->kind == "While") {
        node = makeASTNode("While");
        node->children.push_back(buildASTExpression(statement->expression));
        node->children.push_back(buildASTStatement(statement->firstBranch));
    } else if (statement->kind == "Return") {
        node = makeASTNode("Return");
        node->children.push_back(buildASTExpression(statement->expression));
    } else if (statement->kind == "Break" || statement->kind == "Continue" ||
               statement->kind == "Empty") {
        node = makeASTNode(statement->kind);
    } else {
        node = makeASTNode(statement->kind);
    }
    return node;
}

ASTNodePtr buildAST(const std::vector<Function>& functions) {
    ASTNodePtr program = makeASTNode("Program");
    for (const Function& function : functions) {
        ASTNodePtr fn = makeASTNode("Function");
        addASTAttribute(fn, "return_type", function.returnType);
        addASTAttribute(fn, "name", function.name);
        std::string params;
        for (std::size_t i = 0; i < function.parameters.size(); ++i) {
            if (i != 0) {
                params += ",";
            }
            params += function.parameters[i].name;
        }
        addASTAttribute(fn, "params", params);
        fn->children.push_back(buildASTStatement(function.body));
        program->children.push_back(fn);
    }
    return program;
}

