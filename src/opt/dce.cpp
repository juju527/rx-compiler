#include "opt_passes.hpp"
#include <string>
#include <set>

using std::set;
using std::string;

namespace rx::Opt {

namespace {
constexpr IR::BlockId kNoDef = ~size_t(0);
constexpr IR::BlockId kAllocaBlock = ~size_t(0) - 1;
struct Site {
    IR::BlockId block = kNoDef;
    size_t inst_idx = 0;
};

struct DCEPass {
    IR::Function& fn;
    vector<Site> def_site;
    vector<int32_t> reg_to_alloca;
    vector<uint8_t> dead_allocas;
    vector<uint8_t> alloca_live;
    vector<vector<uint8_t>> inst_live;
    vector<Site> worklist;// reg def site
    explicit DCEPass(IR::Function& f): fn(f), def_site(fn.next_value), reg_to_alloca(fn.next_value, -1), dead_allocas(fn.allocas.size(), true), alloca_live(fn.allocas.size(), 0), inst_live(fn.blocks.size()) {
        for(size_t b = 0; b < fn.blocks.size(); b++) inst_live[b].resize(fn.blocks[b].instructions.size(), 0);
    }

    void buildDefs() {
        for(size_t i = 0; i < fn.allocas.size(); i++) {
            auto reg = fn.allocas[i].result->number;
            def_site[reg] = {kAllocaBlock, i};
            reg_to_alloca[reg] = i;
        }
        for(size_t b = 0; b < fn.blocks.size(); b++) {
            auto& block = fn.blocks[b];
            for(size_t i = 0; i < block.instructions.size(); i++) {
                auto& inst = block.instructions[i];
                if(inst.result) def_site[inst.result->number] = {b, i};
            }
        }
        return ;
    }

    void markUsedOrEscaped(IR::Operand& op) {
        if(op.kind == IR::OperandKind::Register && reg_to_alloca[op.number] != -1) 
            dead_allocas[reg_to_alloca[op.number]] = false; 
        return ;
    }
    bool isDeadAlloca(IR::Operand& op) {
        if(op.kind == IR::OperandKind::Register && op.number < reg_to_alloca.size() && reg_to_alloca[op.number] != -1) return dead_allocas[reg_to_alloca[op.number]];
        return false;
    }

    void findDeadAllocas() {
        for(size_t b = 0; b < fn.blocks.size(); b++) {
            auto& block = fn.blocks[b];
            for(auto& inst : block.instructions) {
                if(inst.opcode == IR::Opcode::Store) markUsedOrEscaped(inst.operands[0]);
                else for(auto& op : inst.operands) markUsedOrEscaped(op);
            }
            for(auto& op : block.terminator->operands) markUsedOrEscaped(op);
        }
        return ;
    }

    void markInst(IR::BlockId b, size_t i) {
        if(inst_live[b][i]) return ;
        inst_live[b][i] = true;
        worklist.push_back({b, i});
        return ;
    }
    void markOperand(const IR::Operand& op) {
        if(op.kind != IR::OperandKind::Register) return ;
        auto d = def_site[op.number];
        if(d.block == kNoDef) return ;
        if(d.block == kAllocaBlock) alloca_live[d.inst_idx] = true;
        else markInst(d.block, d.inst_idx);
        return ;
    }

    void mark() {
        for(size_t b = 0; b < fn.blocks.size(); b++) {
            for(auto& op : fn.blocks[b].terminator->operands) markOperand(op);
            for(size_t i = 0; i < fn.blocks[b].instructions.size(); i++) {
                auto& inst = fn.blocks[b].instructions[i];
                if(inst.opcode == IR::Opcode::Call) markInst(b, i);
                else if(inst.opcode == IR::Opcode::Store && !isDeadAlloca(inst.operands[1])) markInst(b, i);
            }
        }
        while(worklist.size()) {
            auto site = worklist.back();worklist.pop_back();
            auto& inst = fn.blocks[site.block].instructions[site.inst_idx];
            for(auto& op : inst.operands) markOperand(op);
        }
        return ;
    }

    bool sweep() {
        bool changed = false;
        vector<IR::Instruction> new_allocas;new_allocas.reserve(fn.allocas.size());
        for(size_t i = 0; i < fn.allocas.size(); i++) {
            if(!alloca_live[i]) {changed = true;continue;}
            new_allocas.push_back(std::move(fn.allocas[i]));
        }
        fn.allocas = std::move(new_allocas);
        for(size_t b = 0; b < fn.blocks.size(); b++) {
            auto& block = fn.blocks[b];
            vector<IR::Instruction> new_insts;new_insts.reserve(block.instructions.size());
            for(size_t i = 0; i < block.instructions.size(); i++) {
                if(!inst_live[b][i]) {changed = true;continue;}
                new_insts.push_back(std::move(block.instructions[i]));
            }
            block.instructions = std::move(new_insts);
        }
        return changed;
    }

    bool run() {
        buildDefs();
        findDeadAllocas();
        mark();
        return sweep();
    }
};

}

bool runDCE(IR::Function& fn) {
    if (fn.external || fn.blocks.empty()) return false;
    DCEPass pass(fn);
    return pass.run();
}

bool runDeadFunctionElimination(IR::Module& module) {
    set<string> visited;
    vector<string> worklist;
    for(auto& [name, fn] : module.functions){
        if(fn.exported) {visited.insert(name);worklist.push_back(name);}
        if(fn.external) visited.insert(name);
    }
    while(worklist.size()) {
        auto name = worklist.back();worklist.pop_back();
        auto& fn = module.functions.at(name);
        if(fn.external) continue;
        for(auto& block : fn.blocks) {
            for(auto& inst : block.instructions) {
                if(inst.opcode != IR::Opcode::Call) continue;
                const auto& callee_name = inst.callee;
                if(!visited.contains(callee_name)) {
                    visited.insert(callee_name);
                    worklist.push_back(callee_name);
                }
            }
        }
    }
    return std::erase_if(module.functions, [&](const auto& kv) { return !visited.contains(kv.first); }) > 0;
}

}