#include "codegen.h"
#include "registers.h"
#include "optimizer_util.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace toyir {
namespace {
std::vector<std::string> words(const std::string& text) {
    std::string normalized = text;
    for (char& c : normalized) {
        if (c == ',' || c == '(' || c == ')') c = ' ';
    }
    std::istringstream input(normalized);
    std::vector<std::string> result;
    std::string word;
    while (input >> word) result.push_back(word);
    return result;
}

// 只检查紧邻的两行，标签和函数调用自然会隔开匹配窗口。
std::string peephole(const std::string& assembly) {
    std::istringstream input(assembly);
    std::ostringstream output;
    std::string previous, current;
    while (std::getline(input, current)) {
        if (previous.find("    j ") == 0 && current == previous.substr(6) + ":")
            previous.clear();
        if (current.find("    mv ") == 0) {
            auto v = words(current);
            if (v[1] == v[2] || previous == "    mv " + v[2] + ", " + v[1])
                continue;
        }
        // lw 后立即把同一值写回原栈槽，内存不会改变。
        if (current.find("    sw ") == 0 && current.find("(s0)") != std::string::npos &&
            previous == "    lw " + current.substr(7))
            continue;
        if (!previous.empty()) output << previous << '\n';
        previous = current;
    }
    if (!previous.empty()) output << previous << '\n';
    return output.str();
}

class Backend {
    bool optimize;
    std::map<std::string, int> uses;
    std::map<std::string, std::string> constants;
    std::map<std::string, std::string> regs;
    std::map<std::string, int> saved;
    std::ostringstream output;
    std::map<std::string, int> slots;
    std::set<std::string> addresses;
    std::set<std::string> wide_values;
    std::set<std::string> labels;
    struct PhiCopy {
        std::string source;
        std::string destination;
        int temporary;
    };
    struct Edge {
        std::string predecessor;
        std::string destination;
        std::string label;
        std::vector<PhiCopy> copies;
    };
    std::map<std::pair<std::string, std::string>, Edge> phi_edges;
    std::string current_block;
    std::string next_block;
    std::string function_name;
    std::string epilogue;
    int frame_size = 0;
    int next_slot = 0;

    void line(const std::string& text) { output << "    " << text << '\n'; }
    static bool immediateFits(int offset) { return offset >= -2048 && offset <= 2047; }
    static int align16(int n) { return (n + 15) / 16 * 16; }
    void allocate(const std::string& name) {
        if (name.empty() || name[0] != '%') throw std::runtime_error("invalid value name: " + name);
        if (!slots.emplace(name, next_slot).second) throw std::runtime_error("duplicate value: " + name);
        next_slot += 8;
    }
    int slot(const std::string& name) const {
        auto found = slots.find(name);
        if (found == slots.end()) throw std::runtime_error("unknown value: " + name);
        return found->second;
    }
    void adjustSp(int amount) {
        if (!amount) return;
        if (immediateFits(amount)) line("addi sp, sp, " + std::to_string(amount));
        else {
            line("li t6, " + std::to_string(amount));
            line("add sp, sp, t6");
        }
    }
    void memory(const std::string& op, const std::string& reg,
                int offset, const std::string& base) {
        if (immediateFits(offset)) {
            line(op + " " + reg + ", " + std::to_string(offset) + "(" + base + ")");
        } else {
            line("li t6, " + std::to_string(offset));
            line("add t6, " + base + ", t6");
            line(op + " " + reg + ", 0(t6)");
        }
    }
    void loadValue(const std::string& value, const std::string& reg, bool wide = false) {
        if (!value.empty() && value[0] == '%') {
            if (addresses.count(value)) throw std::runtime_error("address used as integer: " + value);
            if (regs.count(value)) {
                if (regs.at(value) != reg) line("mv " + reg + ", " + regs.at(value));
                return;
            }
            memory(wide_values.count(value) ? "ld" : "lw", reg, slot(value), "s0");
        } else {
            if (value.empty()) throw std::runtime_error("empty integer operand");
            size_t consumed = 0;
            long long number;
            try { number = std::stoll(value, &consumed, 10); }
            catch (const std::exception&) { throw std::runtime_error("invalid integer: " + value); }
            if (consumed != value.size()) throw std::runtime_error("invalid integer: " + value);
            line("li " + reg + ", " + value);
            if (!wide && (!optimize || number < -2147483648LL || number > 2147483647LL)) line("addiw " + reg + ", " + reg + ", 0");
        }
    }
    void saveValue(const std::string& value, const std::string& reg) {
        if (addresses.count(value)) throw std::runtime_error("cannot overwrite address: " + value);
        if (regs.count(value)) {
            if (regs.at(value) != reg) line("mv " + regs.at(value) + ", " + reg);
            return;
        }
        memory(wide_values.count(value) ? "sd" : "sw", reg, slot(value), "s0");
    }
    int addressSlot(const std::string& value) const {
        if (!addresses.count(value)) throw std::runtime_error("unknown local address: " + value);
        return slot(value);
    }
    std::string target(const std::string& value) const {
        if (value.empty() || value[0] != '%' || !labels.count(value.substr(1)))
            throw std::runtime_error("unknown branch target: " + value);
        const auto edge = phi_edges.find({current_block, value.substr(1)});
        if (edge != phi_edges.end()) return edge->second.label;
        return ".L" + function_name + "_" + value.substr(1);
    }
    void call(const Instruction& ins, const std::vector<std::string>& v) {
        if (v.size() < 3 || (v[1] != "i32" && v[1] != "void") ||
            v[2].empty() || v[2][0] != '@' || (v.size() - 3) % 2 != 0)
            throw std::runtime_error("invalid call: " + ins.opcode);
        if ((v[1] == "void") != ins.result.empty())
            throw std::runtime_error("call result does not match return type: " + ins.opcode);
        std::vector<std::string> args;
        for (size_t i = 3; i < v.size(); i += 2) {
            if (v[i] != "i32") throw std::runtime_error("unsupported call argument: " + v[i]);
            args.push_back(v[i + 1]);
        }
        const int stack_bytes = align16(static_cast<int>(args.size() > 8 ? args.size() - 8 : 0) * 8);
        adjustSp(-stack_bytes);
        for (size_t i = 8; i < args.size(); ++i) {
            loadValue(args[i], "t0");
            memory("sd", "t0", static_cast<int>((i - 8) * 8), "sp");
        }
        for (size_t i = 0; i < args.size() && i < 8; ++i) {
            loadValue(args[i], "a" + std::to_string(i));
        }
        line("call " + v[2].substr(1));
        adjustSp(stack_bytes);
        if (!ins.result.empty()) saveValue(ins.result, "a0");
    }
    std::string operand(const std::string& value, const std::string& scratch, bool wide) {
        if (regs.count(value)) return regs.at(value);
        if (optimize && value == "0") return "zero";
        if (constants.count(value)) {
            long long n = std::stoll(value);
            if (wide || (n >= -2147483648LL && n <= 2147483647LL)) return constants.at(value);
        }
        loadValue(value, scratch, wide);
        return scratch;
    }

    void binaryOp(const Instruction& ins, const std::vector<std::string>& v,
                  const std::string& op, bool wide) {
        std::string left = operand(v[2], "t0", wide);
        std::string dest = regs.count(ins.result) ? regs.at(ins.result) : "t2";
        std::string immediate;
        long long n = 0;
        if (optimize && v[3][0] != '%') {
            n = std::stoll(v[3]);
            if (op == "subw" && n >= -2047 && n <= 2048) {
                immediate = "addiw";
                n = -n;
            } else if (n >= -2048 && n <= 2047) {
                if (op == "addw") immediate = "addiw";
                if (op == "add") immediate = "addi";
                if (op == "and" || op == "or" || op == "xor") immediate = op + "i";
            }
            if (n >= 0 && n < (wide ? 64 : 32)) {
                if (op == "sllw") immediate = "slliw";
                if (op == "sraw") immediate = "sraiw";
                if (op == "srlw") immediate = "srliw";
                if (op == "sll" || op == "sra" || op == "srl") immediate = op + "i";
            }
        }
        if (!immediate.empty()) {
            line(immediate + " " + dest + ", " + left + ", " + std::to_string(n));
        } else {
            std::string right = operand(v[3], "t1", wide);
            line(op + " " + dest + ", " + left + ", " + right);
        }
        saveValue(ins.result, dest);
    }

    void instruction(const Instruction& ins) {
        const auto v = words(ins.opcode);
        if (v.empty()) throw std::runtime_error("empty instruction");
        const std::string& op = v[0];
        if (op == "phi") return; // Copies are emitted on each incoming edge.
        if (op == "alloca" && v.size() == 2 && v[1] == "i32") return;
        if (op == "store" && v.size() == 5 && v[1] == "i32" && v[3] == "ptr") {
            loadValue(v[2], "t0");
            memory("sw", "t0", addressSlot(v[4]), "s0");
            return;
        }
        if (op == "load" && v.size() == 4 && v[1] == "i32" && v[2] == "ptr") {
            memory("lw", "t0", addressSlot(v[3]), "s0");
            saveValue(ins.result, "t0");
            return;
        }
        if (op == "ret" && v.size() == 2 && v[1] == "void") {
            line("j " + epilogue);
            return;
        }
        if (op == "ret" && v.size() == 3 && v[1] == "i32") {
            loadValue(v[2], "a0");
            line("j " + epilogue);
            return;
        }
        if (op == "br" && v.size() == 3 && v[1] == "label") {
            const std::string destination = target(v[2]);
            if (destination != next_block) line("j " + destination);
            return;
        }
        if (op == "br" && v.size() == 7 && v[1] == "i1" &&
            v[3] == "label" && v[5] == "label") {
            std::string condition = operand(v[2], "t0", false);
            line("bnez " + condition + ", " + target(v[4]));
            const std::string destination = target(v[6]);
            if (destination != next_block) line("j " + destination);
            return;
        }
        if (op == "call") { call(ins, v); return; }
        if (op == "zext" && v.size() == 5 && v[1] == "i1" &&
            v[3] == "to" && (v[4] == "i32" || v[4] == "i64")) {
            saveValue(ins.result, operand(v[2], "t0", false));
            return;
        }
        if ((op == "sext" || op == "trunc") && v.size() == 5 && v[3] == "to" &&
            ((op == "sext" && v[1] == "i32" && v[4] == "i64") ||
             (op == "trunc" && v[1] == "i64" && v[4] == "i32"))) {
            std::string src = operand(v[2], "t0", op == "trunc");
            if (op == "trunc") {
                std::string dest = regs.count(ins.result) ? regs.at(ins.result) : "t0";
                line("addiw " + dest + ", " + src + ", 0");
                saveValue(ins.result, dest);
            } else saveValue(ins.result, src);
            return;
        }
        if (op == "icmp" && v.size() == 5 && (v[2] == "i32" || v[2] == "i64")) {
            loadValue(v[3], "t0", v[2] == "i64");
            loadValue(v[4], "t1", v[2] == "i64");
            const auto& cmp = v[1];
            if (cmp == "eq" || cmp == "ne") {
                line("xor t2, t0, t1");
                line(std::string(cmp == "eq" ? "seqz" : "snez") + " t2, t2");
            } else if (cmp == "slt") line("slt t2, t0, t1");
            else if (cmp == "sgt") line("slt t2, t1, t0");
            else if (cmp == "sle") { line("slt t2, t1, t0"); line("xori t2, t2, 1"); }
            else if (cmp == "sge") { line("slt t2, t0, t1"); line("xori t2, t2, 1"); }
            else throw std::runtime_error("unsupported comparison: " + cmp);
            saveValue(ins.result, "t2");
            return;
        }
        static const std::map<std::string, std::string> binary = {
            {"add", "addw"}, {"sub", "subw"}, {"mul", "mulw"},
            {"sdiv", "divw"}, {"srem", "remw"}, {"and", "and"},
            {"or", "or"}, {"xor", "xor"}, {"shl", "sllw"}, {"lshr", "srlw"}, {"ashr", "sraw"}
        };
        auto operation = binary.find(op);
        if (operation != binary.end() && v.size() == 4 && v[1] == "i32") {
            binaryOp(ins, v, operation->second, false);
            return;
        }
        static const std::map<std::string, std::string> binary64 = {
            {"add", "add"}, {"sub", "sub"}, {"mul", "mul"}, {"and", "and"},
            {"or", "or"}, {"xor", "xor"}, {"shl", "sll"}, {"lshr", "srl"}, {"ashr", "sra"}
        };
        auto operation64 = binary64.find(op);
        if (operation64 != binary64.end() && v.size() == 4 && v[1] == "i64") {
            binaryOp(ins, v, operation64->second, true);
            return;
        }
        throw std::runtime_error("unsupported IR instruction in " + function_name + ": " + ins.opcode);
    }
    // 物理位置相同的 Phi 输入不用搬运。对于 a<-b, c<-a 这样的依赖，
    // 先写不再被读取的 c。若剩下的是环，仍交给 emitCopies 暂存。
    void simplifyCopies() {
        auto location = [&](const std::string& value) {
            return regs.count(value) ? regs.at(value) : value;
        };
        for (auto it = phi_edges.begin(); it != phi_edges.end();) {
            auto& copies = it->second.copies;
            std::map<std::string, int> readers;
            std::map<std::string, PhiCopy> pending;
            for (const auto& copy : copies) {
                auto from = location(copy.source), to = location(copy.destination);
                if (from == to) continue;
                ++readers[from];
                pending.emplace(to, copy);
            }
            if (pending.empty()) {
                it = phi_edges.erase(it);
                continue;
            }
            copies.clear();
            std::vector<std::string> ready;
            for (const auto& item : pending)
                if (!readers[item.first]) ready.push_back(item.first);
            while (!ready.empty()) {
                auto dest = ready.back();
                ready.pop_back();
                copies.push_back(pending.at(dest));
                pending.erase(dest);
                auto src = location(copies.back().source);
                if (--readers[src] == 0 && pending.count(src)) ready.push_back(src);
            }
            for (const auto& item : pending) copies.push_back(item.second);
            ++it;
        }
    }

    // 顺序复制时，前面的写入不能破坏后面仍要读取的值。
    bool needsStaging(const Edge& edge) const {
        std::set<std::string> written;
        for (const auto& copy : edge.copies) {
            if (regs.count(copy.source) && written.count(regs.at(copy.source))) return true;
            if (!regs.count(copy.source) && written.count(copy.source)) return true;
            // 每个溢出值独占一个栈槽，可以用它的名字代表该位置。
            written.insert(regs.count(copy.destination) ? regs.at(copy.destination) : copy.destination);
        }
        return false;
    }

    void emitCopies(const Edge& edge) {
        if (optimize && !needsStaging(edge)) {
            for (const auto& copy : edge.copies)
                saveValue(copy.destination, operand(copy.source, "t0", false));
            return;
        }
        // 交换等情况先读完再写。参数寄存器不参与分配，在边上可作临时寄存器。
        bool useArgs = optimize && edge.copies.size() <= 8;
        for (size_t i = 0; i < edge.copies.size(); ++i) {
            const auto& copy = edge.copies[i];
            if (useArgs) loadValue(copy.source, "a" + std::to_string(i));
            else {
                loadValue(copy.source, "t0");
                memory("sw", "t0", copy.temporary, "s0");
            }
        }
        for (size_t i = 0; i < edge.copies.size(); ++i) {
            const auto& copy = edge.copies[i];
            if (useArgs) saveValue(copy.destination, "a" + std::to_string(i));
            else {
                memory("lw", "t0", copy.temporary, "s0");
                saveValue(copy.destination, "t0");
            }
        }
    }

    // 仅合并连续、结果只用一次的比较链，避免删掉其他地方需要的值。
    bool fusedBranch(const std::vector<Instruction>& code, size_t i) {
        if (code.size() - i != 4 && code.size() - i != 2) return false;
        auto cmp = words(code[i].opcode);
        auto br = words(code.back().opcode);
        if (cmp.size() != 5 || cmp[0] != "icmp" || br.size() != 7 || br[0] != "br")
            return false;
        if (uses[code[i].result] != 1) return false;
        if (code.size() - i == 4) {
            const auto& ext = code[i+1];
            const auto& test = code[i+2];
            if (ext.opcode != "zext i1 " + code[i].result + " to i32" ||
                test.opcode != "icmp ne i32 " + ext.result + ", 0" ||
                uses[ext.result] != 1 || uses[test.result] != 1) return false;
        }
        if (br[2] != code[code.size()-2].result) return false;
        std::string yes = target(br[4]), no = target(br[6]);
        std::string left = operand(cmp[3], "t0", cmp[2] == "i64");
        std::string right = operand(cmp[4], "t1", cmp[2] == "i64");
        if (cmp[1] == "sgt" || cmp[1] == "sle") std::swap(left, right);
        bool equal = cmp[1] == "eq" || cmp[1] == "ne";
        bool invert = cmp[1] == "ne" || cmp[1] == "sge" || cmp[1] == "sle";
        // 真分支紧跟当前块时，反转条件，让它自然顺序执行。
        if (yes == next_block) {
            std::swap(yes, no);
            invert = !invert;
        }
        std::string op = equal ? (invert ? "bne" : "beq") : (invert ? "bge" : "blt");
        line(op + " " + left + ", " + right + ", " + yes);
        if (no != next_block) line("j " + no);
        return true;
    }

    void emitBlock(const std::vector<Instruction>& code) {
        for (size_t i = 0; i < code.size(); ++i) {
            const auto& ins = code[i];
            if (optimize && fusedBranch(code, i)) return;
            // 唯一出口的块可以在跳转前直接完成 Phi 复制。
            if (optimize && ins.opcode.find("br label %") == 0) {
                auto edge = phi_edges.find({current_block, ins.opcode.substr(10)});
                if (edge != phi_edges.end()) {
                    emitCopies(edge->second);
                    phi_edges.erase(edge);
                }
            }
            instruction(ins);
        }
    }

    // 只使用分配完变量后仍空闲的 s 寄存器，不挤掉任何循环变量。
    // 优先缓存内层循环频繁使用、需要多条指令才能装入的大常量。
    void cacheConstants(const FunctionIR& fn) {
        constants.clear();
        if (saved.size() == 11) return;
        detail::Graph graph(fn);
        std::map<std::string, int> score;
        for (const auto& loop : detail::naturalLoops(graph)) {
            for (int b : loop.second) {
                for (const auto& ins : fn.blocks[b]->instructions) {
                    auto v = words(ins.opcode);
                    if (v.size() == 5 && v[0] == "icmp") v.erase(v.begin());
                    if (v.size() != 4 || (v[1] != "i32" && v[1] != "i64")) continue;
                    for (int i : {2, 3}) {
                        const auto& x = v[i];
                        if (x == "0" || x[0] == '%' || x == "ptr") continue;
                        if (!std::isdigit(static_cast<unsigned char>(x[0])) && x[0] != '-') continue;
                        long long n = std::stoll(x);
                        if (n < -2147483648LL || n > 2147483647LL) {
                            if (v[1] != "i64") continue;
                        }
                        bool small = n >= -2048 && n <= 2047;
                        if (small && i == 3 && v[0] != "mul" && v[0] != "icmp") continue;
                        score[x] += small ? 1 : 4;
                    }
                }
            }
        }
        std::vector<std::pair<int, std::string>> ranked;
        for (const auto& item : score) ranked.push_back({item.second, item.first});
        std::sort(ranked.begin(), ranked.end());
        for (int i = 1; i <= 11 && !ranked.empty(); ++i) {
            std::string reg = "s" + std::to_string(i);
            if (saved.count(reg)) continue;
            saved[reg] = 0;
            constants[ranked.back().second] = reg;
            ranked.pop_back();
        }
    }

    // RV64 上 i32 已经是符号扩展的。只改汇编后端的副本，保留原 IR 的类型。
    FunctionIR simplifyWidths(const FunctionIR& fn) {
        detail::Names aliases;
        uses.clear();
        static const std::regex name(R"(%[A-Za-z0-9_.$]+)");
        for (const auto& block : fn.blocks) {
            for (const auto& ins : block->instructions) {
                const auto& text = ins.opcode;
                if (text.find("sext i32 %") == 0) aliases[ins.result] = words(text)[2];
                for (std::sregex_iterator it(text.begin(), text.end(), name), end; it != end; ++it)
                    ++uses[it->str()];
            }
        }
        FunctionIR lowered = fn;
        for (auto& block : lowered.blocks) {
            auto copy = std::make_shared<BasicBlock>();
            copy->name = block->name;
            copy->terminated = block->terminated;
            auto& code = copy->instructions;
            for (auto ins : block->instructions) {
                if (aliases.count(ins.result)) continue;
                ins.opcode = detail::substitute(ins.opcode, aliases);
                // sub 的低 32 位直接用 subw 计算，不再额外截断。
                if (ins.opcode.find("trunc i64 ") == 0 && !code.empty()) {
                    auto& prev = code.back();
                    if (prev.opcode.find("sub i64 ") == 0 && uses[prev.result] == 1 &&
                        ins.opcode == "trunc i64 " + prev.result + " to i32") {
                        prev.opcode.replace(4, 3, "i32");
                        prev.result = ins.result;
                        continue;
                    }
                }
                code.push_back(ins);
            }
            block = copy;
        }
        return lowered;
    }

    void function(const FunctionIR& fn) {
        function_name = fn.name;
        epilogue = ".L" + fn.name + "_epilogue";
        slots.clear(); addresses.clear(); wide_values.clear(); labels.clear(); phi_edges.clear(); next_slot = 0;
        for (size_t i = 0; i < fn.parameters.size(); ++i) allocate("%arg" + std::to_string(i));
        for (const auto& block : fn.blocks) {
            if (!labels.insert(block->name).second) throw std::runtime_error("duplicate block: " + block->name);
            for (const auto& ins : block->instructions) {
                if (!ins.result.empty()) {
                    allocate(ins.result);
                    if (ins.opcode == "alloca i32") addresses.insert(ins.result);
                    if ((ins.opcode.compare(0, 5, "icmp ") != 0 && ins.opcode.find(" i64 ") != std::string::npos && ins.opcode.compare(0, 6, "trunc ") != 0) ||
                        ((ins.opcode.compare(0, 5, "sext ") == 0 || ins.opcode.compare(0, 5, "zext ") == 0) && ins.opcode.size() >= 6 && ins.opcode.substr(ins.opcode.size() - 6) == "to i64"))
                        wide_values.insert(ins.result);
                }
            }
        }
        std::map<std::string, std::set<std::string>> cfg_predecessors;
        for (const auto& block : fn.blocks) {
            if (block->instructions.empty()) continue;
            const auto terminator = words(block->instructions.back().opcode);
            if (terminator.size() == 3 && terminator[0] == "br" && terminator[1] == "label") {
                if (terminator[2].empty() || terminator[2][0] != '%')
                    throw std::runtime_error("invalid branch target");
                cfg_predecessors[terminator[2].substr(1)].insert(block->name);
            } else if (terminator.size() == 7 && terminator[0] == "br" &&
                       terminator[1] == "i1") {
                for (const auto index : {4, 6}) {
                    if (terminator[index].empty() || terminator[index][0] != '%')
                        throw std::runtime_error("invalid branch target");
                    cfg_predecessors[terminator[index].substr(1)].insert(block->name);
                }
            }
        }
        // Build edge-specific parallel copies. Each source gets a staging slot,
        // so cycles such as a <- b, b <- a do not overwrite a live source.
        const std::regex phi_pattern(R"(^phi\s+i32\s+(.+)$)");
        const std::regex incoming_pattern(R"(\[\s*([^,\s]+)\s*,\s*(%[^\]\s]+)\s*\])");
        for (const auto& block : fn.blocks) {
            bool past_phi = false;
            for (const auto& ins : block->instructions) {
                if (ins.opcode.compare(0, 4, "phi ") != 0) {
                    past_phi = true;
                    continue;
                }
                if (past_phi || ins.result.empty())
                    throw std::runtime_error("phi must appear at block entry with a result");
                std::smatch match;
                if (!std::regex_match(ins.opcode, match, phi_pattern))
                    throw std::runtime_error("unsupported phi: " + ins.opcode);
                const std::string incoming = match[1].str();
                std::sregex_iterator it(incoming.begin(), incoming.end(), incoming_pattern), end;
                size_t previous = 0;
                bool first = true;
                std::set<std::string> predecessors;
                for (; it != end; ++it) {
                    const auto& item = *it;
                    std::string separator = incoming.substr(previous, item.position() - previous);
                    separator.erase(std::remove_if(separator.begin(), separator.end(),
                        [](unsigned char c) { return std::isspace(c); }), separator.end());
                    if ((first && !separator.empty()) || (!first && separator != ","))
                        throw std::runtime_error("invalid phi incoming list: " + ins.opcode);
                    first = false;
                    previous = item.position() + item.length();
                    const std::string pred = item[2].str().substr(1);
                    if (!labels.count(pred) || !predecessors.insert(pred).second)
                        throw std::runtime_error("invalid phi predecessor: " + pred);
                    const auto key = std::make_pair(pred, block->name);
                    auto edge = phi_edges.find(key);
                    if (edge == phi_edges.end()) {
                        const std::string edge_label = ".Lphi." + fn.name + "." +
                                                       std::to_string(phi_edges.size());
                        edge = phi_edges.emplace(key, Edge{pred, block->name, edge_label, {}}).first;
                    }
                    edge->second.copies.push_back({item[1].str(), ins.result, next_slot});
                    next_slot += 8;
                }
                if (first || incoming.find_first_not_of(" \t\r\n", previous) != std::string::npos)
                    throw std::runtime_error("invalid phi incoming list: " + ins.opcode);
                if (predecessors != cfg_predecessors[block->name])
                    throw std::runtime_error("phi predecessors do not match control flow");
            }
        }
        if (optimize) {
            RegisterAllocator allocator;
            for (size_t i = 0; i < fn.parameters.size(); ++i)
                allocator.argument("%arg" + std::to_string(i));
            // 按控制流逆后序编号，让循环头先于循环体，缩短循环变量的区间。
            // 汇编的输出顺序仍按原布局，便于相邻块直接顺序执行。
            std::map<std::string, const BasicBlock*> byName;
            for (const auto& block : fn.blocks) byName[block->name] = block.get();
            std::vector<const BasicBlock*> order;
            std::set<std::string> visited;
            std::function<void(const BasicBlock*)> visit = [&](const BasicBlock* block) {
                if (!visited.insert(block->name).second) return;
                if (!block->instructions.empty()) {
                    auto end = words(block->instructions.back().opcode);
                    // 展开循环的出口直接衔接剩余迭代的 Phi。逆后序中先排主循环，
                    // 避免两段不会同时执行的循环把彼此的寄存器一直占住。
                    if (end.size() == 7 && end[0] == "br" &&
                        phi_edges.count({block->name, end[6].substr(1)}))
                        visit(byName.at(end[6].substr(1)));
                    for (size_t i = 1; i < end.size(); ++i)
                        if (end[i-1] == "label") visit(byName.at(end[i].substr(1)));
                }
                order.push_back(block);
            };
            for (const auto& block : fn.blocks) visit(block.get());
            std::reverse(order.begin(), order.end());
            for (const auto* block : order)
                for (const auto& ins : block->instructions)
                    allocator.instruction(block->name, ins.result, words(ins.opcode));
            for (const auto& edge : phi_edges)
                for (const auto& copy : edge.second.copies)
                    allocator.phiInput(edge.second.predecessor, copy.source, copy.destination);
            regs = allocator.allocate(cfg_predecessors, addresses);
            simplifyCopies();

            // 重新紧凑排列栈帧，只给局部地址、溢出值和用过的 s 寄存器留空间。
            next_slot = 0;
            saved.clear();
            for (const auto& item : regs) {
                slots.erase(item.first);
                if (item.second[0] == 's') saved[item.second] = 0;
            }
            cacheConstants(fn);
            for (auto& slot : slots) { slot.second = next_slot; next_slot += 8; }
            for (auto& reg : saved) { reg.second = next_slot; next_slot += 8; }

            // 不同边不会同时执行，可以共享临时槽。无覆盖风险时直接复制。
            int base = next_slot;
            for (auto& item : phi_edges) {
                auto& copies = item.second.copies;
                if (copies.size() <= 8 || !needsStaging(item.second)) continue;
                int offset = base;
                for (auto& copy : copies) { copy.temporary = offset; offset += 8; }
                next_slot = std::max(next_slot, offset);
            }
        }
        frame_size = align16(next_slot + 16);
        output << ".text\n.globl " << fn.name << "\n" << fn.name << ":\n";
        adjustSp(-frame_size);
        memory("sd", "ra", frame_size - 8, "sp");
        memory("sd", "s0", frame_size - 16, "sp");
        line("mv s0, sp");
        for (const auto& reg : saved) memory("sd", reg.first, reg.second, "s0");
        for (const auto& item : constants) line("li " + item.second + ", " + item.first);
        for (size_t i = 0; i < fn.parameters.size(); ++i) {
            if (i < 8) saveValue("%arg" + std::to_string(i), "a" + std::to_string(i));
            else {
                memory("lw", "t0", frame_size + static_cast<int>((i - 8) * 8), "s0");
                saveValue("%arg" + std::to_string(i), "t0");
            }
        }
        for (size_t blockIndex = 0; blockIndex < fn.blocks.size(); ++blockIndex) {
            const auto& block = fn.blocks[blockIndex];
            current_block = block->name;
            next_block = blockIndex + 1 < fn.blocks.size() ? ".L" + fn.name + "_" + fn.blocks[blockIndex + 1]->name : "";
            output << ".L" << fn.name << "_" << block->name << ":\n";
            emitBlock(block->instructions);
        }
        for (const auto& item : phi_edges) {
            const auto& edge = item.second;
            output << edge.label << ":\n";
            emitCopies(edge);
            line("j .L" + fn.name + "_" + edge.destination);
        }
        output << epilogue << ":\n";
        for (const auto& reg : saved) memory("ld", reg.first, reg.second, "s0");
        memory("ld", "ra", frame_size - 8, "s0");
        memory("ld", "t0", frame_size - 16, "s0");
        line("mv sp, s0");
        adjustSp(frame_size);
        line("mv s0, t0");
        line("ret");
    }
public:
    std::string run(const ModuleIR& module, bool enabled) {
        optimize = enabled;
        for (const auto& fn : module.functions) {
            if (optimize) function(simplifyWidths(fn));
            else function(fn);
        }
        return optimize ? peephole(output.str()) : output.str();
    }
};
}
std::string generateAssembly(const ModuleIR& module, bool optimize) { return Backend().run(module, optimize); }
bool writeAssembly(const ModuleIR& module, const std::string& path) {
    const std::string assembly = generateAssembly(module);
    std::ofstream out(path);
    if (!out) return false;
    out << assembly;
    return static_cast<bool>(out);
}
}
