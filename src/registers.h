#pragma once
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace toyir {

// 每个基本块记录“在本块定义前就需要的值”和“本块定义的值”。
class RegisterAllocator {
    using Values = std::set<std::string>;
    struct Block {
        int first = 0, last = 0;
        Values use, def, liveIn, liveOut;
    };
    struct Interval {
        std::string name;
        int first, last;
    };
    std::map<std::string, Block> blocks;
    std::map<std::string, Interval> ranges;
    std::set<int> calls;
    std::map<std::string, Values> partners;
    int position = 0;

    void touch(const std::string& name, int point) {
        auto& range = ranges.emplace(name, Interval{name, point, point}).first->second;
        range.first = std::min(range.first, point);
        range.last = std::max(range.last, point);
    }

public:
    void argument(const std::string& name) { touch(name, 0); }

    void instruction(const std::string& label, const std::string& result,
                     const std::vector<std::string>& tokens) {
        Block& block = blocks[label];
        // 块入口早于第一条指令。若第一条就是 call，入口活跃值也可能跨调用。
        if (!block.first) block.first = ++position;
        // 先读操作数，再写结果。最后一次读取后允许结果复用源寄存器。
        position += 2;
        block.last = position;
        if (tokens.at(0) == "call") calls.insert(position);
        // phi 的输入在前驱块末尾读取，所有输出在块入口同时定义。
        bool phi = tokens[0] == "phi";
        if (!phi) {
            for (size_t i = 1; i < tokens.size(); ++i) {
                const auto& value = tokens[i];
                if (value[0] != '%' || tokens[i-1] == "label") continue;
                if (!block.def.count(value)) block.use.insert(value);
                touch(value, position - 1);
            }
        }
        if (!result.empty()) {
            block.def.insert(result);
            touch(result, phi ? block.first : position);
        }
    }

    void phiInput(const std::string& pred, const std::string& value, const std::string& dest) {
        // Phi 两端若没有同时活跃，尽量分到同一寄存器。
        partners[value].insert(dest);
        partners[dest].insert(value);
        if (value[0] == '%') blocks.at(pred).liveOut.insert(value);
    }

    std::map<std::string, std::string> allocate(
            const std::map<std::string, Values>& predecessors, const Values& addresses) {
        // 从后继往前传递，直到循环中的活跃集合也不再变化。
        bool changed = true;
        while (changed) {
            changed = false;
            for (auto& entry : blocks) {
                Block& b = entry.second;
                b.liveIn = b.use;
                for (const auto& value : b.liveOut)
                    if (!b.def.count(value)) b.liveIn.insert(value);
                auto preds = predecessors.find(entry.first);
                if (preds == predecessors.end()) continue;
                for (const auto& pred : preds->second) {
                    auto& out = blocks.at(pred).liveOut;
                    size_t old = out.size();
                    out.insert(b.liveIn.begin(), b.liveIn.end());
                    if (out.size() != old) changed = true;
                }
            }
        }
        for (const auto& entry : blocks) {
            const Block& b = entry.second;
            for (const auto& v : b.liveIn) touch(v, b.first);
            for (const auto& v : b.liveOut) touch(v, b.last);
        }

        std::vector<Interval> order;
        for (const auto& item : ranges)
            if (!addresses.count(item.first)) order.push_back(item.second);
        std::sort(order.begin(), order.end(), [](const Interval& a, const Interval& b) {
            return a.first < b.first || (a.first == b.first && a.last < b.last);
        });

        // 线性扫描。t0~t2 和 t6 留给指令生成，s0 是帧指针。
        std::vector<std::string> pool = {"t3", "t4", "t5"};
        for (int i = 1; i <= 11; ++i) pool.push_back("s" + std::to_string(i));
        std::map<std::string, Interval> busy;
        std::map<std::string, std::string> assigned;
        for (const auto& value : order) {
            auto call = calls.upper_bound(value.first);
            bool crossesCall = call != calls.end() && *call < value.last;
            std::string chosen;
            std::string freeReg;
            int latest = value.last;
            for (const auto& reg : pool) {
                if (crossesCall && reg[0] == 't') continue;
                if (!busy.count(reg) || busy.at(reg).last < value.first) {
                    if (freeReg.empty()) freeReg = reg;
                    if (busy.count(reg) && partners[value.name].count(busy.at(reg).name)) {
                        freeReg = reg;
                        break;
                    }
                    continue;
                }
                // 全满时，把结束最晚的值放到栈上。此时还没有输出汇编。
                if (busy.at(reg).last > latest) {
                    latest = busy.at(reg).last;
                    chosen = reg;
                }
            }
            if (!freeReg.empty()) chosen = freeReg;
            if (chosen.empty()) continue;
            if (busy.count(chosen) && busy.at(chosen).last >= value.first)
                assigned.erase(busy.at(chosen).name);
            assigned[value.name] = chosen;
            busy[chosen] = value;
        }
        return assigned;
    }
};
}
