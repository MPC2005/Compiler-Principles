#include "ir.h"
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

namespace toyir {
std::string Instruction::toString() const {
    std::ostringstream out;
    if (!result.empty()) out << result << " = ";
    out << opcode;
    return out.str();
}

namespace {
// A symbol records its source name, stack slot and lexical scope.
struct Symbol {
    std::string name;
    std::string address;
    size_t scope_level;
    bool isConst;
};

class SymbolTable {
    typedef std::unordered_map<std::string, Symbol> Scope;
    std::vector<Scope> scopes;
public:
    void pushScope() { scopes.emplace_back(); }
    void popScope() { scopes.pop_back(); }
    void clear() { scopes.clear(); }
    bool declaredHere(const std::string& name) const {
        return scopes.back().count(name) != 0;
    }
    void declare(const std::string& name, const std::string& address, bool isConst) {
        const Symbol symbol{name, address, scopes.size() - 1, isConst};
        if (!scopes.back().emplace(symbol.name, symbol).second)
            throw std::runtime_error("duplicate variable: " + symbol.name);
    }
    Symbol lookup(const std::string& name) const {
        // Choose the matching symbol at the deepest lexical scope.
        const Symbol* nearest = nullptr;
        for (const auto& scope : scopes) {
            const auto found = scope.find(name);
            if (found != scope.end() &&
                (!nearest || found->second.scope_level > nearest->scope_level))
                nearest = &found->second;
        }
        if (nearest) return *nearest;
        throw std::runtime_error("undeclared variable: " + name);
    }
};

struct LoopContext { std::string head, exit; };
struct CodegenContext {
    ModuleIR module;
    FunctionIR* current_function = nullptr;
    std::shared_ptr<BasicBlock> current_block, entry_block;
    SymbolTable symbol_table;
    std::vector<LoopContext> loop_stack;
    int next_ssa_id = 0;
    int next_label_id = 0;
};

struct Signature { std::string returnType; size_t parameterCount; };
class Generator {
    CodegenContext ctx;
    std::unordered_map<std::string, Signature> signatures;

    std::string nextTemp() { return "%t" + std::to_string(ctx.next_ssa_id++); }
    std::string nextLabel(const std::string& prefix) {
        return prefix + std::to_string(ctx.next_label_id++);
    }
    void emit(const std::string& op, const std::string& result = "") {
        if (ctx.current_block->terminated) throw std::runtime_error("instruction after terminator");
        ctx.current_block->instructions.push_back({result, op});
        if (op.compare(0, 3, "ret") == 0 ||
            op.compare(0, 2, "br") == 0 || op == "unreachable") {
            ctx.current_block->terminated = true;
        }
    }
    void block(const std::string& name) {
        ctx.current_block = std::make_shared<BasicBlock>();
        ctx.current_block->name = name;
        ctx.current_function->blocks.push_back(ctx.current_block);
    }
    void branch(const std::string& name) { emit("br label %" + name); }
    std::string allocaSlot() {
        const std::string name = nextTemp();
        ctx.entry_block->instructions.insert(
            ctx.entry_block->instructions.begin(), {name, "alloca i32"});
        return name;
    }
    static std::string join(const std::vector<std::string>& values) {
        std::string result;
        for (const auto& value : values) { if (!result.empty()) result += ", "; result += value; }
        return result;
    }
    static std::string comparison(const std::string& op) {
        if (op == "==") return "eq";
        if (op == "!=") return "ne";
        if (op == "<") return "slt";
        if (op == "<=") return "sle";
        if (op == ">") return "sgt";
        if (op == ">=") return "sge";
        throw std::runtime_error("unknown binary operator: " + op);
    }
    std::string expression(const ExprPtr& e) {
        if (!e) throw std::runtime_error("missing expression");
        if (e->kind == "Number") return e->text;
        if (e->kind == "Variable") {
            const std::string result = nextTemp();
            emit("load i32, ptr " + ctx.symbol_table.lookup(e->text).address, result);
            return result;
        }
        if (e->kind == "Call") {
            auto signature = signatures.find(e->text);
            if (signature == signatures.end()) throw std::runtime_error("unknown function: " + e->text);
            if (e->arguments.size() != signature->second.parameterCount) {
                throw std::runtime_error("incorrect argument count: " + e->text);
            }
            std::vector<std::string> args;
            for (const auto& arg : e->arguments) args.push_back("i32 " + integerExpression(arg));
            const bool isVoid = signature->second.returnType == "void";
            const std::string result = isVoid ? "" : nextTemp();
            emit(std::string("call ") + (isVoid ? "void" : "i32") +
                 " @" + e->text + "(" + join(args) + ")", result);
            return result;
        }
        if (e->kind == "Unary") {
            const std::string value = integerExpression(e->left);
            if (e->text == "+") return value;
            if (e->text == "-") {
                const auto result = nextTemp();
                emit("sub i32 0, " + value, result);
                return result;
            }
            if (e->text == "!") {
                const auto cmp = nextTemp(), result = nextTemp();
                emit("icmp eq i32 " + value + ", 0", cmp);
                emit("zext i1 " + cmp + " to i32", result);
                return result;
            }
            throw std::runtime_error("unknown unary operator: " + e->text);
        }
        if (e->kind != "Binary") throw std::runtime_error("unknown expression: " + e->kind);
        if (e->text == "&&" || e->text == "||") return booleanValue(e);
        // Recursively evaluate operands in source order before emitting the operation.
        const auto left = integerExpression(e->left);
        const auto right = integerExpression(e->right);
        std::string op;
        if (e->text == "+") op = "add";
        else if (e->text == "-") op = "sub";
        else if (e->text == "*") op = "mul";
        else if (e->text == "/") op = "sdiv";
        else if (e->text == "%") op = "srem";
        if (!op.empty()) {
            const auto result = nextTemp();
            emit(op + " i32 " + left + ", " + right, result);
            return result;
        }
        const auto cmp = nextTemp(), result = nextTemp();
        emit("icmp " + comparison(e->text) + " i32 " + left + ", " + right, cmp);
        emit("zext i1 " + cmp + " to i32", result);
        return result;
    }
    std::string integerExpression(const ExprPtr& e) {
        const auto value = expression(e);
        if (value.empty()) throw std::runtime_error("void expression used as integer");
        return value;
    }
    void condition(const ExprPtr& e, const std::string& yes, const std::string& no) {
        if (e->kind == "Binary" && (e->text == "&&" || e->text == "||")) {
            const auto rhs = nextLabel(e->text == "&&" ? "and.rhs" : "or.rhs");
            // The right operand is evaluated only when the left operand requires it.
            if (e->text == "&&") {
                condition(e->left, rhs, no);
            } else {
                condition(e->left, yes, rhs);
            }
            block(rhs);
            condition(e->right, yes, no);
            return;
        }
        if (e->kind == "Unary" && e->text == "!") {
            condition(e->left, no, yes);
            return;
        }
        const auto value = integerExpression(e), cmp = nextTemp();
        emit("icmp ne i32 " + value + ", 0", cmp);
        emit("br i1 " + cmp + ", label %" + yes + ", label %" + no);
    }
    std::string booleanValue(const ExprPtr& e) {
        const auto yes = nextLabel("logic.true");
        const auto no = nextLabel("logic.false");
        const auto end = nextLabel("logic.end");
        const auto slot = allocaSlot();
        condition(e, yes, no);
        block(yes);
        emit("store i32 1, ptr " + slot);
        branch(end);
        block(no);
        emit("store i32 0, ptr " + slot);
        branch(end);
        block(end);
        const auto result = nextTemp();
        emit("load i32, ptr " + slot, result);
        return result;
    }
    void blockContents(const StmtPtr& s, bool nested) {
        if (nested) ctx.symbol_table.pushScope();
        for (const auto& child : s->statements) {
            if (ctx.current_block->terminated) break;
            statement(child);
        }
        if (nested) ctx.symbol_table.popScope();
    }
    void statement(const StmtPtr& s) {
        if (!s || s->kind == "Empty") return;
        if (s->kind == "Block") { blockContents(s, true); return; }
        if (s->kind == "Declaration") {
            const auto address = allocaSlot();
            if (ctx.symbol_table.declaredHere(s->name)) {
                throw std::runtime_error("duplicate variable: " + s->name);
            }
            // Match the semantic analyzer: the initializer sees the preceding scope.
            if (s->initializer) {
                const auto value = integerExpression(s->initializer);
                emit("store i32 " + value + ", ptr " + address);
            } else if (s->isConst) {
                throw std::runtime_error("const requires initializer: " + s->name);
            }
            ctx.symbol_table.declare(s->name, address, s->isConst);
            return;
        }
        if (s->kind == "Assignment") {
            const auto symbol = ctx.symbol_table.lookup(s->name);
            if (symbol.isConst) throw std::runtime_error("assignment to const: " + symbol.name);
            const auto value = integerExpression(s->expression);
            emit("store i32 " + value + ", ptr " + symbol.address);
            return;
        }
        if (s->kind == "Expression") { expression(s->expression); return; }
        if (s->kind == "Return") {
            if (ctx.current_function->returnType == "void") {
                if (s->expression) {
                    throw std::runtime_error("value returned from void function");
                }
                emit("ret void");
            } else {
                if (!s->expression) throw std::runtime_error("missing return value");
                emit("ret i32 " + integerExpression(s->expression));
            }
            return;
        }
        if (s->kind == "Break" || s->kind == "Continue") {
            if (ctx.loop_stack.empty()) {
                throw std::runtime_error(s->kind + " outside loop");
            }
            // The top of the stack is always the innermost active loop.
            const auto& loop = ctx.loop_stack.back();
            branch(s->kind == "Break" ? loop.exit : loop.head);
            return;
        }
        if (s->kind == "If") {
            const auto yes = nextLabel("if.then"), no = nextLabel("if.else"), end = nextLabel("if.end");
            condition(s->expression, yes, no);
            block(yes);
            statement(s->firstBranch);
            const bool yesFalls = !ctx.current_block->terminated;
            if (yesFalls) branch(end);
            block(no);
            statement(s->secondBranch);
            const bool noFalls = !ctx.current_block->terminated;
            if (noFalls) branch(end);
            if (yesFalls || noFalls) block(end);
            return;
        }
        if (s->kind == "While") {
            const auto head = nextLabel("while.cond");
            const auto body = nextLabel("while.body");
            const auto exit = nextLabel("while.exit");
            branch(head);
            block(head);
            condition(s->expression, body, exit);

            block(body);
            ctx.loop_stack.push_back({head, exit});
            statement(s->firstBranch);
            ctx.loop_stack.pop_back();
            if (!ctx.current_block->terminated) branch(head);
            block(exit);
            return;
        }
        throw std::runtime_error("unknown statement: " + s->kind);
    }
public:
    ModuleIR run(const std::vector<Function>& functions) {
        ctx.module.declarations = {
            "declare i32 @getint()", "declare void @putint(i32)",
            "declare void @putch(i32)"
        };
        signatures["getint"] = {"int", 0};
        signatures["putint"] = {"void", 1};
        signatures["putch"] = {"void", 1};
        for (const auto& f : functions) {
            if (signatures.count(f.name)) throw std::runtime_error("duplicate function: " + f.name);
            signatures[f.name] = {f.returnType, f.parameters.size()};
        }
        for (const auto& f : functions) {
            ctx.module.functions.push_back({f.returnType, f.name, f.parameters, {}});
            ctx.current_function = &ctx.module.functions.back();
            ctx.next_ssa_id = ctx.next_label_id = 0;
            ctx.symbol_table.clear();
            ctx.symbol_table.pushScope();
            ctx.loop_stack.clear();
            block("entry");
            ctx.entry_block = ctx.current_block;
            for (size_t i = 0; i < f.parameters.size(); ++i) {
                const auto address = allocaSlot();
                ctx.symbol_table.declare(f.parameters[i].name, address, false);
                emit("store i32 %arg" + std::to_string(i) + ", ptr " + address);
            }
            if (!f.body || f.body->kind != "Block") {
                throw std::runtime_error("missing function body: " + f.name);
            }
            blockContents(f.body, false);
            if (!ctx.current_block->terminated) {
                if (f.returnType == "void") emit("ret void");
                else throw std::runtime_error("control reaches end of non-void function: " + f.name);
            }
        }
        return ctx.module;
    }
};
}
ModuleIR generateModule(const std::vector<Function>& functions) { return Generator().run(functions); }
std::string ModuleIR::toString() const {
    std::ostringstream out; out << "target triple = \"" << targetTriple << "\"\n\n";
    for (const auto& declaration : declarations) out << declaration << '\n';
    out << '\n';
    for (const auto& function : functions) {
        out << "define " << (function.returnType == "void" ? "void" : "i32")
            << " @" << function.name << '(';
        for (size_t i = 0; i < function.parameters.size(); ++i) {
            if (i) out << ", ";
            out << "i32 %arg" << i;
        }
        out << ") {\n";
        for (const auto& block : function.blocks) {
            out << block->name << ":\n";
            for (const auto& instruction : block->instructions) {
                out << "  " << instruction.toString() << '\n';
            }
        }
        out << "}\n\n";
    }
    return out.str();
}
bool writeIR(const std::vector<Function>& functions, const std::string& path) {
    const auto text = generateModule(functions).toString();
    std::ofstream out(path); if (!out) return false; out << text; return static_cast<bool>(out);
}
}
