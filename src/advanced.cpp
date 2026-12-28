#include "advanced.h"
#include "optimizer_util.h"
#include <algorithm>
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
// LICM is deliberately restricted to operations that cannot trap or observe
// memory.  In particular, division/remainder must stay in the loop unless a
// later pass proves their safety; hoisting them would make a zero-trip loop
// execute a division by zero.
const std::regex pureRx(R"(^(add|sub|mul|icmp|zext|sext|trunc|shl|lshr|ashr|and|or|xor) .+$)");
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
bool strength(FunctionIR& fn) {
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
                    int k = 0; while ((1LL << k) != d) ++k;
                    const std::string sign = fresh(names, counter), bias = fresh(names, counter), adjusted = fresh(names, counter);
                    out.push_back({sign, "ashr i32 " + x + ", 31"});
                    out.push_back({bias, "and i32 " + sign + ", " + std::to_string(d - 1)});
                    out.push_back({adjusted, "add i32 " + x + ", " + bias});
                    if (operation == "sdiv") ins.opcode = "ashr i32 " + adjusted + ", " + std::to_string(k);
                    else {
                        const std::string quotient = fresh(names, counter), product = fresh(names, counter);
                        out.push_back({quotient, "ashr i32 " + adjusted + ", " + std::to_string(k)});
                        out.push_back({product, "shl i32 " + quotient + ", " + std::to_string(k)});
                        ins.opcode = "sub i32 " + x + ", " + product;
                    }
                    changed = true;
                } else if (d != 0 && d != 1 && d != -1 && d >= -2147483648LL && d <= 2147483647LL) {
                    // floor(2^32 / |d|) gives an estimate at most one below
                    // floor(|x| / |d|); correct it from the remainder.
                    const long long magnitude = d < 0 ? -d : d;
                    const unsigned long long reciprocal = 4294967296ULL / static_cast<unsigned long long>(magnitude);
                    const std::string wide = fresh(names, counter), sign = fresh(names, counter);
                    const std::string bits = fresh(names, counter), absolute = fresh(names, counter);
                    const std::string product = fresh(names, counter), estimate = fresh(names, counter);
                    const std::string qtimes = fresh(names, counter), rem = fresh(names, counter);
                    const std::string correction = fresh(names, counter), carry = fresh(names, counter);
                    const std::string qabs = fresh(names, counter), signedbits = fresh(names, counter);
                    const std::string signedq = fresh(names, counter);
                    out.push_back({wide, "sext i32 " + x + " to i64"});
                    out.push_back({sign, "ashr i64 " + wide + ", 63"});
                    out.push_back({bits, "xor i64 " + wide + ", " + sign});
                    out.push_back({absolute, "sub i64 " + bits + ", " + sign});
                    out.push_back({product, "mul i64 " + absolute + ", " + std::to_string(reciprocal)});
                    out.push_back({estimate, "lshr i64 " + product + ", 32"});
                    out.push_back({qtimes, "mul i64 " + estimate + ", " + std::to_string(magnitude)});
                    out.push_back({rem, "sub i64 " + absolute + ", " + qtimes});
                    out.push_back({correction, "icmp sge i64 " + rem + ", " + std::to_string(magnitude)});
                    out.push_back({carry, "zext i1 " + correction + " to i64"});
                    out.push_back({qabs, "add i64 " + estimate + ", " + carry});
                    out.push_back({signedbits, "xor i64 " + qabs + ", " + sign});
                    out.push_back({signedq, "sub i64 " + signedbits + ", " + sign});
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

bool inlineFunctions(ModuleIR& module) {
    std::map<std::string, FunctionIR*> functions;
    for (auto& fn : module.functions) functions[fn.name] = &fn;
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
        int counter = 0, budget = 100;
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
                    if (!legal || !returns || count > 35 || static_cast<int>(count) > budget || ii + 1 >= original->instructions.size()) continue;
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
