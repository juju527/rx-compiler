#include "opt_passes.hpp"
#include "analysis.hpp"
#include <stdexcept>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>
#include <map>

namespace rx::Opt {

namespace {

struct PendingPhi {
    size_t var;
    IR::Instruction inst;
};

struct Mem2Reg {
    IR::Function& fn;
    CFGInfo cfg{};
    DomTree dom{};

    uint32_t origin = 0;
    vector<bool> candidate;
    vector<int> reg_to_var;
    vector<IR::TypeId> var_types;
    vector<vector<PendingPhi>> block_phis;
    vector<vector<IR::Operand>> stacks;
    map<uint32_t, IR::Operand> replace_map;

    explicit Mem2Reg(IR::Function& f) : fn(f) {}

    static bool isScalar(IR::TypeId ty) {
        return ty == IR::I32 || ty == IR::I1 || ty == IR::I8 || ty == IR::Ptr;
    }

    int lookupVar(const IR::Operand& op) const {
        if(op.kind != IR::OperandKind::Register || op.number >= reg_to_var.size()) return -1;
        return reg_to_var[op.number];
    }

    IR::Operand currentVal(size_t v) const {
        return stacks[v].empty() ? IR::constant(var_types[v], 0) : stacks[v].back();
    }

    void rewriteOp(IR::Operand& op) {
        while(op.kind == IR::OperandKind::Register) {
            if(replace_map.contains(op.number)) op = replace_map[op.number];
            else break;
        }
    }

    void normalizeDuplicateCondBr() {
        for(auto& block: fn.blocks) {
            if(!block.terminator) throw std::logic_error("unterminated block");
            auto& term = *block.terminator;
            if(term.opcode == IR::Opcode::CondBr && term.targets.size() == 2 && term.targets.at(0) == term.targets.at(1)) {
                term.opcode = IR::Opcode::Br;
                term.operands.clear();term.targets.pop_back();
            }
        }
    }

    bool collectPromotableAllocas() {
        origin = fn.next_value;
        candidate.assign(fn.allocas.size(), false);
        vector<int> reg_to_alloca(origin, -1);

        for(size_t i = 0; i < fn.allocas.size(); i++){
            const auto& inst = fn.allocas.at(i);
            if(isScalar(inst.memory_type)) candidate[i] = true;
            reg_to_alloca[inst.result -> number] = int(i);
        }

        auto markEscaped = [&](const IR::Operand& op) {
            if(op.kind == IR::OperandKind::Register && op.number < origin) {
                int idx = reg_to_alloca[op.number];
                if(idx != -1) candidate[idx] = false;
            }
        };
        auto lookupAlloca = [&](const IR::Operand& op) -> int {
            if (op.kind != IR::OperandKind::Register || op.number >= origin) return -1;
            return reg_to_alloca[op.number];
        };
        for(const auto& block : fn.blocks) {
            for(auto& inst : block.instructions) {
                if(inst.opcode == IR::Opcode::Load){
                    auto ai = lookupAlloca(inst.operands[0]);
                    if(ai != -1 && inst.memory_type != fn.allocas[ai].memory_type) candidate[ai] = false;
                }
                else if(inst.opcode == IR::Opcode::Store){
                    markEscaped(inst.operands[0]);
                    auto ai = lookupAlloca(inst.operands[1]);
                    if(ai != -1 && (inst.memory_type != fn.allocas[ai].memory_type || inst.operands[0].type != fn.allocas[ai].memory_type)) candidate[ai] = false;
                }
                else for(auto& op : inst.operands) markEscaped(op);
            }
            if(block.terminator) for(auto& op : block.terminator->operands) markEscaped(op);
        }

        reg_to_var.assign(origin, -1);
        var_types.clear();
        for(size_t i = 0; i < fn.allocas.size(); i++){
            if(!candidate[i]) continue;
            size_t vid = var_types.size();
            var_types.push_back(fn.allocas[i].memory_type);
            reg_to_var[fn.allocas[i].result -> number] = int(vid);
        }
        return !var_types.empty();
    }

    void placePhis() {
        size_t num_blocks = fn.blocks.size(), num_vars = var_types.size();
        vector<vector<IR::BlockId>> def_blocks(num_vars);
        block_phis.assign(num_blocks, {});
        for(auto b : cfg.rpo) {
            for(auto & inst : fn.blocks[b].instructions) {
                if(inst.opcode == IR::Opcode::Store){
                    int vid = lookupVar(inst.operands[1]);
                    if(vid != -1 && (def_blocks[vid].empty() || def_blocks[vid].back() != b)) def_blocks[vid].push_back(b);
                }
            }
        }
        for(size_t vid = 0; vid < num_vars; vid++){
            vector<uint8_t> has_phi(num_blocks, 0), in_worklist(num_blocks, 0);
            vector<IR::BlockId> worklist;
            for(auto b : def_blocks[vid]) worklist.push_back(b), in_worklist[b] = 1;
            while(!worklist.empty()){
                auto b = worklist.back(); worklist.pop_back(); in_worklist[b] = 0;
                for(auto d : dom.df[b]){
                    if(!has_phi[d]){
                        has_phi[d] = 1;
                        IR::Instruction phi{.opcode = IR::Opcode::Phi};
                        phi.result = IR::Operand{.type = var_types[vid], .kind = IR::OperandKind::Register, .number = uint32_t(fn.next_value++)};
                        block_phis[d].push_back({.var = vid, .inst = std::move(phi)});
                        if(!in_worklist[d]) worklist.push_back(d), in_worklist[d] = 1;
                    }
                }
            }
        }
    }

    void rename(IR::BlockId b) {
        vector<size_t> pushed;
        for(const auto& p : block_phis[b]) {
            stacks[p.var].push_back(*p.inst.result);
            pushed.push_back(p.var);
        }
        vector<IR::Instruction> new_insts;
        for(auto& inst : fn.blocks[b].instructions) {
            if(inst.opcode == IR::Opcode::Load) {
                int v = lookupVar(inst.operands[0]);
                if(v != -1) {
                    replace_map[inst.result->number] = currentVal(v);
                    continue;
                }
            }
            else if(inst.opcode == IR::Opcode::Store) {
                int v = lookupVar(inst.operands[1]);
                if(v != -1) {
                    rewriteOp(inst.operands[0]);
                    stacks[v].push_back(inst.operands[0]);
                    pushed.push_back(v);
                    continue;
                }
            }
            for(auto& op : inst.operands) rewriteOp(op);
            new_insts.push_back(std::move(inst));
        }
        fn.blocks[b].instructions = std::move(new_insts);
        for(auto& op : fn.blocks[b].terminator->operands) rewriteOp(op);
        for(auto s : cfg.succs[b]) {
            for(auto& p : block_phis[s]) {
                p.inst.operands.push_back(currentVal(p.var));
                p.inst.targets.push_back(b);
            }
        }
        for(auto c : dom.children[b]) rename(c);
        for(auto v : pushed) stacks[v].pop_back();
        return ;
    }

    void attachPhis() {
        size_t num_blocks = fn.blocks.size();
        for(auto s : cfg.rpo) {
            if(block_phis[s].empty()) continue;
            for(auto p : cfg.preds[s]) {
                if(!cfg.reachable(p))
                    for(auto& pending : block_phis[s])
                        pending.inst.operands.push_back(IR::constant(var_types[pending.var], 0)),
                        pending.inst.targets.push_back(p);
            }
        }
        for (size_t b = 0; b < num_blocks; b++) {
            if (block_phis[b].empty()) continue;
            vector<IR::Instruction> merged;
            merged.reserve(block_phis[b].size() + fn.blocks[b].instructions.size());
            for (auto& p : block_phis[b]) merged.push_back(std::move(p.inst));
            for (auto& inst : fn.blocks[b].instructions) merged.push_back(std::move(inst));
            fn.blocks[b].instructions = std::move(merged);
        }
    }

    void cleanUnreachableBlocks() {
        size_t num_blocks = fn.blocks.size();
        for(size_t b = 0; b < num_blocks; b++) {
            if(cfg.reachable(b)) continue;
            auto& block = fn.blocks[b];
            vector<IR::Instruction> new_insts; new_insts.reserve(block.instructions.size());
            for(auto& inst : block.instructions) {
                if(inst.opcode == IR::Opcode::Load) {
                    int v = lookupVar(inst.operands[0]);
                    if(v != -1) {
                        replace_map[inst.result->number] = IR::constant(var_types[v], 0);
                        continue;
                    }
                }
                else if(inst.opcode == IR::Opcode::Store) {
                    int v = lookupVar(inst.operands[1]);
                    if(v != -1) continue;
                }
                new_insts.push_back(std::move(inst));
            }
            block.instructions = std::move(new_insts);
        }
    }

    void rewriteAllUses() {
        size_t num_blocks = fn.blocks.size();
        for(size_t b = 0; b < num_blocks; b++) {
            auto& block = fn.blocks[b];
            for(auto& inst : block.instructions)
                for(auto& op : inst.operands) rewriteOp(op);
            if(block.terminator) for(auto& op : block.terminator->operands) rewriteOp(op);
        }
    }

    void erasePromotedAllocas() {
        vector<IR::Instruction> kept_allocas;
        for(size_t i = 0; i < fn.allocas.size(); i++) if(!candidate[i]) kept_allocas.push_back(std::move(fn.allocas[i]));
        fn.allocas = std::move(kept_allocas);
        return ;
    }

    void run() {
        if(fn.external || fn.blocks.empty() || fn.allocas.empty()) return ;
        normalizeDuplicateCondBr();
        cfg = buildCFG(fn);
        dom = buildDomTree(cfg);
        if(!collectPromotableAllocas()) return ;
        placePhis();
        stacks.resize(var_types.size());
        rename(0);
        attachPhis();
        cleanUnreachableBlocks();
        rewriteAllUses();
        erasePromotedAllocas();
        return ;
    }
};

}

void runMem2Reg(IR::Function& fn) {
    Mem2Reg{fn}.run();
    return ;
}

}
