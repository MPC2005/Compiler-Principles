#include "../src/codegen.h"
#include <iostream>
#include <memory>
#include <string>

using namespace toyir;
static std::shared_ptr<BasicBlock> makeBlock(const std::string& name) {
    auto block = std::make_shared<BasicBlock>();
    block->name = name;
    return block;
}
static void emit(const std::shared_ptr<BasicBlock>& block,
                 const std::string& op, const std::string& result = "") {
    block->instructions.push_back({result, op});
}
int main(int argc, char** argv) {
    ModuleIR module;
    FunctionIR fn;
    fn.name = "main";
    fn.returnType = "int";
    auto entry = makeBlock("entry");
    if (argc > 1 && std::string(argv[1]) == "cycle") {
        auto loop = makeBlock("loop");
        auto body = makeBlock("body");
        auto exit = makeBlock("exit");
        emit(entry, "br label %loop");
        emit(loop, "phi i32 [ 1, %entry ], [ %b, %body ]", "%a");
        emit(loop, "phi i32 [ 2, %entry ], [ %a, %body ]", "%b");
        emit(loop, "phi i32 [ 0, %entry ], [ %next, %body ]", "%i");
        emit(loop, "icmp eq i32 %i, 1", "%done");
        emit(loop, "br i1 %done, label %exit, label %body");
        emit(body, "add i32 %i, 1", "%next");
        emit(body, "br label %loop");
        emit(exit, "mul i32 %a, 10", "%tens");
        emit(exit, "add i32 %tens, %b", "%result");
        emit(exit, "ret i32 %result");
        fn.blocks = {entry, loop, body, exit};
    } else {
        auto other = makeBlock("other");
        auto join = makeBlock("join");
        emit(entry, "br i1 1, label %join, label %other");
        emit(other, "br label %join");
        emit(join, "phi i32 [ 5, %entry ], [ 9, %other ]", "%result");
        emit(join, "ret i32 %result");
        fn.blocks = {entry, other, join};
    }
    module.functions.push_back(fn);
    std::cout << generateAssembly(module, argc > 1 && std::string(argv[argc-1]) == "-opt");
}
