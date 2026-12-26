#include "opt_passes.hpp"
#include "analysis.hpp"
#include <algorithm>
#include <map>
#include <set>

using std::map;
using std::set;
using std::sort;

namespace rx::Opt {

namespace {


bool sameOperand(const IR::Operand& a, const IR::Operand& b) {
    if(a.kind != b.kind || a.type != b.type) return false;
    if(a.kind == IR::OperandKind::Global) return a.symbol == b.symbol;
    return a.number == b.number;
}
bool isSafeToHoist(const IR::Instruction& inst) {
    if(!inst.result) return false;
    switch(inst.opcode) {
        case IR::Opcode::Add: case IR::Opcode::Sub: case IR::Opcode::Mul:
        case IR::Opcode::And: case IR::Opcode::Or: case IR::Opcode::Xor:
        case IR::Opcode::Shl: case IR::Opcode::LShr: case IR::Opcode::AShr:
        case IR::Opcode::ICmp: case IR::Opcode::ZExt: case IR::Opcode::Trunc: case IR::Opcode::GEP:
            return true;
        case IR::Opcode::UDiv: case IR::Opcode::URem: 
            return inst.operands[1].kind == IR::OperandKind::Constant && inst.operands[1].number != 0;
        case IR::Opcode::SDiv: case IR::Opcode::SRem:
            return inst.operands[1].kind == IR::OperandKind::Constant && inst.operands[1].type == IR::I32 && inst.operands[1].number != 0 && inst.operands[1].number != ~uint32_t(0);
        default:
            return false;
    }
}

struct Site { IR::BlockId block; size_t inst_idx; };

struct LICMPass {
    IR::Function& fn;
    CFGInfo cfg;
    DomTree dom;
    LoopInfo loop_info;
    explicit LICMPass(IR::Function& f) : fn(f), cfg(buildCFG(f)), dom(buildDomTree(cfg)), loop_info(buildLoopInfo(cfg, dom)) {}

    IR::BlockId getOrCreatePreheader(size_t loop_idx) {
        auto &loop = loop_info.loops[loop_idx];
        vector<IR::BlockId> out;
        for(auto p: cfg.preds[loop.header]){
            if(!cfg.reachable(p) || loop.block_set.count(p)) continue;
            out.push_back(p);
        }
        if(out.empty()) return DomTree::kInvalid;
        if(out.size() == 1) {
            auto p = out[0];
            if(fn.blocks[p].terminator->opcode == IR::Opcode::Br) return p;
        }
        size_t idx = fn.blocks.size();
        IR::BasicBlock preheader;
        preheader.terminator = IR::Instruction{.opcode = IR::Opcode::Br, .targets = {loop.header}};
        fn.blocks.push_back(std::move(preheader));
        for(auto p: out) {
            auto& term = fn.blocks[p].terminator.value();
            for(auto& t: term.targets) if(t == loop.header) t = idx;
        }
        set<IR::BlockId> out_set(out.begin(), out.end());
        for(auto& phi : fn.blocks[loop.header].instructions) {
            if(phi.opcode != IR::Opcode::Phi) break;
            vector<IR::Operand> in_ops, out_ops;
            vector<IR::BlockId> in_tgs, out_tgs;
            for(size_t i = 0; i < phi.targets.size(); i++) {
                if(out_set.count(phi.targets[i])) out_ops.push_back(std::move(phi.operands[i])), out_tgs.push_back(phi.targets[i]);
                else in_ops.push_back(std::move(phi.operands[i])), in_tgs.push_back(phi.targets[i]);
            }
            if(out_ops.empty()) continue;
            bool all_same = true;
            for(size_t i = 1; i < out_ops.size(); i++) if(!sameOperand(out_ops[i], out_ops[0])) {all_same = false; break;}
            IR::Operand incoming;
            if(all_same) incoming = out_ops[0];
            else {
                incoming.type = phi.result->type;
                incoming.kind = IR::OperandKind::Register;
                incoming.number = fn.next_value++;
                IR::Instruction new_phi{.opcode = IR::Opcode::Phi, .result = incoming, .operands = std::move(out_ops), .targets = std::move(out_tgs)};
                fn.blocks[idx].instructions.push_back(std::move(new_phi));
            }
            in_ops.push_back(std::move(incoming));
            in_tgs.push_back(idx);
            phi.operands = std::move(in_ops);
            phi.targets = std::move(in_tgs);
        }

        for (size_t anc = loop_info.loops[loop_idx].parent; anc != Loop::kNoLoop; anc = loop_info.loops[anc].parent) {
            loop_info.loops[anc].blocks.push_back(idx);
            loop_info.loops[anc].block_set.insert(idx);
        }

        return idx;
    }

    bool processLoop(size_t idx) {
        for(auto b : loop_info.loops[idx].blocks)
            for(auto& inst : fn.blocks[b].instructions)
                if(inst.opcode == IR::Opcode::Call)
                    return false;
        vector<uint8_t> def_in_loop(fn.next_value, 0);
        for(auto b : loop_info.loops[idx].blocks)
            for(auto& inst : fn.blocks[b].instructions) 
                if(inst.result) def_in_loop[inst.result->number] = 1;
        vector<Site> hoist;
        bool progress = true;
        while(progress) {
            progress = false;
            for(auto b : loop_info.loops[idx].blocks) {
                auto& block = fn.blocks[b];
                for(size_t i = 0; i < block.instructions.size(); i++) {
                    auto& inst = block.instructions[i];
                    if(!inst.result || !def_in_loop[inst.result->number]) continue;
                    if(!isSafeToHoist(inst)) continue;
                    bool can_hoist = true;
                    for(auto& op : inst.operands) if(op.kind == IR::OperandKind::Register && def_in_loop[op.number]) {can_hoist = false; break;}
                    if(!can_hoist) continue;
                    hoist.push_back({b, i});
                    def_in_loop[inst.result->number] = 0;
                    progress = true;
                }
            }
        }
        if(hoist.empty()) return false;
        IR::BlockId preheader = getOrCreatePreheader(idx);
        if(preheader == DomTree::kInvalid) return false;
        map<IR::BlockId, set<size_t>> moved;
        for(auto& site : hoist) {
            auto& inst = fn.blocks[site.block].instructions[site.inst_idx];
            fn.blocks[preheader].instructions.push_back(std::move(inst));
            moved[site.block].insert(site.inst_idx);
        }
        for(auto& [b, idxs] : moved) {
            auto& block = fn.blocks[b];
            vector<IR::Instruction> new_insts;
            new_insts.reserve(block.instructions.size() - idxs.size());
            for(size_t i = 0; i < block.instructions.size(); i++) if(!idxs.count(i)) new_insts.push_back(std::move(block.instructions[i]));
            block.instructions = std::move(new_insts);
        }
        return true;
    }

    bool run() {
        if(loop_info.loops.empty()) return false;
        vector<size_t> l(loop_info.loops.size());
        for(size_t i = 0; i < loop_info.loops.size(); i++) l[i] = i;
        sort(l.begin(), l.end(), [&](size_t a, size_t b) {return loop_info.loops[a].depth == loop_info.loops[b].depth ? a < b : loop_info.loops[a].depth > loop_info.loops[b].depth;});
        bool changed = false;
        for(auto idx : l) changed |= processLoop(idx);
        return changed;
    }
};

}

bool runLICM(IR::Function& fn) {
    if(fn.external || fn.blocks.empty()) return false;
    LICMPass pass(fn);
    return pass.run();
}

}