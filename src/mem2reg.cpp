#include "mem2reg.h"
#include "optimizer_util.h"
#include <algorithm>
#include <functional>
#include <map>
#include <queue>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace toyir {
namespace {
using IndexSet = std::set<int>;
using Names = detail::Names;
using detail::resolve;
using detail::substitute;
using CFG = detail::Graph;
const std::regex token(R"(%[A-Za-z0-9_.$]+)");
const std::regex& load = detail::loadI32Pattern();
const std::regex& store = detail::storeI32Pattern();
struct Phi { std::string result; std::map<int, std::string> incoming; };
}
void promoteMemory(FunctionIR& fn) {
    if (fn.blocks.empty()) return;
    // Existing phi nodes require edge-aware rewriting, so leave such input unchanged.
    for (const auto& b : fn.blocks) for (const auto& ins : b->instructions)
        if (ins.opcode.compare(0, 4, "phi ") == 0) return;
    const int n = static_cast<int>(fn.blocks.size());
    CFG cfg(fn);
    for (int i = 1; i < n; ++i) if (cfg.idom[i] < 0) return;
    std::set<std::string> slots, usedNames;
    for (const auto& b : fn.blocks) for (const auto& ins : b->instructions) {
        if (!ins.result.empty()) usedNames.insert(ins.result);
        for (auto it = std::sregex_iterator(ins.opcode.begin(), ins.opcode.end(), token); it != std::sregex_iterator(); ++it) usedNames.insert(it->str());
    }
    for (const auto& ins : fn.blocks[0]->instructions) if (ins.opcode == "alloca i32") slots.insert(ins.result);
    // Only nonescaping scalar slots with direct load/store uses are candidates.
    for (const auto& b : fn.blocks) for (const auto& ins : b->instructions) {
        std::smatch m; std::string address;
        if (std::regex_match(ins.opcode, m, load)) address = m[1];
        else if (std::regex_match(ins.opcode, m, store)) address = m[2];
        for (auto it = std::sregex_iterator(ins.opcode.begin(), ins.opcode.end(), token); it != std::sregex_iterator(); ++it)
            if (slots.count(it->str()) && (it->str() != address || (std::regex_match(ins.opcode, m, store) && m[1] == it->str()))) slots.erase(it->str());
    }
    std::map<std::string, IndexSet> defs;
    std::map<std::string, std::vector<bool>> liveIn;
    for (auto it = slots.begin(); it != slots.end();) {
        const std::string slot = *it;
        std::vector<bool> use(n, false), def(n, false), in(n, false), out(n, false);
        for (int i = 0; i < n; ++i) for (const auto& ins : fn.blocks[i]->instructions) {
            std::smatch m;
            if (std::regex_match(ins.opcode, m, load) && m[1] == slot && !def[i]) use[i] = true;
            if (std::regex_match(ins.opcode, m, store) && m[2] == slot) { def[i] = true; defs[slot].insert(i); }
        }
        bool change;
        do {
            change = false;
            for (int i = n - 1; i >= 0; --i) {
                bool newOut = false; for (int s : cfg.succ[i]) newOut = newOut || in[s];
                bool newIn = use[i] || (newOut && !def[i]);
                if (newOut != out[i] || newIn != in[i]) { out[i] = newOut; in[i] = newIn; change = true; }
            }
        } while (change);
        // Definite assignment: entry starts undefined, other blocks start at top.
        std::vector<bool> assignedIn(n, true), assignedOut(n, true); assignedIn[0] = false; assignedOut[0] = def[0];
        do {
            change = false;
            for (int i = 1; i < n; ++i) {
                bool yes = true; for (int p : cfg.pred[i]) yes = yes && assignedOut[p];
                bool after = yes || def[i];
                if (assignedIn[i] != yes || assignedOut[i] != after) { assignedIn[i] = yes; assignedOut[i] = after; change = true; }
            }
        } while (change);
        bool safe = true;
        for (int i = 0; i < n; ++i) if (use[i] && !assignedIn[i]) safe = false;
        if (!safe) { defs.erase(slot); it = slots.erase(it); continue; }
        liveIn[slot] = in; ++it;
    }
    // Pruned SSA avoids phi nodes where the variable is not live.
    std::vector<std::map<std::string, Phi>> phis(n);
    int counter = 0;
    for (const auto& slot : slots) {
        std::queue<int> work; IndexSet queued = defs[slot], inserted;
        for (int d : defs[slot]) work.push(d);
        while (!work.empty()) {
            const int b = work.front(); work.pop();
            for (int target : cfg.frontier[b]) if (liveIn[slot][target] && inserted.insert(target).second) {
                std::string name;
                do { name = "%m2r." + std::to_string(counter++); } while (usedNames.count(name));
                usedNames.insert(name); phis[target][slot].result = name;
                if (queued.insert(target).second) work.push(target);
            }
        }
    }
    Names aliases; std::map<std::string, std::vector<std::string>> stack;
    std::function<void(int)> rename = [&](int b) {
        std::map<std::string, size_t> sizes;
        for (const auto& slot : slots) sizes[slot] = stack[slot].size();
        for (const auto& p : phis[b]) stack[p.first].push_back(p.second.result);
        std::vector<Instruction> kept;
        for (auto ins : fn.blocks[b]->instructions) {
            if (ins.opcode == "alloca i32" && slots.count(ins.result)) continue;
            ins.opcode = substitute(ins.opcode, aliases);
            std::smatch m;
            if (std::regex_match(ins.opcode, m, store) && slots.count(m[2])) { stack[m[2]].push_back(resolve(m[1], aliases)); continue; }
            if (std::regex_match(ins.opcode, m, load) && slots.count(m[1])) { aliases[ins.result] = stack[m[1]].back(); continue; }
            kept.push_back(ins);
        }
        fn.blocks[b]->instructions.swap(kept);
        for (int s : cfg.succ[b]) for (auto& p : phis[s]) p.second.incoming[b] = resolve(stack[p.first].back(), aliases);
        for (int child : cfg.children[b]) rename(child);
        for (const auto& slot : slots) stack[slot].resize(sizes[slot]);
    };
    rename(0);
    for (int b = 0; b < n; ++b) {
        std::vector<Instruction> prefix;
        for (const auto& p : phis[b]) {
            std::string text = "phi i32 "; bool first = true;
            for (const auto& incoming : p.second.incoming) {
                if (!first) text += ", ";
                first = false;
                text += "[ " + resolve(incoming.second, aliases) + ", %" + fn.blocks[incoming.first]->name + " ]";
            }
            prefix.push_back({p.second.result, text});
        }
        for (auto ins : fn.blocks[b]->instructions) { ins.opcode = substitute(ins.opcode, aliases); prefix.push_back(ins); }
        fn.blocks[b]->instructions.swap(prefix);
    }
}
}
