#include "ir.hpp"
#include "opt_passes.hpp"
#include "analysis.hpp"
#include <algorithm>
#include <stdexcept>
#include <optional>
#include <utility>

using std::optional;
using std::nullopt;

namespace rx::Opt {

namespace {

bool sameOperand(const IR::Operand& a, const IR::Operand& b) {
    if(a.kind != b.kind || a.type != b.type) return false;
    if(a.kind == IR::OperandKind::Global) return a.symbol == b.symbol;
    return a.number == b.number;
}
void rewriteOp(IR::Operand& op, const map<uint32_t, IR::Operand>& replace_map) {
    while(op.kind == IR::OperandKind::Register) {
        if(replace_map.contains(op.number)) op = replace_map.at(op.number);
        else break;
    }
    return ;
}

bool foldTerminators(IR::Function& fn) {
    bool changed = false;
    for(auto& block : fn.blocks) {
        if(!block.terminator) throw std::logic_error("unterminated block");
        auto& term = *block.terminator;
        if(term.opcode != IR::Opcode::CondBr) continue;
        
        if(term.targets.at(0) == term.targets.at(1)) {
            term.opcode = IR::Opcode::Br;
            term.operands.clear();term.targets.pop_back();
            changed = true;
        }
        else if(term.operands[0].kind == IR::OperandKind::Constant) {
            IR::BlockId target = (term.operands[0].number != 0) ? term.targets.at(0) : term.targets.at(1);
            term.opcode = IR::Opcode::Br;
            term.operands.clear();term.targets = {target};
            changed = true;
        }
    }
    return changed;
}

bool pruneUnreachableAndFixPhis(IR::Function& fn) {
    auto cfg = buildCFG(fn);
    size_t n = fn.blocks.size();
    vector<IR::BlockId> remap(n, DomTree::kInvalid);
    size_t kept = 0;
    for(size_t b = 0; b < n; b++) if(cfg.reachable(b)) remap[b] = kept++;
    bool changed = (kept != n);
    for(size_t b = 0; b < n; b++) {
        if(!cfg.reachable(b)) continue;
        auto& block = fn.blocks[b];
        for(auto& inst : block.instructions) {
            if(inst.opcode != IR::Opcode::Phi) break;
            vector<IR::Operand> new_operands;new_operands.reserve(inst.operands.size());
            vector<IR::BlockId> new_targets;new_targets.reserve(inst.targets.size());
            for(size_t k = 0; k < inst.targets.size(); k++) {
                IR::BlockId old_target = inst.targets[k];
                if(cfg.reachable(old_target) && std::find(cfg.preds[b].begin(), cfg.preds[b].end(), old_target) != cfg.preds[b].end()) {
                    new_operands.push_back(inst.operands[k]);
                    new_targets.push_back(remap[old_target]);
                }
                else changed = true;
            }
            inst.operands = std::move(new_operands);
            inst.targets = std::move(new_targets);
        }
        for(auto& t : fn.blocks[b].terminator->targets) t = remap[t];
    }

    if(kept != n) {
        vector<IR::BasicBlock> new_blocks;new_blocks.reserve(kept);
        for(size_t b = 0; b < n; b++) if(cfg.reachable(b)) new_blocks.push_back(std::move(fn.blocks[b]));
        fn.blocks = std::move(new_blocks);
    }

    return changed;
}

bool simplifyTrivialPhis(IR::Function& fn) {
    map<uint32_t, IR::Operand> replace_map = {};
    for(auto& block : fn.blocks) {
        vector<IR::Instruction> new_insts;new_insts.reserve(block.instructions.size());
        for(auto& inst : block.instructions) {
            if(inst.opcode != IR::Opcode::Phi) {new_insts.push_back(std::move(inst));continue;}
            auto self = *inst.result;
            optional<IR::Operand> unique_val = nullopt;
            bool trivial = true;
            for(auto& op : inst.operands) {
                rewriteOp(op, replace_map);
                if(sameOperand(op, self)) continue;
                if(!unique_val) unique_val = op;
                else if(!sameOperand(*unique_val, op)) {trivial = false;break;}
            }
            if(trivial) {
                auto rep = unique_val ? *unique_val : IR::constant(self.type, 0);
                replace_map[self.number] = rep;
            }
            else new_insts.push_back(std::move(inst));
        }
        block.instructions = std::move(new_insts);
    }
    if(replace_map.empty()) return false;
    for(auto& block : fn.blocks) {
        for(auto& inst : block.instructions) for(auto& op : inst.operands) rewriteOp(op, replace_map);
        if(block.terminator) for(auto& op : block.terminator->operands) rewriteOp(op, replace_map);
    }
    return true;
}

bool mergeSinglePredBlocks(IR::Function& fn) {
    auto cfg = buildCFG(fn);
    for(size_t A = 0; A < fn.blocks.size(); A++) {
        if(fn.blocks[A].terminator->opcode != IR::Opcode::Br) continue;
        IR::BlockId B = fn.blocks[A].terminator->targets[0];
        if(B == A || B == 0 || cfg.preds[B].size() != 1) continue;
        for(auto& inst : fn.blocks[B].instructions)
            fn.blocks[A].instructions.push_back(std::move(inst));
        fn.blocks[A].terminator = std::move(fn.blocks[B].terminator);
        for(auto s : cfg.succs[B]) {
            for(auto& inst : fn.blocks[s].instructions) {
                if(inst.opcode != IR::Opcode::Phi) break;
                for(size_t k = 0; k < inst.targets.size(); k++) if(inst.targets[k] == B) inst.targets[k] = A;
            }
        }
        fn.blocks[B].instructions.clear();
        IR::Instruction unreach;unreach.opcode = IR::Opcode::Unreachable;
        fn.blocks[B].terminator = std::move(unreach);
        return true;
    }
    return false;
}

}

bool runSimplifyCFG(IR::Function& fn) {
    if (fn.external || fn.blocks.empty()) return false;
    bool any_changed = false;
    while (true) {
        bool changed = false;
        changed |= foldTerminators(fn);            // 1. 化简 CondBr
        changed |= pruneUnreachableAndFixPhis(fn); // 2. 删不可达块 + 修剪/重映射 Phi 与跳转目标
        changed |= simplifyTrivialPhis(fn);        // 3. 消除退化 Phi 并全局替换
        changed |= mergeSinglePredBlocks(fn);      // 4. 合并单一前驱块（每次合并一对即回下一轮）
        if (!changed) break;
        any_changed = true;
    }
    return any_changed;
}

}