#ifndef TOYC_IR_H
#define TOYC_IR_H
#include <memory>
#include <string>
#include <vector>
#include "SyntaxTree.h"

namespace toyir {
struct Instruction { std::string result, opcode; std::string toString() const; };
struct BasicBlock { std::string name; std::vector<Instruction> instructions; bool terminated=false; };
struct FunctionIR { std::string returnType, name; std::vector<Parameter> parameters; std::vector<std::shared_ptr<BasicBlock>> blocks; };
struct ModuleIR { std::string targetTriple="riscv64-unknown-elf"; std::vector<std::string> declarations; std::vector<FunctionIR> functions; std::string toString() const; };
ModuleIR generateModule(const std::vector<Function>& functions);
bool writeIR(const std::vector<Function>& functions, const std::string& path="ir.txt");
}
#endif
