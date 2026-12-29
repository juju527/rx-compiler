#include "codegen.hpp"
#include "passes.hpp"
#include <algorithm>
#include <cstddef>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <map>

using std::logic_error;
using std::to_string;
using std::map;
using std::max;

namespace rx::Codegen {

namespace {

const char* opcodeName(MOpcode op) {
    static constexpr const char* kNames[] = {
        "add", "sub", "sll", "slt", "sltu", "xor", "srl", "sra", "or", "and",
        "mul", "mulh", "mulhu", "div", "divu", "rem", "remu",
        "addi", "slti", "sltiu", "xori", "ori", "andi", "slli", "srli", "srai",
        "mv", "seqz", "snez",
        "lui", "li", "la", nullptr, nullptr,
        "lb", "lbu", "lh", "lhu", "lw",
        "sb", "sh", "sw",
        nullptr,
        "beq", "bne", "blt", "bge", "bltu", "bgeu",
        "call", "j", "ret", "nop"
    };
    static_assert(std::size(kNames) == static_cast<size_t>(MOpcode::Nop) + 1);

    const auto index = static_cast<size_t>(op);
    if (index >= std::size(kNames) || kNames[index] == nullptr) throw logic_error("opcodeName: unemittable or invalid opcode");
    return kNames[index];
}

void requireOperands(const MInstruction& inst, size_t expected) {
    if (inst.operands.size() != expected) throw logic_error("emitInstruction: unexpected operand count");
    return ;
}

const char* regText(const MOperand& op) {
    if (op.kind != MOperand::Kind::PhysReg) throw logic_error("emitInstruction: expected physical register operand");
    return regName(op.preg);
}

int32_t immValue(const MOperand& op) {
    if (op.kind != MOperand::Kind::Imm) throw logic_error("emitInstruction: expected immediate operand");
    return op.imm;
}

int32_t imm12Value(const MOperand& op) {
    const int32_t value = immValue(op);
    if (value < -2048 || value > 2047) throw logic_error("emitInstruction: 12-bit signed immediate out of range");
    return value;
}

int32_t shamtValue(const MOperand& op) {
    const int32_t value = immValue(op);
    if (value < 0 || value > 31) throw logic_error("emitInstruction: shift immediate out of range");
    return value;
}

const std::string& symbolText(const MOperand& op, MOperand::Kind expected) {
    if (op.kind != expected) throw logic_error("emitInstruction: unexpected symbol/label operand kind");
    return op.symbol;
}

uint32_t alignLog2(uint32_t align) {
    if (align == 0 || (align & (align - 1)) != 0) throw logic_error("emitGlobals: alignment must be a power of two");
    uint32_t shift = 0;
    while ((align >> shift) > 1) ++shift;
    return shift;
}

void emitInstruction(const MInstruction& inst, std::ostream& out) {
    const char* name = opcodeName(inst.opcode);
    switch (inst.opcode) {
        case MOpcode::Add: case MOpcode::Sub: case MOpcode::Sll: case MOpcode::Slt: case MOpcode::Sltu:
        case MOpcode::Xor: case MOpcode::Srl: case MOpcode::Sra: case MOpcode::Or: case MOpcode::And:
        case MOpcode::Mul: case MOpcode::Mulh: case MOpcode::Mulhu: case MOpcode::Div: case MOpcode::Divu: case MOpcode::Rem: case MOpcode::Remu:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << ", " << regText(inst.operands[2]) << '\n';
            break;

        case MOpcode::Addi: case MOpcode::Slti: case MOpcode::Sltiu:
        case MOpcode::Xori: case MOpcode::Ori: case MOpcode::Andi:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << ", " << imm12Value(inst.operands[2]) << '\n';
            break;

        case MOpcode::Slli: case MOpcode::Srli: case MOpcode::Srai:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << ", " << shamtValue(inst.operands[2]) << '\n';
            break;

        case MOpcode::Mv: case MOpcode::Seqz: case MOpcode::Snez:
            requireOperands(inst, 2);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << '\n';
            break;

        case MOpcode::Lui: case MOpcode::Li:
            requireOperands(inst, 2);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << immValue(inst.operands[1]) << '\n';
            break;

        case MOpcode::La:
            requireOperands(inst, 2);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << symbolText(inst.operands[1], MOperand::Kind::Symbol) << '\n';
            break;

        case MOpcode::Lb: case MOpcode::Lbu: case MOpcode::Lh: case MOpcode::Lhu: case MOpcode::Lw:
        case MOpcode::Sb: case MOpcode::Sh: case MOpcode::Sw:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << imm12Value(inst.operands[2]) << '(' << regText(inst.operands[1]) << ")\n";
            break;

        case MOpcode::Beq: case MOpcode::Bne: case MOpcode::Blt: case MOpcode::Bge:
        case MOpcode::Bltu: case MOpcode::Bgeu:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << ", "
                << symbolText(inst.operands[2], MOperand::Kind::BlockLabel) << '\n';
            break;

        case MOpcode::Call:
            requireOperands(inst, 1);
            out << "  " << name << ' ' << symbolText(inst.operands[0], MOperand::Kind::Symbol) << '\n';
            break;

        case MOpcode::J:
            requireOperands(inst, 1);
            out << "  " << name << ' ' << symbolText(inst.operands[0], MOperand::Kind::BlockLabel) << '\n';
            break;

        case MOpcode::Ret: case MOpcode::Nop:
            requireOperands(inst, 0);
            out << "  " << name << '\n';
            break;

        default: throw logic_error("emitInstruction: unsupported opcode");
    }
}

void emitGlobals(const vector<MGlobal>& globals, std::ostream& out) {
    if (globals.empty()) return;

    out << ".rodata\n.align 2\n";
    for (const auto& global : globals) {
        if (global.align > 1) out << ".align " << alignLog2(global.align) << '\n';
        out << global.symbol << ":\n";
        if (global.bytes.empty()) {
            out << "  .zero 1\n";
            continue;
        }
        for (size_t i = 0; i < global.bytes.size(); i += 16) {
            out << "  .byte ";
            const size_t end = std::min(i + 16, global.bytes.size());
            for (size_t j = i; j < end; ++j) {
                if (j > i) out << ", ";
                out << static_cast<unsigned>(global.bytes[j]);
            }
            out << '\n';
        }
    }
    out << '\n';
}

void emitFunction(const MFunction& fn, std::ostream& out) {
    if (fn.exported) out << ".globl " << fn.symbol << '\n';
    out << fn.symbol << ":\n";

    for (size_t i = 0; i < fn.blocks.size(); i++) {
        const auto& block = fn.blocks[i];
        if (i > 0) out << block.label << ":\n";
        for (size_t j = 0; j < block.instructions.size(); j++) {
            const auto& inst = block.instructions[j];
            if (j + 1 == block.instructions.size() && inst.opcode == MOpcode::J && i + 1 < fn.blocks.size()) {
                requireOperands(inst, 1);
                if (symbolText(inst.operands[0], MOperand::Kind::BlockLabel) == fn.blocks[i + 1].label) continue;
            }
            emitInstruction(inst, out);
        }
    }
    out << '\n';
}

}

namespace {

bool isConditionalBranch(MOpcode op) { return op == MOpcode::Beq || op == MOpcode::Bne || op == MOpcode::Blt || op == MOpcode::Bge || op == MOpcode::Bltu || op == MOpcode::Bgeu;}

MOpcode invertBranch(MOpcode op) {
    switch (op) {
        case MOpcode::Beq: return MOpcode::Bne;
        case MOpcode::Bne: return MOpcode::Beq;
        case MOpcode::Blt: return MOpcode::Bge;
        case MOpcode::Bge: return MOpcode::Blt;
        case MOpcode::Bltu: return MOpcode::Bgeu;
        case MOpcode::Bgeu: return MOpcode::Bltu;
        default: throw logic_error("invertBranch: not a conditional branch opcode");
    }
}

int64_t estimateInstBytes(MOpcode op) {
    switch (op) {
        case MOpcode::Li: case MOpcode::La: case MOpcode::Call: 
            return 8;
        case MOpcode::Add: case MOpcode::Sub: case MOpcode::Sll: case MOpcode::Slt: case MOpcode::Sltu:
        case MOpcode::Xor: case MOpcode::Srl: case MOpcode::Sra: case MOpcode::Or: case MOpcode::And:
        case MOpcode::Mul: case MOpcode::Mulh: case MOpcode::Mulhu: case MOpcode::Div: case MOpcode::Divu: case MOpcode::Rem: case MOpcode::Remu:
        case MOpcode::Addi: case MOpcode::Slti: case MOpcode::Sltiu: case MOpcode::Xori: case MOpcode::Ori: case MOpcode::Andi:
        case MOpcode::Slli: case MOpcode::Srli: case MOpcode::Srai:
        case MOpcode::Mv: case MOpcode::Seqz: case MOpcode::Snez:
        case MOpcode::Lui:
        case MOpcode::Lb: case MOpcode::Lbu: case MOpcode::Lh: case MOpcode::Lhu: case MOpcode::Lw:
        case MOpcode::Sb: case MOpcode::Sh: case MOpcode::Sw:
        case MOpcode::Beq: case MOpcode::Bne: case MOpcode::Blt: case MOpcode::Bge: case MOpcode::Bltu: case MOpcode::Bgeu:
        case MOpcode::J: case MOpcode::Ret: case MOpcode::Nop:
            return 4;
        default: throw logic_error("estimateInstBytes: unknown opcode");
    }
}


}

void optimizeBlockLayout(MFunction& fn) {
    const size_t n = fn.blocks.size();
    if (n <= 1) return ;

    map<string, size_t> label_to_idx;
    for (size_t i = 0; i < n; i++) label_to_idx[fn.blocks[i].label] = i;

    vector<vector<size_t>> succs(n), preds(n);
    auto addEdge = [&](size_t from, const MOperand& target_op) {
        if (target_op.kind != MOperand::Kind::BlockLabel) throw logic_error("optimizeBlockLayout: target operand is not a BlockLabel");
        auto it = label_to_idx.find(target_op.symbol);
        if (it == label_to_idx.end()) throw logic_error("optimizeBlockLayout: unknown label");
        size_t to = it->second;
        if (std::find(succs[from].begin(), succs[from].end(), to) != succs[from].end()) return;
        succs[from].push_back(to);
        preds[to].push_back(from);
    };
    for (size_t i = 0; i < n; i++) {
        for (const auto& inst : fn.blocks[i].instructions) {
            if (inst.opcode == MOpcode::J) addEdge(i, inst.operands.at(0));
            else if (isConditionalBranch(inst.opcode)) addEdge(i, inst.operands.at(2));
        }
    }

    vector<uint8_t> vis(n, 0);
    vector<size_t> rpo;
    rpo.reserve(n);
    std::function<void(size_t)> dfs = [&](size_t u) {
        vis[u] = 1;
        for (size_t s : succs[u]) if (!vis[s]) dfs(s);
        rpo.push_back(u);
    };
    dfs(0);
    std::reverse(rpo.begin(), rpo.end());
    vector<int> rpo_index(n, -1);
    for (size_t i = 0; i < rpo.size(); i++) rpo_index[rpo[i]] = static_cast<int>(i);

    constexpr size_t kInvalid = ~size_t(0);
    vector<size_t> idom(n, kInvalid);
    idom[0] = 0;
    auto lca = [&](size_t b1, size_t b2) {
        while (b1 != b2) {
            while (rpo_index[b1] > rpo_index[b2]) b1 = idom[b1];
            while (rpo_index[b2] > rpo_index[b1]) b2 = idom[b2];
        }
        return b1;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 1; i < rpo.size(); i++) {
            size_t b = rpo[i];
            size_t new_idom = kInvalid;
            for (size_t p : preds[b]) {
                if (idom[p] == kInvalid) continue;
                new_idom = (new_idom == kInvalid) ? p : lca(new_idom, p);
            }
            if (idom[b] != new_idom) idom[b] = new_idom, changed = true;
        }
    }
    auto dominates = [&](size_t h, size_t u) {
        if (rpo_index[h] == -1 || rpo_index[u] == -1) return false;
        while (rpo_index[u] > rpo_index[h]) u = idom[u];
        return u == h;
    };

    map<size_t, vector<size_t>> header_latches;
    for (size_t u : rpo)
        for (size_t h : succs[u])
            if (dominates(h, u)) header_latches[h].push_back(u);
    vector<size_t> block_depth(n, 0);
    size_t max_depth = 0;
    for (const auto& [header, latches] : header_latches) {
        vector<uint8_t> in(n, 0);
        vector<size_t> worklist;
        in[header] = 1;
        for (size_t u : latches) if (!in[u]) in[u] = 1, worklist.push_back(u);
        while (!worklist.empty()) {
            size_t cur = worklist.back();
            worklist.pop_back();
            for (size_t p : preds[cur]) {
                if (rpo_index[p] == -1 || in[p]) continue;
                in[p] = 1;
                worklist.push_back(p);
            }
        }
        for (size_t i = 0; i < n; i++) {
            if (in[i]) {
                block_depth[i]++;
                max_depth = max(max_depth, block_depth[i]);
            }
        }
    }

    vector<size_t> forward_in_deg(n, 0);
    for (size_t b : rpo)
        for (size_t p : preds[b])
            if (rpo_index[p] != -1 && !dominates(b, p)) forward_in_deg[b]++;
    vector<uint8_t> ends_with_ret(n, 0);
    for (size_t b = 0; b < n; b++)
        if (!fn.blocks[b].instructions.empty() && fn.blocks[b].instructions.back().opcode == MOpcode::Ret)
            ends_with_ret[b] = 1;

    vector<size_t> order;
    order.reserve(n);
    vector<uint8_t> placed(n, 0);
    vector<vector<size_t>> ready(max_depth + 1);
    auto emitBlock = [&](size_t u) {
        placed[u] = 1;
        order.push_back(u);
        vector<size_t> newly_ready;
        for (size_t s : succs[u]) {
            if (placed[s] || dominates(s, u)) continue;
            if (forward_in_deg[s] > 0) forward_in_deg[s]--;
            if (forward_in_deg[s] == 0) newly_ready.push_back(s);
        }
        std::sort(newly_ready.begin(), newly_ready.end(), [&](size_t a, size_t b) {
            if (ends_with_ret[a] != ends_with_ret[b]) return ends_with_ret[a] > ends_with_ret[b];
            return a > b;
        });
        for (size_t s : newly_ready) ready[block_depth[s]].push_back(s);
    };

    emitBlock(0);
    while (order.size() < rpo.size()) {
        size_t next = kInvalid;
        for (size_t d = max_depth + 1; d-- > 0; ) {
            while (!ready[d].empty() && placed[ready[d].back()]) ready[d].pop_back();
            if (!ready[d].empty()) {
                next = ready[d].back();
                ready[d].pop_back();
                break;
            }
        }
        if (next == kInvalid) {
            for (size_t b : rpo) {
                if (placed[b]) continue;
                if (next == kInvalid || block_depth[b] > block_depth[next] ||
                    (block_depth[b] == block_depth[next] && rpo_index[b] < rpo_index[next])) {
                    next = b;
                }
            }
        }
        emitBlock(next);
    }
    for (size_t i = 0; i < n; i++) if (!placed[i]) order.push_back(i);

    vector<MBlock> reordered;
    reordered.reserve(n);
    for (size_t idx : order) reordered.push_back(std::move(fn.blocks[idx]));
    fn.blocks = std::move(reordered);
    return;
}

void invertBranchesToFallthrough(MFunction& fn) {
    for(size_t i = 0; i + 1 < fn.blocks.size(); i++) {
        auto& block = fn.blocks[i];
        auto& insts = block.instructions;
        if(insts.size() < 2) continue;
        auto& br = insts[insts.size() - 2];
        auto& jmp = insts[insts.size() - 1];
        if(!isConditionalBranch(br.opcode) || jmp.opcode != MOpcode::J) continue;
        auto next_label = fn.blocks[i + 1].label;
        auto br_target = symbolText(br.operands.at(2), MOperand::Kind::BlockLabel);
        auto jmp_target = symbolText(jmp.operands.at(0), MOperand::Kind::BlockLabel);
        if(br_target == next_label && jmp_target != next_label) {
            br.opcode = invertBranch(br.opcode);
            br.operands[2] = MOperand::makeBlockLabel(jmp_target);
            jmp.operands[0] = MOperand::makeBlockLabel(next_label);
        }
    }
    return ;
}

void relaxBranches(MFunction& fn) {
    uint32_t tramp_id = 0;
    while(true) {
        map<string, int64_t> block_offsets = {};
        int64_t pc = 0;
        for(size_t i = 0; i < fn.blocks.size(); i++) {
            block_offsets[fn.blocks[i].label] = pc;
            for (const auto& inst : fn.blocks[i].instructions) pc += estimateInstBytes(inst.opcode);
        }

        bool changed = false;
        pc = 0;
        vector<MBlock> new_blocks;
        for(size_t i = 0; i < fn.blocks.size(); i++) {
            MBlock cur;
            cur.label = fn.blocks[i].label;
            for (const auto& inst : fn.blocks[i].instructions) {
                auto inst_pc = pc;
                pc += estimateInstBytes(inst.opcode);
                if(isConditionalBranch(inst.opcode)) {
                    auto target = symbolText(inst.operands.at(2), MOperand::Kind::BlockLabel);
                    auto target_pc = block_offsets.at(target);
                    int64_t offset = target_pc - inst_pc;
                    if(offset < -kMaxBranchDistance || offset > kMaxBranchDistance){
                        auto new_label = ".L." + fn.symbol + ".tramp." + to_string(tramp_id++);
                        cur.instructions.push_back({.opcode = invertBranch(inst.opcode), .operands = {inst.operands.at(0), inst.operands.at(1), MOperand::makeBlockLabel(new_label)}});
                        cur.instructions.push_back({.opcode = MOpcode::J, .operands = {MOperand::makeBlockLabel(target)}});
                        new_blocks.push_back(std::move(cur));
                        cur = MBlock{.label = new_label, .instructions = {}};
                        changed = true;
                        continue;
                    }
                }
                cur.instructions.push_back(inst);
            }
            new_blocks.push_back(std::move(cur));
        }
        if (!changed) break;
        fn.blocks = std::move(new_blocks);
    }
    return ;
}

void writeAsm(const MModule& module, std::ostream& out) {
    emitGlobals(module.globals, out);
    if (!module.functions.empty()) {
        out << ".text\n.align 2\n\n";
        for (const auto& fn : module.functions) emitFunction(fn, out);
    }
    return ;
}


}