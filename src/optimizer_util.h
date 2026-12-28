#pragma once
#include "ir.h"
#include <algorithm>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace toyir {
namespace detail {
using Set = std::set<int>;
using Names = std::map<std::string, std::string>;
inline const std::regex& loadI32Pattern() {
    static const std::regex pattern(R"(^load i32, ptr (%[A-Za-z0-9_.$]+)$)");
    return pattern;
}
inline const std::regex& storeI32Pattern() {
    static const std::regex pattern(R"(^store i32 ([^,]+), ptr (%[A-Za-z0-9_.$]+)$)");
    return pattern;
}
inline std::string resolve(std::string value, const Names& aliases) {
    std::set<std::string> seen;
    while (aliases.count(value) && seen.insert(value).second) value = aliases.at(value);
    return value;
}
inline std::string substitute(const std::string& text, const Names& aliases) {
    static const std::regex valuePattern(R"(%[A-Za-z0-9_.$]+)");
    std::string out;
    size_t offset = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), valuePattern); it != std::sregex_iterator(); ++it) {
        const size_t pos = static_cast<size_t>(it->position());
        out += text.substr(offset, pos - offset) + resolve(it->str(), aliases);
        offset = pos + static_cast<size_t>(it->length());
    }
    return out + text.substr(offset);
}
struct Graph {
    std::vector<Set> pred, succ, dom, children, frontier;
    std::vector<int> idom;
    explicit Graph(const FunctionIR& fn) {
        static const std::regex labelPattern(R"(label %([A-Za-z0-9_.$]+))");
        int n = static_cast<int>(fn.blocks.size()); pred.resize(n); succ.resize(n); dom.resize(n); children.resize(n); frontier.resize(n); idom.assign(n, -1);
        if (!n) return;
        std::map<std::string, int> ids; for (int i = 0; i < n; ++i) ids[fn.blocks[i]->name] = i;
        for (int i = 0; i < n; ++i) if (!fn.blocks[i]->instructions.empty()) {
            auto s = fn.blocks[i]->instructions.back().opcode;
            for (auto it = std::sregex_iterator(s.begin(), s.end(), labelPattern); it != std::sregex_iterator(); ++it) {
                auto v = ids.find((*it)[1]); if (v != ids.end()) { succ[i].insert(v->second); pred[v->second].insert(i); }
            }
        }
        Set all; for (int i = 0; i < n; ++i) all.insert(i);
        dom[0].insert(0); for (int i = 1; i < n; ++i) dom[i] = all;
        bool changed;
        do {
            changed = false;
            for (int i = 1; i < n; ++i) {
                if (pred[i].empty()) continue;
                Set next = all;
                for (int p : pred[i]) { Set v; std::set_intersection(next.begin(), next.end(), dom[p].begin(), dom[p].end(), std::inserter(v,v.end())); next.swap(v); }
                next.insert(i); if (next != dom[i]) { dom[i].swap(next); changed = true; }
            }
        } while (changed);
        for (int i = 1; i < n; ++i) for (int d : dom[i]) {
            if (d == i) continue;
            bool closest = true;
            for (int o : dom[i]) if (o != i && o != d && !dom[d].count(o)) { closest = false; break; }
            if (closest) { idom[i] = d; children[d].insert(i); break; }
        }
        for (int i = 0; i < n; ++i) if (pred[i].size() >= 2)
            for (int p : pred[i]) for (int runner = p; runner != idom[i] && runner >= 0; runner = idom[runner]) frontier[runner].insert(i);
    }
};
inline std::map<int, Set> naturalLoops(const Graph& graph) {
    std::map<int, Set> loops;
    for (size_t tail = 0; tail < graph.succ.size(); ++tail) {
        for (int head : graph.succ[tail]) {
            if (!graph.dom[tail].count(head)) continue;
            Set members{head, static_cast<int>(tail)};
            std::vector<int> work;
            if (static_cast<int>(tail) != head) work.push_back(static_cast<int>(tail));
            while (!work.empty()) {
                int block = work.back(); work.pop_back();
                for (int pred : graph.pred[block])
                    if (members.insert(pred).second && pred != head) work.push_back(pred);
            }
            loops[head].insert(members.begin(), members.end());
        }
    }
    return loops;
}
}}
