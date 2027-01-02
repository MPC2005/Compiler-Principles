#include "optimizer.h"
#include "optimizer_util.h"
#include "mem2reg.h"
#include "advanced.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace toyir {
namespace {
using Names = detail::Names;
using detail::resolve;
using detail::substitute;
const std::regex valuePattern(R"(%[A-Za-z0-9_.$]+)");
const std::regex& loadPattern = detail::loadI32Pattern();
const std::regex& storePattern = detail::storeI32Pattern();
const std::regex binaryPattern(R"(^(add|sub|mul|sdiv|srem) i32 ([^,]+), (.+)$)");
const std::regex comparePattern(R"(^icmp (eq|ne|slt|sle|sgt|sge) i32 ([^,]+), (.+)$)");
const std::regex zextPattern(R"(^zext i1 (.+) to i32$)");
const std::regex condPattern(R"(^br i1 (0|1|true|false), label (%[A-Za-z0-9_.$]+), label (%[A-Za-z0-9_.$]+)$)");

bool number(const std::string& text, int32_t& result) {
    if (text == "true") { result = 1; return true; }
    if (text == "false") { result = 0; return true; }
    if (text.empty()) return false;
    char* end = nullptr;
    const long long n = std::strtoll(text.c_str(), &end, 10);
    if (*end || n < INT32_MIN || n > INT32_MAX) return false;
    result = static_cast<int32_t>(n); return true;
}
std::string signed32(uint32_t n) {
    const int64_t value = n <= INT32_MAX ? static_cast<int64_t>(n) : static_cast<int64_t>(n) - 4294967296LL;
    return std::to_string(value);
}
bool fold(const std::string& op, std::string& result) {
    std::smatch m; int32_t a, b;
    if (std::regex_match(op, m, binaryPattern) && number(m[2], a) && number(m[3], b)) {
        const std::string kind = m[1];
        if ((kind == "sdiv" || kind == "srem") && (b == 0 || (a == INT32_MIN && b == -1))) return false;
        if (kind == "add") result = signed32(static_cast<uint32_t>(a) + static_cast<uint32_t>(b));
        else if (kind == "sub") result = signed32(static_cast<uint32_t>(a) - static_cast<uint32_t>(b));
        else if (kind == "mul") result = signed32(static_cast<uint32_t>(a) * static_cast<uint32_t>(b));
        else if (kind == "sdiv") result = std::to_string(a / b);
        else result = std::to_string(a % b);
        return true;
    }
    if (std::regex_match(op, m, comparePattern) && number(m[2], a) && number(m[3], b)) {
        const std::string kind = m[1];
        const bool yes = kind == "eq" ? a == b : kind == "ne" ? a != b : kind == "slt" ? a < b : kind == "sle" ? a <= b : kind == "sgt" ? a > b : a >= b;
        result = yes ? "1" : "0"; return true;
    }
    if (std::regex_match(op, m, zextPattern) && number(m[1], a) && (a == 0 || a == 1)) {
        result = std::to_string(a); return true;
    }
    return false;
}
bool copyOrIdentity(const std::string& op, std::string& result) {
    static const std::regex bitwise(R"(^(xor|and|or) i(32|64) ([^,]+), (.+)$)");
    std::smatch m;
    if (std::regex_match(op, m, bitwise)) {
        const std::string kind = m[1], a = m[3], b = m[4];
        if ((kind == "xor" && a == b) || (kind == "and" && (a == "0" || b == "0"))) result = "0";
        else if (kind == "or" && (a == "-1" || b == "-1")) result = "-1";
        else return false;
        return true;
    }
    if (std::regex_match(op, m, comparePattern) && m[2] == m[3] &&
        (m[1] == "eq" || m[1] == "ne")) {
        result = m[1] == "eq" ? "1" : "0"; return true;
    }
    if (!std::regex_match(op, m, binaryPattern)) return false;
    const std::string kind = m[1], a = m[2], b = m[3];
    if ((kind == "add" && b == "0") || (kind == "sub" && b == "0") ||
        (kind == "mul" && b == "1") || (kind == "sdiv" && b == "1")) result = a;
    else if ((kind == "add" && a == "0") || (kind == "mul" && a == "1")) result = b;
    else if ((kind == "sub" && a == b) || (kind == "mul" && (a == "0" || b == "0")) || (kind == "srem" && b == "1")) result = "0";
    else return false;
    return true;
}

// Promote only slots whose reads and writes all occur in one basic block and
// whose first access is a write. This preserves uninitialized-value behavior.
bool promoteLocal(FunctionIR& fn) {
    if (fn.blocks.empty()) return false;
    std::set<std::string> slots;
    for (const auto& ins : fn.blocks.front()->instructions)
        if (ins.opcode == "alloca i32" && !ins.result.empty()) slots.insert(ins.result);
    std::map<std::string, int> owner;
    std::set<std::string> invalid;
    for (size_t i = 0; i < fn.blocks.size(); ++i) {
        std::set<std::string> initialized;
        for (const auto& ins : fn.blocks[i]->instructions) {
            if (ins.opcode == "alloca i32") continue;
            std::smatch m; std::string slot; bool store = false;
            if (std::regex_match(ins.opcode, m, loadPattern)) slot = m[1];
            else if (std::regex_match(ins.opcode, m, storePattern)) { slot = m[2]; store = true; }
            for (auto it = std::sregex_iterator(ins.opcode.begin(), ins.opcode.end(), valuePattern); it != std::sregex_iterator(); ++it) {
                const std::string name = it->str();
                if (!slots.count(name)) continue;
                if (name != slot) { invalid.insert(name); continue; }
                if (owner.count(name) && owner[name] != static_cast<int>(i)) invalid.insert(name);
                owner[name] = static_cast<int>(i);
                if (!store && !initialized.count(name)) invalid.insert(name);
                if (store) initialized.insert(name);
            }
        }
    }
    for (const auto& name : invalid) slots.erase(name);
    for (auto it = slots.begin(); it != slots.end();) {
        if (!owner.count(*it)) it = slots.erase(it); else ++it;
    }
    if (slots.empty()) return false;
    Names aliases;
    for (auto& block : fn.blocks) {
        Names current; std::vector<Instruction> kept;
        for (auto ins : block->instructions) {
            if (ins.opcode == "alloca i32" && slots.count(ins.result)) continue;
            ins.opcode = substitute(ins.opcode, aliases);
            std::smatch m;
            if (std::regex_match(ins.opcode, m, storePattern) && slots.count(m[2])) { current[m[2]] = m[1]; continue; }
            if (std::regex_match(ins.opcode, m, loadPattern) && slots.count(m[1])) { aliases[ins.result] = resolve(current[m[1]], aliases); continue; }
            kept.push_back(ins);
        }
        block->instructions.swap(kept);
    }
    for (auto& block : fn.blocks) for (auto& ins : block->instructions) ins.opcode = substitute(ins.opcode, aliases);
    return true;
}

bool simplify(FunctionIR& fn) {
    bool changed = false; Names aliases;
    for (auto& block : fn.blocks) {
        Names expressions; std::vector<Instruction> kept;
        for (auto ins : block->instructions) {
            ins.opcode = substitute(ins.opcode, aliases);
            std::string value; std::smatch m;
            if (!ins.result.empty() && (fold(ins.opcode, value) || copyOrIdentity(ins.opcode, value))) { aliases[ins.result] = value; changed = true; continue; }
            const bool pure = std::regex_match(ins.opcode, binaryPattern) || std::regex_match(ins.opcode, comparePattern) || std::regex_match(ins.opcode, zextPattern);
            if (pure && !ins.result.empty()) {
                auto found = expressions.find(ins.opcode);
                if (found != expressions.end()) { aliases[ins.result] = found->second; changed = true; continue; }
                expressions[ins.opcode] = ins.result;
            }
            if (std::regex_match(ins.opcode, m, condPattern)) {
                ins.opcode = std::string("br label ") + ((m[1] == "1" || m[1] == "true") ? m[2].str() : m[3].str()); changed = true;
            }
            kept.push_back(ins);
        }
        block->instructions.swap(kept);
    }
    for (auto& block : fn.blocks) for (auto& ins : block->instructions) ins.opcode = substitute(ins.opcode, aliases);
    return changed;
}
bool prune(FunctionIR& fn) {
    if (fn.blocks.empty()) return false;
    std::map<std::string, std::shared_ptr<BasicBlock>> blocks;
    for (const auto& b : fn.blocks) blocks[b->name] = b;
    std::set<std::string> reachable; std::vector<std::string> work(1, fn.blocks.front()->name);
    const std::regex label(R"(label %([A-Za-z0-9_.$]+))");
    while (!work.empty()) {
        std::string name = work.back(); work.pop_back();
        if (!reachable.insert(name).second || !blocks.count(name)) continue;
        for (const auto& ins : blocks[name]->instructions)
            for (auto it = std::sregex_iterator(ins.opcode.begin(), ins.opcode.end(), label); it != std::sregex_iterator(); ++it) work.push_back((*it)[1]);
    }
    const size_t before = fn.blocks.size();
    fn.blocks.erase(std::remove_if(fn.blocks.begin(), fn.blocks.end(), [&](const std::shared_ptr<BasicBlock>& b) { return !reachable.count(b->name); }), fn.blocks.end());
    bool changed = fn.blocks.size() != before;
    std::map<std::string, std::set<std::string>> predecessors;
    for (const auto& b : fn.blocks) {
        if (b->instructions.empty()) continue;
        const auto& terminator = b->instructions.back().opcode;
        for (auto it = std::sregex_iterator(terminator.begin(), terminator.end(), label); it != std::sregex_iterator(); ++it)
            predecessors[(*it)[1]].insert(b->name);
    }
    const std::regex incoming(R"(\[\s*([^,\s]+)\s*,\s*%([^\]\s]+)\s*\])");
    Names aliases;
    std::set<std::string> phiResults;
    for (const auto& block : fn.blocks) for (const auto& item : block->instructions)
        if (item.opcode.compare(0, 4, "phi ") == 0) phiResults.insert(item.result);
    for (auto& b : fn.blocks) {
        std::vector<Instruction> kept;
        for (auto ins : b->instructions) {
            if (ins.opcode.compare(0, 8, "phi i32 ") != 0) { kept.push_back(ins); continue; }
            std::vector<std::pair<std::string, std::string>> entries;
            for (auto it = std::sregex_iterator(ins.opcode.begin(), ins.opcode.end(), incoming); it != std::sregex_iterator(); ++it)
                if (predecessors[b->name].count((*it)[2])) entries.emplace_back((*it)[1], (*it)[2]);
            if (entries.empty()) { kept.push_back(ins); continue; }
            const std::string value = entries.front().first;
            bool same = value != ins.result && !phiResults.count(value);
            for (const auto& item : entries) if (item.first != value) same = false;
            if (same) { aliases[ins.result] = value; changed = true; continue; }
            std::string code = "phi i32 ";
            for (size_t i = 0; i < entries.size(); ++i) {
                if (i) code += ", ";
                code += "[ " + entries[i].first + ", %" + entries[i].second + " ]";
            }
            if (code != ins.opcode) { ins.opcode = code; changed = true; }
            kept.push_back(ins);
        }
        b->instructions.swap(kept);
    }
    if (!aliases.empty()) for (auto& b : fn.blocks) for (auto& ins : b->instructions)
        ins.opcode = substitute(ins.opcode, aliases);
    return changed;
}
// Bypass a jump-only block when the destination has no phi nodes. Keeping
// phi-bearing destinations unchanged avoids introducing or conflating edges.
bool bypassJump(FunctionIR& fn) {
    detail::Graph graph(fn);
    const std::regex jump(R"(^br label %([A-Za-z0-9_.$]+)$)");
    for (size_t a = 0; a < fn.blocks.size(); ++a) {
        auto from = fn.blocks[a];
        if (from->instructions.empty() || graph.succ[a].size() != 1) continue;
        std::smatch m;
        if (!std::regex_match(from->instructions.back().opcode, m, jump)) continue;
        int middle = *graph.succ[a].begin();
        if (middle == static_cast<int>(a) || fn.blocks[middle]->instructions.size() != 1 ||
            graph.succ[middle].size() != 1 ||
            !std::regex_match(fn.blocks[middle]->instructions[0].opcode, m, jump)) continue;
        int destination = *graph.succ[middle].begin();
        if (destination == static_cast<int>(a) || destination == middle ||
            fn.blocks[destination]->instructions.empty() ||
            fn.blocks[destination]->instructions.front().opcode.compare(0, 4, "phi ") == 0) continue;
        from->instructions.back().opcode = "br label %" + fn.blocks[destination]->name;
        // 跳过中间块后，它可能已不可达。必须先清理，再计算支配关系，
        // 否则后续优化可能把普通跳转当成循环回边。
        if (graph.pred[middle].size() == 1 && middle != 0) prune(fn);
        return true;
    }
    return false;
}
// Merge only a direct, unconditional edge into a block with a single
// predecessor. Single-incoming phi values are resolved on the incoming edge.
bool mergeBlocks(FunctionIR& fn) {
    if (fn.blocks.size() < 2) return false;
    detail::Graph graph(fn);
    const std::regex jump(R"(^br label %([A-Za-z0-9_.$]+)$)");
    for (size_t a = 0; a < fn.blocks.size(); ++a) {
        auto from = fn.blocks[a];
        if (from->instructions.empty()) continue;
        std::smatch match;
        if (!std::regex_match(from->instructions.back().opcode, match, jump)) continue;
        if (graph.succ[a].size() != 1) continue;
        const int b = *graph.succ[a].begin();
        if (b == 0 || b == static_cast<int>(a) || graph.pred[b].size() != 1 ||
            graph.succ[b].count(b)) continue;
        auto to = fn.blocks[b];
        if (to->instructions.empty()) continue;
        const std::regex onePhi(R"(^phi i32 \[\s*([^,\s]+)\s*,\s*%([^\]\s]+)\s*\]$)");
        Names aliases;
        size_t phiCount = 0;
        bool legal = true;
        for (const auto& ins : to->instructions) {
            if (ins.opcode.compare(0, 4, "phi ") != 0) break;
            std::smatch phi;
            if (ins.result.empty() || !std::regex_match(ins.opcode, phi, onePhi) ||
                phi[2] != from->name || phi[1] == ins.result) { legal = false; break; }
            aliases[ins.result] = phi[1];
            ++phiCount;
        }
        for (const auto& alias : aliases) if (aliases.count(alias.second)) legal = false;
        if (!legal) continue;
        if (!aliases.empty()) for (auto& block : fn.blocks) for (auto& ins : block->instructions)
            ins.opcode = substitute(ins.opcode, aliases);
        to->instructions.erase(to->instructions.begin(), to->instructions.begin() + static_cast<std::ptrdiff_t>(phiCount));
        // Successor phis refer to the old predecessor label, which changes
        // after the destination's terminator moves to the source block.
        for (int successor : graph.succ[b]) {
            Names edge;
            edge["%" + to->name] = "%" + from->name;
            for (auto& ins : fn.blocks[successor]->instructions) {
                if (ins.opcode.compare(0, 4, "phi ") != 0) break;
                ins.opcode = substitute(ins.opcode, edge);
            }
        }
        from->instructions.pop_back();
        from->instructions.insert(from->instructions.end(), to->instructions.begin(), to->instructions.end());
        from->terminated = to->terminated;
        fn.blocks.erase(fn.blocks.begin() + b);
        return true;
    }
    return false;
}
bool removable(const Instruction& ins) {
    if (ins.result.empty()) return false;
    const std::string& op = ins.opcode;
    // 常量正除数没有除零或 INT_MIN / -1 风险。
    static const std::regex safeRem(R"(^srem i32 [^,]+, [1-9][0-9]*$)");
    if (op.compare(0, 5, "srem ") == 0) return std::regex_match(op, safeRem);
    return op == "alloca i32" || op.compare(0, 4, "add ") == 0 || op.compare(0, 4, "sub ") == 0 ||
        op.compare(0, 4, "mul ") == 0 || op.compare(0, 4, "and ") == 0 || op.compare(0, 3, "or ") == 0 ||
        op.compare(0, 4, "xor ") == 0 || op.compare(0, 4, "shl ") == 0 || op.compare(0, 5, "lshr ") == 0 ||
        op.compare(0, 5, "ashr ") == 0 || op.compare(0, 5, "icmp ") == 0 || op.compare(0, 5, "zext ") == 0 ||
        op.compare(0, 5, "sext ") == 0 || op.compare(0, 6, "trunc ") == 0 || op.compare(0, 4, "phi ") == 0;
}
bool dce(FunctionIR& fn) {
    std::map<std::string, const Instruction*> definitions;
    std::vector<const Instruction*> work;
    for (const auto& b : fn.blocks) for (const auto& ins : b->instructions) {
        if (!ins.result.empty()) definitions[ins.result] = &ins;
        if (!removable(ins)) work.push_back(&ins);
    }
    std::set<std::string> live;
    while (!work.empty()) {
        const Instruction* ins = work.back(); work.pop_back();
        for (auto it = std::sregex_iterator(ins->opcode.begin(), ins->opcode.end(), valuePattern); it != std::sregex_iterator(); ++it) {
            const auto found = definitions.find(it->str());
            if (found != definitions.end() && live.insert(it->str()).second) work.push_back(found->second);
        }
    }
    bool changed = false;
    for (auto& b : fn.blocks) {
        auto& items = b->instructions;
        items.erase(std::remove_if(items.begin(), items.end(), [&](const Instruction& ins) {
            if (!removable(ins) || live.count(ins.result)) return false;
            changed = true; return true;
        }), items.end());
    }
    return changed;
}

// Remove natural loops whose body has no observable operation and whose
// values do not escape the loop.  DCE intentionally keeps branch terminators,
// so a loop made only of induction/control values would otherwise execute at
// run time forever (the p01 benchmark contains an 8-iteration dead loop).
bool removeDeadLoops(FunctionIR& fn) {
    if (fn.blocks.size() < 2) return false;
    detail::Graph graph(fn);
    const auto loops = detail::naturalLoops(graph);
    for (const auto& entry : loops) {
        const int head = entry.first;
        const detail::Set& members = entry.second;
        detail::Set outsidePred;
        for (int p : graph.pred[head]) if (!members.count(p)) outsidePred.insert(p);
        if (outsidePred.empty()) continue;
        detail::Set exits;
        bool observable = false;
        std::set<std::string> defs;
        for (int b : members) {
            for (const auto& ins : fn.blocks[b]->instructions) {
                if (!ins.result.empty()) defs.insert(ins.result);
                if (!ins.result.empty() && !removable(ins)) observable = true;
                if (ins.result.empty() && ins.opcode.compare(0, 3, "br ") != 0) observable = true;
            }
            for (int s : graph.succ[b]) if (!members.count(s)) exits.insert(s);
        }
        if (observable || exits.size() != 1) continue;
        const int exit = *exits.begin();
        // 出口的 Phi 可能依赖从哪条边离开循环。不能直接改成从循环外进入。
        const auto& exitCode = fn.blocks[exit]->instructions;
        if (!exitCode.empty() && exitCode.front().opcode.compare(0, 4, "phi ") == 0) continue;
        bool escapes = false;
        for (size_t i = 0; i < fn.blocks.size() && !escapes; ++i) if (!members.count(static_cast<int>(i)))
            for (const auto& ins : fn.blocks[i]->instructions)
                for (auto it = std::sregex_iterator(ins.opcode.begin(), ins.opcode.end(), valuePattern); it != std::sregex_iterator(); ++it)
                    if (defs.count(it->str())) { escapes = true; break; }
        if (escapes) continue;
        // 按完整标签改写，避免把 %opt.10 当作 %opt.1 一起替换。
        Names redirect;
        redirect["%" + fn.blocks[head]->name] = "%" + fn.blocks[exit]->name;
        for (int p : outsidePred) {
            auto& term = fn.blocks[p]->instructions.back().opcode;
            term = substitute(term, redirect);
        }
        prune(fn);
        return true;
    }
    return false;
}
}
void optimizeModule(ModuleIR& module) {
    for (auto& fn : module.functions) {
        prune(fn);
        promoteMemory(fn);
        promoteLocal(fn);
    }
    // Run a local fixed point before inlining so that the inliner sees the
    // smallest useful bodies and callers expose constants and dead branches.
    for (auto& fn : module.functions) {
        for (int round = 0; round < 100; ++round) {
            bool changed = simplify(fn); changed = prune(fn) || changed;
            changed = bypassJump(fn) || changed;
            changed = mergeBlocks(fn) || changed;
            changed = optimizeAdvanced(fn) || changed; changed = dce(fn) || changed;
            changed = removeDeadLoops(fn) || changed;
            if (!changed) break;
        }
    }
    inlineFunctions(module);
    for (auto& fn : module.functions) {
        turnTailCallsIntoLoop(fn);
        for (int round = 0; round < 100; ++round) {
            bool changed = simplify(fn); changed = prune(fn) || changed;
            changed = bypassJump(fn) || changed;
            changed = mergeBlocks(fn) || changed;
            changed = optimizeAdvanced(fn) || changed; changed = dce(fn) || changed;
            changed = removeDeadLoops(fn) || changed;
            if (!changed) break;
        }
        optimizeCountedLoops(fn);
        simplify(fn);
        prune(fn);
        dce(fn);
        layoutBlocks(fn);
    }
}
}
