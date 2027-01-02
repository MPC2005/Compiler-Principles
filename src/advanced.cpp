#include "advanced.h"
#include "optimizer_util.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <queue>
#include <regex>
#include <set>
#include <sstream>
#include <vector>

namespace toyir {
namespace {
using Set = std::set<int>;
using Map = detail::Names;
using detail::Graph;
using detail::resolve;
using detail::substitute;
const std::regex valueRx(R"(%[A-Za-z0-9_.$]+)");
const std::regex labelRx(R"(label %([A-Za-z0-9_.$]+))");
// 取余延后到循环展开之后才降低。正整数常量除数排除了除零和 INT_MIN % -1，
// 因而在此之前也能安全地复用结果、移到循环外。
const std::regex pureRx(R"(^((add|sub|mul|icmp|zext|sext|trunc|shl|lshr|ashr|and|or|xor) .+|srem i32 [^,]+, [1-9][0-9]*)$)");
const std::regex callRx(R"(^call (i32|void) @([A-Za-z_][A-Za-z0-9_]*)\((.*)\)$)");
const std::regex mulRx(R"(^mul i32 ([^,]+), ([^,]+)$)");
const std::regex commutativeRx(R"(^(add|mul) i32 ([^,]+), ([^,]+)$)");
std::string expressionKey(const std::string& opcode) {
    std::smatch m;
    if (std::regex_match(opcode, m, commutativeRx) && m[2].str() > m[3].str())
        return m[1].str() + " i32 " + m[3].str() + ", " + m[2].str();
    return opcode;
}
const std::regex divRx(R"(^(sdiv|srem) i32 ([^,]+), (-?[0-9]+)$)");
// A clone mapping is simultaneous: caller names must not be interpreted as
// additional callee names, even when their spelling happens to match.
std::string renameOnce(const std::string& s, const Map& m) {
    std::string out; size_t offset = 0;
    for (auto i = std::sregex_iterator(s.begin(), s.end(), valueRx); i != std::sregex_iterator(); ++i) {
        const size_t at = static_cast<size_t>(i->position());
        auto found = m.find(i->str());
        out += s.substr(offset, at - offset) + (found == m.end() ? i->str() : found->second);
        offset = at + static_cast<size_t>(i->length());
    }
    return out + s.substr(offset);
}
std::set<std::string> allNames(const FunctionIR& fn) {
    std::set<std::string> names;
    for (const auto& b : fn.blocks) {
        names.insert("%" + b->name);
        for (const auto& i : b->instructions) {
            names.insert(i.result);
            for (auto it = std::sregex_iterator(i.opcode.begin(), i.opcode.end(), valueRx); it != std::sregex_iterator(); ++it) names.insert(it->str());
        }
    }
    for (size_t i = 0; i < fn.parameters.size(); ++i) names.insert("%arg" + std::to_string(i));
    return names;
}
std::string fresh(std::set<std::string>& names, int& counter) {
    std::string s; do { s = "%opt." + std::to_string(counter++); } while (names.count(s)); names.insert(s); return s;
}
bool cse(FunctionIR& fn) {
    if (fn.blocks.empty()) return false;
    Graph g(fn); Map aliases; bool changed = false;
    // 两个分支都计算同一表达式时，只在分叉前计算一次。
    // 两个块都只有这一个前驱，且 SSA 操作数完全相同，因此输入在分叉前已可用。
    // 接下来的支配树遍历会同时消除另一分支和汇合点的重复计算。
    for (size_t b = 0; b < fn.blocks.size(); ++b) {
        if (g.succ[b].size() != 2) continue;
        int left = *g.succ[b].begin(), right = *g.succ[b].rbegin();
        if (!left || !right || g.pred[left].size() != 1 || g.pred[right].size() != 1) continue;
        std::set<std::string> keys;
        for (const auto& ins : fn.blocks[right]->instructions)
            if (!ins.result.empty() && std::regex_match(ins.opcode, pureRx))
                keys.insert(expressionKey(ins.opcode));
        auto& arm = fn.blocks[left]->instructions;
        auto& parent = fn.blocks[b]->instructions;
        for (auto it = arm.begin(); it != arm.end();) {
            if (!keys.erase(expressionKey(it->opcode))) { ++it; continue; }
            // 保持块尾的比较与跳转相邻。若操作数来自比较链则放在跳转前。
            size_t pos = parent.size()-1;
            while (pos && (parent[pos-1].opcode.find("icmp ") == 0 ||
                           parent[pos-1].opcode.find("zext ") == 0) &&
                   it->opcode.find(parent[pos-1].result) == std::string::npos) --pos;
            parent.insert(parent.begin()+pos, *it);
            it = arm.erase(it);
            changed = true;
        }
    }
    std::function<void(int, Map)> visit = [&](int b, Map exprs) {
        std::vector<Instruction> keep;
        for (auto ins : fn.blocks[b]->instructions) {
            ins.opcode = substitute(ins.opcode, aliases);
            if (!ins.result.empty() && std::regex_match(ins.opcode, pureRx)) {
                const std::string key = expressionKey(ins.opcode);
                auto found = exprs.find(key);
                if (found != exprs.end()) { aliases[ins.result] = resolve(found->second, aliases); changed = true; continue; }
                exprs[key] = ins.result;
            }
            keep.push_back(ins);
        }
        fn.blocks[b]->instructions.swap(keep);
        for (int child : g.children[b]) visit(child, exprs);
    };
    visit(0, Map());
    for (auto& b : fn.blocks) for (auto& ins : b->instructions) ins.opcode = substitute(ins.opcode, aliases);
    return changed;
}
bool addPreheader(FunctionIR& fn) {
    if (fn.blocks.empty()) return false;
    Graph graph(fn);
    const auto loops = detail::naturalLoops(graph);
    const std::regex incoming(R"(\[\s*([^,\s]+)\s*,\s*%([^\]\s]+)\s*\])");
    auto names = allNames(fn); int counter = 0;
    for (const auto& entry : loops) {
        const int head = entry.first; if (head == 0) continue;
        Set outside; for (int p : graph.pred[head]) if (!entry.second.count(p)) outside.insert(p);
        if (outside.empty()) continue;
        if (outside.size() == 1 && graph.succ[*outside.begin()].size() == 1) continue;
        auto pre = std::make_shared<BasicBlock>(); pre->name = fresh(names, counter).substr(1); pre->terminated = true;
        std::set<std::string> outsideNames; for (int p : outside) outsideNames.insert(fn.blocks[p]->name);
        std::vector<std::pair<size_t, std::string>> updated;
        bool legal = true;
        for (size_t i = 0; i < fn.blocks[head]->instructions.size(); ++i) {
            const auto& ins = fn.blocks[head]->instructions[i];
            if (ins.opcode.compare(0, 4, "phi ") != 0) break;
            if (ins.opcode.compare(0, 8, "phi i32 ") != 0) { legal = false; break; }
            std::vector<std::pair<std::string, std::string>> outer, inner;
            for (auto it = std::sregex_iterator(ins.opcode.begin(), ins.opcode.end(), incoming); it != std::sregex_iterator(); ++it) {
                std::pair<std::string, std::string> item((*it)[1], (*it)[2]);
                (outsideNames.count(item.second) ? outer : inner).push_back(item);
            }
            if (outer.size() != outside.size()) { legal = false; break; }
            std::string value = outer.front().first;
            bool same = true; for (const auto& item : outer) if (item.first != value) same = false;
            if (!same) {
                value = fresh(names, counter); std::string op = "phi i32 ";
                for (size_t k = 0; k < outer.size(); ++k) { if (k) op += ", "; op += "[ " + outer[k].first + ", %" + outer[k].second + " ]"; }
                pre->instructions.push_back({value, op});
            }
            inner.emplace_back(value, pre->name); std::string op = "phi i32 ";
            for (size_t k = 0; k < inner.size(); ++k) { if (k) op += ", "; op += "[ " + inner[k].first + ", %" + inner[k].second + " ]"; }
            updated.emplace_back(i, op);
        }
        if (!legal) continue;
        pre->instructions.push_back({"", "br label %" + fn.blocks[head]->name});
        for (const auto& item : updated) fn.blocks[head]->instructions[item.first].opcode = item.second;
        Map redirect; redirect["%" + fn.blocks[head]->name] = "%" + pre->name;
        for (int p : outside) fn.blocks[p]->instructions.back().opcode = substitute(fn.blocks[p]->instructions.back().opcode, redirect);
        fn.blocks.push_back(pre);
        return true;
    }
    return false;
}
bool licm(FunctionIR& fn) {
    if (fn.blocks.empty()) return false;
    Graph g(fn); bool changed = false;
    const auto loops = detail::naturalLoops(g);
    for (const auto& entry : loops) {
        int head = entry.first; const Set& loop = entry.second; Set outside;
        for (int p : g.pred[head]) if (!loop.count(p)) outside.insert(p);
        // A unique unconditional predecessor is already a safe preheader.
        if (outside.size() != 1) continue;
        int pre = *outside.begin();
        if (g.succ[pre].size() != 1 || fn.blocks[pre]->instructions.empty()) continue;
        std::map<std::string, int> definition;
        for (int b : loop) for (const auto& ins : fn.blocks[b]->instructions) if (!ins.result.empty()) definition[ins.result] = b;
        std::set<std::string> invariant; std::vector<Instruction> hoisted;
        bool pass;
        do {
            pass = false;
            for (int b : loop) {
                auto& items = fn.blocks[b]->instructions;
                for (auto it = items.begin(); it != items.end();) {
                    if (it->result.empty() || !std::regex_match(it->opcode, pureRx)) { ++it; continue; }
                    bool safe = true;
                    for (auto v = std::sregex_iterator(it->opcode.begin(), it->opcode.end(), valueRx); v != std::sregex_iterator(); ++v) {
                        auto def = definition.find(v->str());
                        if (def != definition.end() && !invariant.count(v->str())) { safe = false; break; }
                    }
                    if (!safe) { ++it; continue; }
                    invariant.insert(it->result); hoisted.push_back(*it); it = items.erase(it); pass = true; changed = true;
                }
            }
        } while (pass);
        auto& dest = fn.blocks[pre]->instructions;
        dest.insert(dest.end() - 1, hoisted.begin(), hoisted.end());
    }
    return changed;
}
// 奇数 d 在 32 位整数环中有乘法逆元。每轮令 d*inv 的低位
// 等于 1 的位数翻倍，5 轮后低 32 位为 1。无符号运算允许回绕。
long long inverseOdd(uint32_t d) {
    uint32_t inv = 1;
    for (int i = 0; i < 5; ++i) inv *= 2u - d * inv;
    return inv <= INT32_MAX ? inv : inv - 4294967296LL;
}

bool strength(FunctionIR& fn, bool finish = false) {
    // 如果余数只用于判断是否整除，就不需要计算负余数的符号。
    std::set<std::string> needsExactValue;
    static const std::regex zeroTest(R"(^icmp (eq|ne) i32 (%[^,]+), 0$)");
    Map divisibility;
    for (const auto& block : fn.blocks) {
        for (const auto& ins : block->instructions) {
            if (std::regex_match(ins.opcode, zeroTest)) continue;
            for (std::sregex_iterator it(ins.opcode.begin(), ins.opcode.end(), valueRx), end; it != end; ++it)
                needsExactValue.insert(it->str());
        }
    }
    bool changed = false; int counter = 0; auto names = allNames(fn);
    for (auto& block : fn.blocks) {
        std::vector<Instruction> out;
        for (auto ins : block->instructions) {
            std::smatch m;
            if (std::regex_match(ins.opcode, m, mulRx)) {
                std::string value = m[1], constant = m[2];
                char* end = nullptr;
                long long d = std::strtoll(constant.c_str(), &end, 10);
                if (*end || end == constant.c_str()) {
                    value = m[2]; constant = m[1];
                    d = std::strtoll(constant.c_str(), &end, 10);
                }
                if (end != constant.c_str() && !*end && ((d > 1 && d <= 1073741824LL && (d & (d - 1)) == 0) || d == -2147483648LL)) {
                    int k = 0; const long long power = d == -2147483648LL ? 2147483648LL : d;
                    while ((1LL << k) != power) ++k;
                    ins.opcode = "shl i32 " + value + ", " + std::to_string(k); changed = true;
                } else if (end != constant.c_str() && !*end &&
                           (d == 3 || d == 5 || d == 7 || d == 9 || d == 10 || d == 15)) {
                    // A small set of short addition-chain expansions.  These
                    // preserve the low 32-bit ToyC semantics and avoid
                    // exploding code for arbitrary constants.
                    const std::string s1 = fresh(names, counter);
                    int shift = 0; std::string op;
                    if (d == 3) { shift = 1; op = "add"; }
                    else if (d == 5) { shift = 2; op = "add"; }
                    else if (d == 7) { shift = 3; op = "sub"; }
                    else if (d == 9) { shift = 3; op = "add"; }
                    else if (d == 10) { shift = 1; op = "add"; }
                    else { shift = 4; op = "sub"; }
                    out.push_back({s1, "shl i32 " + value + ", " + std::to_string(shift)});
                    if (d == 10) {
                        const std::string s2 = fresh(names, counter);
                        out.push_back({s2, "shl i32 " + value + ", 3"});
                        ins.opcode = "add i32 " + s2 + ", " + s1;
                    } else {
                        ins.opcode = op + " i32 " + s1 + ", " + value;
                    }
                    changed = true;
                }
            } else if (std::regex_match(ins.opcode, m, divRx)) {
                const std::string operation = m[1], x = m[2]; long long d = std::strtoll(m[3].str().c_str(), nullptr, 10);
                if (d > 1 && d <= 1073741824LL && (d & (d - 1)) == 0) {
                    if (operation == "srem" && !needsExactValue.count(ins.result)) {
                        ins.opcode = "and i32 " + x + ", " + std::to_string(d - 1);
                        out.push_back(ins);
                        changed = true;
                        continue;
                    }
                    int k = 0; while ((1LL << k) != d) ++k;
                    const std::string sign = fresh(names, counter), bias = fresh(names, counter), adjusted = fresh(names, counter);
                    out.push_back({sign, "ashr i32 " + x + ", 31"});
                    out.push_back({bias, "and i32 " + sign + ", " + std::to_string(d - 1)});
                    out.push_back({adjusted, "add i32 " + x + ", " + bias});
                    if (operation == "sdiv") ins.opcode = "ashr i32 " + adjusted + ", " + std::to_string(k);
                    else {
                        // 取低 k 位后撤销偏移，负数余数仍和被除数同号。
                        const std::string low = fresh(names, counter);
                        out.push_back({low, "and i32 " + adjusted + ", " + std::to_string(d - 1)});
                        ins.opcode = "sub i32 " + low + ", " + bias;
                    }
                    changed = true;
                } else if (d != 0 && d != 1 && d != -1 && d >= -2147483648LL && d <= 2147483647LL) {
                    if (operation == "srem" && d > 1 && d % 2 && !needsExactValue.count(ins.result)) {
                        // x 是 d 的倍数，等价于 x*inv 落在合法商的区间 [-q,q]。
                        // 将区间平移到 INT_MIN 开始，只需一次有符号比较。
                        long long q = INT32_MAX / d;
                        auto product = fresh(names, counter);
                        out.push_back({product, "mul i32 " + x + ", " + std::to_string(inverseOdd(d))});
                        ins.opcode = "add i32 " + product + ", " + std::to_string(q + INT32_MIN);
                        divisibility[ins.result] = std::to_string(2*q + INT32_MIN + 1);
                        out.push_back(ins);
                        changed = true;
                        continue;
                    }
                    // 先保留取余的语义，循环展开合并之后再用乘法替代除法。
                    if (!finish && operation == "srem" && d > 1) {
                        out.push_back(ins);
                        continue;
                    }
                    // 用略大于 1/|d| 的定点数做乘法。位数足够时，误差小于
                    // 1/|d|，不会跨过下一个整数。负数向下取整后再加 1。
                    const long long magnitude = d < 0 ? -d : d;
                    int k = 0;
                    while ((1LL << k) < magnitude) ++k;
                    const int shift = 31 + k;
                    // 即使整除也加 1，让负整数商的修正规则一致。
                    // |x|=2^31 且除数为 2 的幂时误差恰为 1/|d|，此时整除。
                    const long long reciprocal = (1LL << shift) / magnitude + 1;
                    const std::string wide = fresh(names, counter), sign = fresh(names, counter);
                    const std::string product = fresh(names, counter), estimate = fresh(names, counter);
                    const std::string signedq = fresh(names, counter);
                    out.push_back({wide, "sext i32 " + x + " to i64"});
                    out.push_back({product, "mul i64 " + wide + ", " + std::to_string(reciprocal)});
                    out.push_back({estimate, "ashr i64 " + product + ", " + std::to_string(shift)});
                    out.push_back({sign, "ashr i64 " + wide + ", 63"});
                    out.push_back({signedq, "sub i64 " + estimate + ", " + sign});
                    std::string finalq = signedq;
                    if (d < 0) {
                        finalq = fresh(names, counter);
                        out.push_back({finalq, "sub i64 0, " + signedq});
                    }
                    if (operation == "sdiv") ins.opcode = "trunc i64 " + finalq + " to i32";
                    else {
                        const std::string q32 = fresh(names, counter), qd = fresh(names, counter);
                        out.push_back({q32, "trunc i64 " + finalq + " to i32"});
                        out.push_back({qd, "mul i32 " + q32 + ", " + std::to_string(d)});
                        ins.opcode = "sub i32 " + x + ", " + qd;
                    }
                    changed = true;
                }
            }
            out.push_back(ins);
        }
        block->instructions.swap(out);
    }
    if (!divisibility.empty()) for (auto& block : fn.blocks) for (auto& ins : block->instructions) {
        std::smatch m;
        if (!std::regex_match(ins.opcode, m, zeroTest) || !divisibility.count(m[2])) continue;
        std::string pred = m[1] == "eq" ? "slt" : "sge";
        ins.opcode = "icmp " + pred + " i32 " + m[2].str() + ", " + divisibility.at(m[2]);
    }
    return changed;
}
std::vector<std::string> arguments(const std::string& text) {
    std::vector<std::string> result; std::stringstream in(text); std::string arg;
    while (std::getline(in, arg, ',')) {
        const size_t start = arg.find_first_not_of(" \t"); if (start == std::string::npos) continue;
        arg = arg.substr(start); if (arg.compare(0, 4, "i32 ") != 0) return std::vector<std::string>(1, "!");
        result.push_back(arg.substr(4));
    }
    return result;
}
}

// 在分配寄存器前把直接尾递归改成循环。参数更新由 Phi 并行完成，
// 没变的参数一直保留原值，不用每轮绕道 a0、a1 等参数寄存器。
void turnTailCallsIntoLoop(FunctionIR& fn) {
    if (fn.blocks.empty()) return;
    auto header = fn.blocks.front();
    if (header->instructions.empty() || header->instructions.front().opcode.find("phi ") == 0) return;

    std::map<std::string, std::vector<std::string>> tails;
    for (const auto& block : fn.blocks) {
        const auto& code = block->instructions;
        for (const auto& ins : code)
            if (ins.opcode.find("alloca ") == 0) return;
        if (code.size() < 2) continue;
        const auto& call = code[code.size()-2];
        std::smatch match;
        if (!std::regex_match(call.opcode, match, callRx) || match[2] != fn.name) continue;
        std::string ret = match[1] == "void" ? "ret void" : "ret i32 " + call.result;
        if (code.back().opcode != ret) continue;
        auto args = arguments(match[3]);
        if (args.size() != fn.parameters.size()) return;
        tails[block->name] = args;
    }
    if (tails.empty()) return;

    int counter = 0;
    auto names = allNames(fn);
    auto start = std::make_shared<BasicBlock>();
    start->name = fresh(names, counter).substr(1);
    start->instructions.push_back({"", "br label %" + header->name});
    start->terminated = true;
    Map updates;
    for (size_t i = 0; i < fn.parameters.size(); ++i) {
        std::string arg = "%arg" + std::to_string(i);
        for (const auto& tail : tails) {
            if (tail.second[i] == arg) continue;
            updates[arg] = fresh(names, counter);
            break;
        }
    }
    for (auto& block : fn.blocks) {
        auto& code = block->instructions;
        if (tails.count(block->name)) {
            code.pop_back();
            code.back() = {"", "br label %" + header->name};
        }
        for (auto& ins : code) ins.opcode = renameOnce(ins.opcode, updates);
    }
    std::vector<Instruction> phis;
    for (size_t i = 0; i < fn.parameters.size(); ++i) {
        std::string arg = "%arg" + std::to_string(i);
        if (!updates.count(arg)) continue;
        std::string phi = "phi i32 [ " + arg + ", %" + start->name + " ]";
        for (const auto& tail : tails)
            phi += ", [ " + renameOnce(tail.second[i], updates) + ", %" + tail.first + " ]";
        phis.push_back({updates.at(arg), phi});
    }
    header->instructions.insert(header->instructions.begin(), phis.begin(), phis.end());
    fn.blocks.insert(fn.blocks.begin(), start);
}

bool inlineFunctions(ModuleIR& module) {
    std::map<std::string, FunctionIR*> functions;
    for (auto& fn : module.functions) functions[fn.name] = &fn;
    // 外层循环反复调用尾递归函数时，先消除自调用，使小函数能走已有的内联流程。
    // 部分递归和相互递归仍由下面的调用图检查排除。
    std::set<std::string> calledInLoop;
    for (const auto& fn : module.functions) {
        if (fn.blocks.empty()) continue;
        Graph graph(fn);
        for (const auto& loop : detail::naturalLoops(graph)) {
            for (int b : loop.second) {
                for (const auto& ins : fn.blocks[b]->instructions) {
                    std::smatch m;
                    if (std::regex_match(ins.opcode, m, callRx) && m[2] != fn.name)
                        calledInLoop.insert(m[2]);
                }
            }
        }
    }
    for (auto& fn : module.functions)
        if (calledInLoop.count(fn.name)) turnTailCallsIntoLoop(fn);

    std::map<std::string, std::set<std::string>> calls;
    for (const auto& fn : module.functions) for (const auto& b : fn.blocks) for (const auto& ins : b->instructions) {
        std::smatch m; if (std::regex_match(ins.opcode, m, callRx) && functions.count(m[2])) calls[fn.name].insert(m[2]);
    }
    auto recursive = [&](const std::string& name) {
        std::set<std::string> seen; std::vector<std::string> work(calls[name].begin(), calls[name].end());
        while (!work.empty()) { std::string v = work.back(); work.pop_back(); if (v == name) return true; if (!seen.insert(v).second) continue; for (const auto& next : calls[v]) work.push_back(next); }
        return false;
    };
    bool changed = false;
    for (auto& fn : module.functions) {
        int counter = 0, budget = 240;
        auto names = allNames(fn);
        // Restart after each insertion: block vectors and call-site iterators change.
        bool inserted = true;
        while (inserted && budget > 0) {
            inserted = false;
            for (size_t bi = 0; bi < fn.blocks.size() && !inserted; ++bi) {
                auto original = fn.blocks[bi];
                for (size_t ii = 0; ii < original->instructions.size() && !inserted; ++ii) {
                    const Instruction call = original->instructions[ii];
                    std::smatch match;
                    if (!std::regex_match(call.opcode, match, callRx) || !functions.count(match[2])) continue;
                    FunctionIR& callee = *functions[match[2]];
                    const auto args = arguments(match[3]);
                    if (callee.name == fn.name || recursive(callee.name) || args.size() != callee.parameters.size() || callee.blocks.empty()) continue;
                    size_t count = 0, returns = 0; bool legal = true;
                    for (const auto& cb : callee.blocks) for (const auto& ins : cb->instructions) {
                        ++count;
                        if (ins.opcode.compare(0, 7, "alloca ") == 0 || ins.opcode.compare(0, 5, "load ") == 0 || ins.opcode.compare(0, 6, "store ") == 0) legal = false;
                        if (ins.opcode.compare(0, 4, "ret ") == 0) {
                            ++returns;
                            if ((match[1] == "i32" && ins.opcode.compare(0, 8, "ret i32 ") != 0) || (match[1] == "void" && ins.opcode != "ret void")) legal = false;
                        }
                    }
                    if (!legal || !returns || count > 72 || static_cast<int>(count) > budget || ii + 1 >= original->instructions.size()) continue;
                    Map rename;
                    for (size_t j = 0; j < args.size(); ++j) rename["%arg" + std::to_string(j)] = args[j];
                    for (const auto& cb : callee.blocks) rename["%" + cb->name] = fresh(names, counter);
                    for (const auto& cb : callee.blocks) for (const auto& ins : cb->instructions)
                        if (!ins.result.empty()) rename[ins.result] = fresh(names, counter);
                    const std::string continuation = fresh(names, counter);
                    std::vector<std::shared_ptr<BasicBlock>> clones;
                    std::vector<std::pair<std::string, std::string>> incoming;
                    for (const auto& cb : callee.blocks) {
                        auto clone = std::make_shared<BasicBlock>();
                        clone->name = rename["%" + cb->name].substr(1); clone->terminated = true;
                        for (auto ins : cb->instructions) {
                            if (ins.opcode.compare(0, 4, "ret ") == 0) {
                                if (ins.opcode.compare(0, 8, "ret i32 ") == 0) incoming.emplace_back(renameOnce(ins.opcode.substr(8), rename), clone->name);
                                ins.opcode = "br label " + continuation;
                            } else {
                                ins.opcode = renameOnce(ins.opcode, rename);
                                if (!ins.result.empty()) ins.result = rename[ins.result];
                            }
                            clone->instructions.push_back(ins);
                        }
                        clones.push_back(clone);
                    }
                    auto resume = std::make_shared<BasicBlock>(); resume->name = continuation.substr(1); resume->terminated = original->terminated;
                    Map resultAlias;
                    if (!call.result.empty()) {
                        if (incoming.size() == 1) resultAlias[call.result] = incoming.front().first;
                        else {
                            const std::string result = fresh(names, counter); std::string phi = "phi i32 ";
                            for (size_t k = 0; k < incoming.size(); ++k) {
                                if (k) phi += ", ";
                                phi += "[ " + incoming[k].first + ", %" + incoming[k].second + " ]";
                            }
                            resume->instructions.push_back({result, phi}); resultAlias[call.result] = result;
                        }
                    }
                    resume->instructions.insert(resume->instructions.end(), original->instructions.begin() + static_cast<std::ptrdiff_t>(ii + 1), original->instructions.end());
                    original->instructions.erase(original->instructions.begin() + static_cast<std::ptrdiff_t>(ii), original->instructions.end());
                    original->instructions.push_back({"", "br label " + rename["%" + callee.blocks[0]->name]}); original->terminated = true;
                    // Successor phis previously entered from the split block; the
                    // original terminator now resides in the continuation block.
                    std::set<std::string> successors;
                    const std::string tail = resume->instructions.back().opcode;
                    for (auto it = std::sregex_iterator(tail.begin(), tail.end(), labelRx); it != std::sregex_iterator(); ++it) successors.insert((*it)[1]);
                    for (auto& successor : fn.blocks) if (successors.count(successor->name)) {
                        Map edge; edge["%" + original->name] = continuation;
                        for (auto& ins : successor->instructions) if (ins.opcode.compare(0, 4, "phi ") == 0) ins.opcode = substitute(ins.opcode, edge);
                    }
                    fn.blocks.insert(fn.blocks.begin() + static_cast<std::ptrdiff_t>(bi + 1), clones.begin(), clones.end());
                    fn.blocks.insert(fn.blocks.begin() + static_cast<std::ptrdiff_t>(bi + 1 + clones.size()), resume);
                    if (!resultAlias.empty()) for (auto& block : fn.blocks) for (auto& ins : block->instructions) ins.opcode = substitute(ins.opcode, resultAlias);
                    budget -= static_cast<int>(count); inserted = changed = true;
                }
            }
        }
    }
    return changed;
}
bool optimizeAdvanced(FunctionIR& fn) { bool changed = cse(fn); changed = addPreheader(fn) || changed; changed = licm(fn) || changed; changed = strength(fn) || changed; return changed; }
namespace {
struct LoopValue {
    std::string name, initial, next;
};

Instruction loopPhi(const LoopValue& v, const std::string& before, const std::string& body) {
    return {v.name, "phi i32 [ " + v.initial + ", %" + before + " ], [ " + v.next + ", %" + body + " ]"};
}

// 从 i 开始追踪 i*k。乘法可能已在前面的优化中变成移位、加法或减法。
// 例如 (i<<2)+i 的步长是 4+1，每轮加 5 即可。
void reduceIndex(std::vector<Instruction>& body, std::vector<LoopValue>& values,
                 const std::string& index, std::set<std::string>& names, int& counter) {
    std::set<std::string> local;
    for (const auto& v : values) local.insert(v.name);
    for (const auto& ins : body) local.insert(ins.result);

    Map scale, base;
    scale[index] = "1";
    static const std::regex binary(R"(^(mul|shl|add|sub) i32 ([^,]+), (.+)$)");
    for (const auto& ins : body) {
        std::smatch m;
        if (!std::regex_match(ins.opcode, m, binary)) continue;
        std::string op = m[1], x = m[2], y = m[3];
        if ((op == "mul" || op == "add") && !scale.count(x)) std::swap(x, y);
        if (!scale.count(x)) continue;
        if (op == "mul" && x == index && !local.count(y)) {
            scale[ins.result] = y;
        } else if (op == "shl" && x == index && y[0] != '%' &&
                   std::stoll(y) >= 0 && std::stoll(y) < 31) {
            scale[ins.result] = std::to_string(1LL << std::stoll(y));
        } else if ((op == "add" || op == "sub") && scale.count(y) &&
                   scale.at(x)[0] != '%' && scale.at(y)[0] != '%') {
            long long left = std::stoll(scale.at(x)), right = std::stoll(scale.at(y));
            long long step = op == "add" ? left + right : left - right;
            if (step >= -2147483648LL && step <= 2147483647LL)
                scale[ins.result] = std::to_string(step);
        } else if (op == "add" && x != index && !local.count(y)) {
            // 带偏移的 i*k+b 不再是纯倍数，单独记录它的初值。
            base[ins.result] = y;
        }
    }

    // 从循环输出反向查找，优先把完整的 i*k+b 换成递推，避免重复维护中间值。
    std::set<std::string> needed;
    for (const auto& v : values) needed.insert(v.next);
    std::vector<Instruction> kept, updates;
    for (int j = static_cast<int>(body.size())-2; j >= 0; --j) {
        const auto& ins = body[j];
        if (!needed.count(ins.result)) continue;
        if ((scale.count(ins.result) || base.count(ins.result)) && values.size() < 6) {
            std::string initial = "0", product = ins.result;
            if (base.count(ins.result)) {
                initial = base.at(ins.result);
                std::smatch m;
                std::regex_match(ins.opcode, m, binary);
                product = m[2] == initial ? m[3].str() : m[2].str();
            }
            std::string next = fresh(names, counter);
            values.push_back({ins.result, initial, next});
            updates.push_back({next, "add i32 " + ins.result + ", " + scale.at(product)});
            continue;
        }
        kept.push_back(ins);
        for (std::sregex_iterator it(ins.opcode.begin(), ins.opcode.end(), valueRx), end; it != end; ++it)
            needed.insert(it->str());
    }
    std::reverse(kept.begin(), kept.end());
    kept.insert(kept.end(), updates.begin(), updates.end());
    kept.push_back(body.back());
    body.swap(kept);
}

// 对线性序列 x = base + i*step，只检查首尾即可确定中间值的范围。
// 用 64 位计算终点，避免 32 位溢出后误认为结果非负。
// 若检查失败，把展开段上限设为 0，交给原循环处理所有迭代。
std::string guardSign(BasicBlock& before, const LoopValue& v, const std::string& step,
                      const std::string& limit, std::set<std::string>& names, int& counter) {
    auto emit = [&](const std::string& op) {
        auto name = fresh(names, counter);
        before.instructions.push_back({name, op});
        return name;
    };
    auto base64 = emit("sext i32 " + v.initial + " to i64");
    auto step64 = emit("sext i32 " + step + " to i64");
    auto n = emit("sext i32 " + limit + " to i64");
    auto lastIndex = emit("sub i64 " + n + ", 1");
    auto delta = emit("mul i64 " + lastIndex + ", " + step64);
    auto last = emit("add i64 " + base64 + ", " + delta);
    auto high = emit("ashr i64 " + last + ", 31");
    auto fits = emit("icmp eq i64 " + high + ", 0");
    auto positive = emit("icmp sge i32 " + v.initial + ", 0");
    auto a = emit("zext i1 " + fits + " to i32");
    auto b = emit("zext i1 " + positive + " to i32");
    auto ok = emit("and i32 " + a + ", " + b);
    return emit("mul i32 " + limit + ", " + ok);
}

// s = (s + term) % d：只有中途的余数无人读取，且四次累加都
// 非负、不会溢出时，才可将前三次取余推迟到第四次一起做。
Map groupedSums(const std::vector<Instruction>& code, const std::vector<LoopValue>& values,
                const std::set<std::string>& zeroSigns, BasicBlock& before,
                std::string& limit, std::set<std::string>& names, int& counter) {
    std::map<std::string, int> uses;
    for (const auto& v : values) ++uses[v.next];
    for (const auto& ins : code)
        for (std::sregex_iterator it(ins.opcode.begin(), ins.opcode.end(), valueRx), end; it != end; ++it)
            ++uses[it->str()];

    // 只记录能够证明落在 [0, upper] 内的项，包括符号修正已为零的掩码。
    std::map<std::string, long long> upper;
    for (const auto& sign : zeroSigns) upper[sign] = 0;
    // 固定上限时，正步长归纳变量的最大值可由初值和总步数估计。
    // 对运行时初值暂按无符号 16 位估计，启用优化前统一验证。
    std::set<std::string> checkInitial;
    if (limit[0] != '%') {
        for (const auto& v : values) for (const auto& ins : code) {
            std::string prefix = "add i32 " + v.name + ", ";
            if (ins.result != v.next || ins.opcode.find(prefix) != 0) continue;
            auto step = ins.opcode.substr(prefix.size());
            if (step[0] == '%' || std::stoll(step) < 0) continue;
            long long base = v.initial[0] == '%' ? 65535 : std::stoll(v.initial);
            if (base < 0) continue;
            long long last = base + std::stoll(limit) * std::stoll(step);
            if (last >= (1LL << 28)) continue;
            upper[v.name] = last;
            if (v.initial[0] == '%') checkInitial.insert(v.initial);
        }
    }
    auto emit = [&](const std::string& op) {
        auto id = fresh(names, counter);
        before.instructions.push_back({id, op});
        return id;
    };
    Map sums, skip;
    std::map<std::string, long long> added;
    static const std::regex binary(R"(^(and|sub|add) i32 ([^,]+), (.+)$)");
    for (const auto& ins : code) {
        std::smatch m;
        if (std::regex_match(ins.opcode, m, binary)) {
            std::string op = m[1], x = m[2], y = m[3];
            if (op == "and" && y[0] != '%' && std::stoll(y) >= 0)
                upper[ins.result] = upper.count(x) && upper[x] == 0 ? 0 : std::stoll(y);
            if (op == "sub" && upper.count(x) && upper.count(y) && upper[y] == 0)
                upper[ins.result] = upper[x];
            if (op == "add" && uses[ins.result] == 1) {
                if (upper.count(x)) std::swap(x, y);
                if (upper.count(y) && added[x] + upper[y] < (1LL << 28)) {
                    sums[ins.result] = sums.count(x) ? sums.at(x) : x;
                    added[ins.result] = added[x] + upper[y];
                }
            }
        }
        if (!std::regex_match(ins.opcode, m, divRx) || m[1] != "srem" ||
            std::stoll(m[3]) > (1LL << 30) || !sums.count(m[2])) continue;
        for (const auto& v : values) {
            if (v.next != ins.result || sums.at(m[2]) != v.name ||
                uses[v.name] != 1 || uses[v.next] != 1) continue;
            // 每组开始时 s < 2^30，四个加数各小于 2^28。首组单独检查。
            if (v.initial[0] == '%') {
                auto high = emit("ashr i32 " + v.initial + ", 30");
                auto ok = emit("icmp eq i32 " + high + ", 0");
                auto flag = emit("zext i1 " + ok + " to i32");
                limit = emit("mul i32 " + limit + ", " + flag);
            } else if (std::stoll(v.initial) < 0 || std::stoll(v.initial) >= (1LL << 30)) continue;
            skip[v.next] = m[2];
        }
    }
    if (!skip.empty() && !checkInitial.empty()) {
        std::string bits = *checkInitial.begin();
        for (const auto& value : checkInitial)
            if (value != bits) bits = emit("or i32 " + bits + ", " + value);
        auto high = emit("ashr i32 " + bits + ", 16");
        auto ok = emit("icmp eq i32 " + high + ", 0");
        auto flag = emit("zext i1 " + ok + " to i32");
        limit = emit("mul i32 " + limit + ", " + flag);
    }
    return skip;
}

// 倒计数循环中，若唯一的状态更新为 x = (k*x + b) % d，
// 连续四次可写为 (k^4*x + (1+k+k^2+k^3)*b) % d。
// 只替换展开段，原来的循环仍负责处理不满足范围检查的输入。
void combineRecurrence(std::vector<Instruction>& code, const std::vector<LoopValue>& values,
                       const std::string& index, const std::string& increment,
                       BasicBlock& before, std::string& limit, std::set<std::string>& names, int& counter) {
    if (values.size() != 2) return;
    const auto& x = values[values[0].name == index ? 1 : 0];
    std::vector<Instruction> ops;
    for (const auto& ins : code)
        if (!ins.result.empty() && ins.result != increment) ops.push_back(ins);
    if (ops.size() < 3 || ops.size() > 4 || ops.back().result != x.next) return;
    std::smatch m;
    if (!std::regex_match(ops.back().opcode, m, divRx) || m[1] != "srem" ||
        m[2] != ops[ops.size()-2].result || std::stoll(m[3]) > 65536) return;
    int k;
    static const std::regex scale(R"(^(shl|mul) i32 ([^,]+), ([1-9])$)");
    if (!std::regex_match(ops[0].opcode, m, scale) || m[2] != x.name) return;
    k = std::stoi(m[3]);
    if (m[1] == "shl") k = 1 << k;
    if (ops.size() == 4) {
        if (ops[1].opcode != "add i32 " + ops[0].result + ", " + x.name) return;
        ++k;
    }
    if (k > 9) return;
    const auto& add = ops[ops.size()-2];
    std::string prefix = "add i32 " + ops[ops.size()-3].result + ", ";
    if (add.opcode.find(prefix) != 0) return;
    std::string b = add.opcode.substr(prefix.size());
    if (b == index || b == x.name) return;
    for (const auto& ins : code) if (ins.result == b) return;

    // 0 <= x,b < 2^16 且 k <= 9 时，四步最大值为 7381 * 65535。
    // 之后每组的 x 都是余数。检查失败时让倒计数上限为 INT_MAX。
    auto emit = [&](const std::string& op) {
        auto id = fresh(names, counter);
        before.instructions.push_back({id, op});
        return id;
    };
    auto bits = emit("or i32 " + x.initial + ", " + b);
    auto high = emit("ashr i32 " + bits + ", 16");
    auto bad = emit("icmp ne i32 " + high + ", 0");
    auto flag = emit("zext i1 " + bad + " to i32");
    auto extra = emit("mul i32 " + flag + ", 2147483644");
    limit = emit("add i32 " + extra + ", 3");
    auto bias = emit("mul i32 " + b + ", " + std::to_string(1+k+k*k+k*k*k));
    auto product = ops[0];
    product.opcode = "mul i32 " + x.name + ", " + std::to_string(k*k*k*k);
    auto sum = add;
    sum.opcode = "add i32 " + product.result + ", " + bias;
    for (const auto& ins : code) if (ins.result == increment) {
        auto step = ins;
        code = {step, product, sum, ops.back(), code.back()};
        return;
    }
}

// 单个纯计算块组成的循环。除正向计数外，也处理尾递归常用的倒计数。
void unrollFour(BasicBlock& before, BasicBlock& head, BasicBlock& body, FunctionIR& fn,
                std::set<std::string>& names, int& counter) {
    auto& h = head.instructions;
    auto& code = body.instructions;
    if (h.size() < 6 || h.size() > 9 || code.size() < 3 || code.size() > 36) return;
    if (before.instructions.back().opcode != "br label %" + head.name ||
        code.back().opcode != "br label %" + head.name) return;
    for (size_t i = 0; i+1 < code.size(); ++i)
        if (!std::regex_match(code[i].opcode, pureRx)) return;

    size_t count = h.size()-4;
    static const std::regex compare(R"(^icmp (slt|sle|sgt|sge|eq|ne) i32 (%[^,]+), ([^ ]+)$)");
    std::smatch m;
    if (!std::regex_match(h[count].opcode, m, compare)) return;
    std::string op = m[1], index = m[2], bound = m[3];
    if (h[count+1].opcode != "zext i1 " + h[count].result + " to i32" ||
        h[count+2].opcode != "icmp ne i32 " + h[count+1].result + ", 0") return;
    const std::string branch = "br i1 " + h[count+2].result + ", label %";
    if (h.back().opcode.find(branch) != 0) return;
    const bool onTrue = h.back().opcode.find(branch + body.name + ", label %") == 0;
    if (!onTrue) {
        static const Map inverse = {{"sle","sgt"},{"sgt","sle"},{"eq","ne"},
                                    {"ne","eq"},{"slt","sge"},{"sge","slt"}};
        op = inverse.at(op);
    }
    bool down = op == "sgt" || op == "ne";
    if (down && bound != "0") return;
    if (!down && op != "slt" && op != "sle") return;
    bool fixed = !down && bound[0] != '%';
    if (fixed && (std::stoll(bound) < 16 || std::stoll(bound) > 2147483647LL)) return;
    if (op == "sle") {
        if (!fixed || std::stoll(bound) == 2147483647LL) return;
        bound = std::to_string(std::stoll(bound)+1);
    }

    std::vector<LoopValue> values;
    static const std::regex pairRx(R"(\[ ([^,]+), %([^ ]+) \])");
    std::string increment, start;
    for (size_t i = 0; i < count; ++i) {
        const auto& ins = h[i];
        if (ins.opcode.find("phi i32 ") != 0 || ins.result == bound) return;
        LoopValue v{ins.result, "", ""};
        for (std::sregex_iterator it(ins.opcode.begin(), ins.opcode.end(), pairRx), end; it != end; ++it) {
            if ((*it)[2] == before.name) v.initial = (*it)[1];
            if ((*it)[2] == body.name) v.next = (*it)[1];
        }
        if (v.initial.empty() || v.next.empty()) return;
        if (v.name == index) { increment = v.next; start = v.initial; }
        values.push_back(v);
    }
    if (!down && start != "0" && !(fixed && start == "1")) return;
    bool unitStep = false;
    std::string stepOp = down ? "sub i32 " : "add i32 ";
    for (const auto& ins : code)
        if (ins.result == increment && ins.opcode == stepOp + index + ", 1") unitStep = true;
    if (!unitStep) return;

    // 条件块的临时比较结果不能被循环体引用。
    for (const auto& ins : code)
        for (std::sregex_iterator it(ins.opcode.begin(), ins.opcode.end(), valueRx), end; it != end; ++it)
            for (size_t k = count; k < count+3; ++k) if (it->str() == h[k].result) return;
    for (const auto& v : values)
        for (size_t k = count; k < count+3; ++k) if (v.next == h[k].result) return;

    if (!down && start == "0") reduceIndex(code, values, index, names, counter);
    auto test = std::make_shared<BasicBlock>();
    auto batch = std::make_shared<BasicBlock>();
    test->name = fresh(names, counter).substr(1);
    batch->name = fresh(names, counter).substr(1);
    test->terminated = batch->terminated = true;
    // 向下取整到 4 的倍数。负上限仍为负数，两段循环都会跳过。
    std::string limit;
    if (down) {
        // 计数器至少为 4 才执行整组，余下的交还给原来的判断。
        limit = "3";
        before.instructions.pop_back();
    } else if (fixed) {
        long long begin = std::stoll(start);
        limit = std::to_string(begin + (std::stoll(bound) - begin) / 4 * 4);
        before.instructions.pop_back();
    } else {
        limit = fresh(names, counter);
        before.instructions.back() = {limit, "and i32 " + bound + ", -4"};
    }
    // 非负数对 2 的幂取模只需掩码。仅对 reduceIndex 新增的递推量检查范围。
    std::set<std::string> zeroSigns;
    for (const auto& ins : code) {
        if (ins.opcode == "ashr i32 " + index + ", 31") zeroSigns.insert(ins.result);
        for (size_t k = count; k < values.size(); ++k) {
            const auto& v = values[k];
            if (ins.opcode != "ashr i32 " + v.name + ", 31") continue;
            for (const auto& update : code) {
                if (update.result != v.next) continue;
                std::string step = update.opcode.substr(update.opcode.find(", ") + 2);
                limit = guardSign(before, v, step, limit, names, counter);
                zeroSigns.insert(ins.result);
            }
        }
    }
    Map skip;
    if (!down) skip = groupedSums(code, values, zeroSigns, before, limit, names, counter);
    auto expanded = code;
    if (down) combineRecurrence(expanded, values, index, increment, before, limit, names, counter);
    const bool combined = down && limit != "3";
    // 固定执行 4 的倍数次且没有动态回退时，倒计数一定恰好到 0。
    const bool exactDown = down && !combined && start[0] != '%' &&
                           std::stoll(start) >= 0 && std::stoll(start) % 4 == 0;
    if (exactDown) limit = "0";
    before.instructions.push_back({"", "br label %" + test->name});

    Map first;
    for (const auto& v : values) first[v.name] = fresh(names, counter);
    Map current = first;
    for (int round = 0; round < 4; ++round) {
        Map renamed = current;
        for (size_t j = 0; j+1 < expanded.size(); ++j) {
            const auto& ins = expanded[j];
            if (combined && round < 3 && ins.result != increment) continue;
            if (round < 3 && skip.count(ins.result)) {
                renamed[ins.result] = renamed.at(skip.at(ins.result));
                continue;
            }
            if (zeroSigns.count(ins.result)) {
                renamed[ins.result] = "0";
                continue;
            }
            std::string result = fresh(names, counter);
            // 直接用本组起点算 i+1 ... i+4，未用到的中间计数由 DCE 消除。
            std::string op = renameOnce(ins.opcode, renamed);
            if (ins.result == increment)
                op = stepOp + first.at(index) + ", " + std::to_string(round+1);
            batch->instructions.push_back({result, op});
            renamed[ins.result] = result;
        }
        // 先算好这一轮所有结果，再同时更新下一轮的输入，支持变量交换。
        for (const auto& v : values) {
            if (combined && round < 3 && v.name != index) continue;
            current[v.name] = renameOnce(v.next, renamed);
        }
    }
    batch->instructions.push_back({"", "br label %" + test->name});
    std::vector<Instruction> tail;
    for (const auto& v : values) {
        test->instructions.push_back(loopPhi({first.at(v.name), v.initial, current.at(v.name)}, before.name, batch->name));
        tail.push_back(loopPhi({v.name, first.at(v.name), v.next}, test->name, body.name));
    }
    std::string cond = fresh(names, counter);
    std::string check = down ? "icmp sgt i32 " : "icmp slt i32 ";
    test->instructions.push_back({cond, check + first.at(index) + ", " + limit});
    test->instructions.push_back({"", "br i1 " + cond + ", label %" + batch->name + ", label %" + head.name});
    // 原循环处理剩余的 0~3 次，出口仍然使用原来的变量名。
    tail.insert(tail.end(), h.begin()+count, h.end());
    h.swap(tail);
    // 已知正上限恰好是 4 的倍数时没有尾部迭代，直接走原来的退出边。
    if ((fixed && onTrue && limit == bound) || exactDown) {
        const auto& br = h.back().opcode;
        const std::string exit = onTrue ? br.substr(br.rfind("label %"))
            : br.substr(br.find("label %"), br.rfind(", label %") - br.find("label %"));
        h.back().opcode = "br " + exit;
    }
    fn.blocks.push_back(test);
    fn.blocks.push_back(batch);
}
}

void optimizeCountedLoops(FunctionIR& fn) {
    if (fn.blocks.empty()) return;
    Graph graph(fn);
    auto names = allNames(fn);
    int counter = 0;
    for (const auto& loop : detail::naturalLoops(graph)) {
        int head = loop.first;
        if (loop.second.size() != 2 || graph.pred[head].size() != 2) continue;
        int body = -1, before = -1;
        for (int p : graph.pred[head]) {
            if (loop.second.count(p)) body = p;
            else before = p;
        }
        if (before < 0 || body < 0 || body == head || graph.pred[body].size() != 1) continue;
        unrollFour(*fn.blocks[before], *fn.blocks[head], *fn.blocks[body], fn, names, counter);
    }
    strength(fn, true);
}

void layoutBlocks(FunctionIR& fn) {
    if (fn.blocks.size() < 2) return;
    Graph graph(fn);
    struct Edge { int from, to, weight; };
    std::vector<Edge> edges;
    const int n = static_cast<int>(fn.blocks.size());
    for (int from = 0; from < n; ++from) for (int to : graph.succ[from]) {
        int weight = graph.dom[from].count(to) ? 10 : 1;
        if (to < from) weight *= 2;
        edges.push_back({from, to, weight});
    }
    std::stable_sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b) {
        return a.weight > b.weight;
    });
    std::vector<std::vector<int>> chains(n);
    std::vector<int> owner(n);
    for (int i = 0; i < n; ++i) { chains[i].push_back(i); owner[i] = i; }
    for (const auto& edge : edges) {
        int a = owner[edge.from], b = owner[edge.to];
        if (a == b || chains[a].back() != edge.from || chains[b].front() != edge.to || owner[0] == b) continue;
        for (int block : chains[b]) { chains[a].push_back(block); owner[block] = a; }
        chains[b].clear();
    }
    // With no profile, rank remaining chains by their strongest incident edge.
    std::vector<int> roots;
    for (int i = 0; i < n; ++i) if (!chains[i].empty() && i != owner[0]) roots.push_back(i);
    std::vector<int> heat(n, 0);
    for (const auto& edge : edges) {
        heat[owner[edge.from]] = std::max(heat[owner[edge.from]], edge.weight);
        heat[owner[edge.to]] = std::max(heat[owner[edge.to]], edge.weight);
    }
    std::stable_sort(roots.begin(), roots.end(), [&](int a, int b) { return heat[a] > heat[b]; });
    roots.insert(roots.begin(), owner[0]);
    std::vector<std::shared_ptr<BasicBlock>> order;
    for (int root : roots) for (int block : chains[root]) order.push_back(fn.blocks[block]);
    fn.blocks.swap(order);
}
}
