#include "../src/optimizer.h"
#include <iostream>
#include <memory>
using namespace toyir;
static std::shared_ptr<BasicBlock> block(const char* name) {
    auto b = std::make_shared<BasicBlock>(); b->name = name; b->terminated = true; return b;
}
int main(int argc, char**) {
    if (argc > 1) {
        ModuleIR m; FunctionIR f; f.name = "main"; f.returnType = "int";
        auto entry = block("entry"), left = block("left"), single = block("single"), right = block("right"), join = block("join");
        entry->instructions = {{"%x", "call i32 @getint()"}, {"%c", "icmp eq i32 %x, 0"}, {"", "br i1 %c, label %left, label %right"}};
        left->instructions = {{"", "br label %single"}};
        single->instructions = {{"%v", "phi i32 [ %x, %left ]"}, {"%r", "add i32 %v, 1"}, {"", "br label %join"}};
        right->instructions = {{"", "br label %join"}};
        join->instructions = {{"%out", "phi i32 [ %r, %single ], [ %x, %right ]"}, {"", "ret i32 %out"}};
        f.blocks = {entry, left, single, right, join}; m.functions.push_back(f);
        optimizeModule(m); std::cout << m.toString(); return 0;
    }
    ModuleIR m; FunctionIR f; f.name = "main"; f.returnType = "int";
    auto entry = block("entry"), a = block("a"), b = block("b"), mid = block("mid"), target = block("target");
    entry->instructions = {{"%x", "call i32 @getint()"}, {"%c", "icmp eq i32 %x, 0"}, {"", "br i1 %c, label %a, label %b"}};
    a->instructions = {{"", "br label %mid"}};
    b->instructions = {{"", "br label %mid"}};
    mid->instructions = {{"", "br label %target"}};
    target->instructions = {{"%u", "xor i32 %x, %x"}, {"%v", "and i32 %x, 0"}, {"%w", "or i32 %x, -1"}, {"", "call void @putint(i32 %u)"}, {"", "call void @putint(i32 %v)"}, {"", "ret i32 %w"}};
    f.blocks = {entry, a, b, mid, target}; m.functions.push_back(f);
    optimizeModule(m); std::cout << m.toString();
}
