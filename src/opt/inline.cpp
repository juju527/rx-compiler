#include "ir.hpp"
#include "opt_passes.hpp"
#include "analysis.hpp"
#include <functional>
#include <utility>
#include <vector>
#include <string>
#include <map>
#include <set>

using std::map;
using std::set;
using std::pair;
using std::vector;
using std::string;
using std::function;

namespace rx::Opt {

namespace {

constexpr size_t kMaxInlineInsts = 40, kMaxInlineBlocks = 8;
constexpr size_t kSingleCallerInsts = 120, kSingleCallerBlocks = 16;
constexpr size_t kMaxCallerInsts = 600;

struct Inliner {
    vector<IR::Function*> funcs;
    map<string, size_t> name2id;
    vector<uint32_t> fn_insts;
    vector<size_t> call_count;
    vector<vector<size_t>> callees;
    vector<uint8_t> is_recursive;
    vector<size_t> order;
    Inliner(IR::Module& module) {
        funcs.reserve(module.functions.size());
        for(auto& [name, fn]: module.functions) {
            if(fn.external) continue;
            name2id[name] = funcs.size();
            funcs.push_back(&fn);
        }
        call_count.resize(funcs.size());
        callees.resize(funcs.size());
        fn_insts.resize(funcs.size());
        is_recursive.resize(funcs.size());
        order.reserve(funcs.size());
    }
    void analyzeCallGraph() {
        for(size_t i = 0; i < funcs.size(); ++i) {
            auto& fn = *funcs[i];
            for(auto& bb: fn.blocks) {
                fn_insts[i] += bb.instructions.size();
                for(auto& inst: bb.instructions) {
                    if(inst.opcode == IR::Opcode::Call) {
                        auto callee_name = inst.callee;
                        if(name2id.count(callee_name)) {
                            size_t callee_id = name2id[callee_name];
                            call_count[callee_id]++;
                            callees[i].push_back(callee_id);
                        }
                    }
                }
            }
        }
        for(size_t i = 0; i < funcs.size(); ++i) {
            set<size_t> visited;
            function<void(size_t)> dfs = [&](size_t u) {
                visited.insert(u);
                for(auto v: callees[u]) if(!visited.contains(v))dfs(v);
            };
            for(auto v: callees[i]) if(!visited.contains(v)) dfs(v);
            if(visited.count(i)) is_recursive[i] = true;
        }
        set<size_t> visited;
        function<void(size_t)> dfs = [&](size_t u) {
            visited.insert(u);
            for(auto v: callees[u]) if(!visited.contains(v))dfs(v);
            order.push_back(u);
        };
        for(size_t i = 0; i < funcs.size(); ++i) if(!visited.contains(i)) dfs(i);
    }

    bool canInline(size_t caller, size_t callee) {
        if(funcs[callee]->signature.variadic || is_recursive[callee] || funcs[callee]->blocks.empty()) return false;
        uint32_t callee_insts = fn_insts[callee], callee_blocks = funcs[callee]->blocks.size();
        uint32_t caller_insts = fn_insts[caller];
        if(caller_insts + callee_insts > kMaxCallerInsts) return false;
        if(call_count[callee] == 1 && !funcs[callee]->exported) return callee_insts <= kSingleCallerInsts && callee_blocks <= kSingleCallerBlocks;
        return callee_insts <= kMaxInlineInsts && callee_blocks <= kMaxInlineBlocks;
    }

    void inlineCall(IR::Function& caller, size_t bb_index, size_t inst_index, IR::Function& callee) {
        auto call_inst = caller.blocks[bb_index].instructions[inst_index];
        auto call_args = call_inst.operands;
        auto call_result = call_inst.result;
        vector<pair<IR::BlockId, IR::Operand>> ret_sites;

        fn_insts[name2id[caller.symbol]] += fn_insts[name2id[callee.symbol]];

        IR::BasicBlock cont_block;
        for(size_t i = inst_index + 1; i < caller.blocks[bb_index].instructions.size(); i++) cont_block.instructions.push_back(std::move(caller.blocks[bb_index].instructions[i]));
        caller.blocks[bb_index].instructions.resize(inst_index);
        cont_block.terminator = std::move(caller.blocks[bb_index].terminator);

        size_t base_block = caller.blocks.size();
        size_t cont_id = base_block + callee.blocks.size();
        for(auto succ : cont_block.terminator -> targets) {
            for(size_t i = 0; i < caller.blocks[succ].instructions.size(); i++) {
                auto& inst = caller.blocks[succ].instructions[i];
                if(inst.opcode != IR::Opcode::Phi) break;
                for(auto& t : inst.targets) if(t == bb_index) t = cont_id;
            }
        }

        vector<uint32_t> reg_map(callee.next_value, ~uint32_t(0));
        for(auto& a : callee.allocas) reg_map[a.result->number] = caller.next_value++;
        for(auto& bb : callee.blocks)
            for(auto& inst : bb.instructions)
                if(inst.result) reg_map[inst.result->number] = caller.next_value++;
        auto remapOp = [&](IR::Operand& op) {
            if(op.kind == IR::OperandKind::Parameter) return call_args[op.number];
            if(op.kind == IR::OperandKind::Register) {
                auto copy = op;
                copy.number = reg_map[op.number];
                return copy;
            }
            return op;
        };
        for(auto a: callee.allocas) {
            a.result->number = reg_map[a.result->number];
            caller.allocas.push_back(std::move(a));
        }
        IR::Instruction term;
        term.opcode = IR::Opcode::Br;
        term.targets.push_back(base_block);
        caller.blocks[bb_index].terminator = term;
        for(size_t k = 0; k < callee.blocks.size(); k++) {
            auto bb = callee.blocks[k];
            caller.blocks.push_back({});
            for(auto& inst : bb.instructions) {
                for(auto& op : inst.operands) op = remapOp(op);
                if(inst.result) inst.result->number = reg_map[inst.result->number];
                if(inst.opcode == IR::Opcode::Phi) for(auto& t : inst.targets) t += base_block;    
                caller.blocks.back().instructions.push_back(std::move(inst));
            }
            if(bb.terminator) {
                auto term = std::move(*bb.terminator);
                if(term.opcode == IR::Opcode::Ret) {
                    IR::Operand ret_val;
                    if(term.operands.size()) ret_val = remapOp(term.operands[0]);
                    ret_sites.push_back({base_block + k, ret_val});
                    term.opcode = IR::Opcode::Br;term.operands.clear();
                    term.targets = {cont_id};
                }
                else {
                    for(auto& op : term.operands) op = remapOp(op);
                    for(auto& t : term.targets) t += base_block;
                }
                caller.blocks.back().terminator = std::move(term);
            }
        }
        if(call_result) {
            if(ret_sites.size()) {
                IR::Instruction phi;
                phi.opcode = IR::Opcode::Phi;
                phi.result = *call_result;
                for(auto [bb_id, op] : ret_sites) {
                    phi.operands.push_back(op);
                    phi.targets.push_back(bb_id);
                }
                cont_block.instructions.insert(cont_block.instructions.begin(), phi);
                caller.blocks.push_back(cont_block);
                fn_insts[name2id[caller.symbol]]++;
            }
            else {
                caller.blocks.push_back(cont_block);
                for(auto& b : caller.blocks){
                    for(auto& inst : b.instructions)
                        for(auto& op : inst.operands)
                            if(op.kind == IR::OperandKind::Register && op.number == call_result->number) 
                                op = IR::constant(call_result->type, 0);
                    if(b.terminator) {
                        for(auto& op : b.terminator->operands)
                            if(op.kind == IR::OperandKind::Register && op.number == call_result->number) 
                                op = IR::constant(call_result->type, 0);
                    }
                }
            }
        }
        else caller.blocks.push_back(cont_block);
        call_count[name2id[callee.symbol]]--;
        for(auto& b : callee.blocks)
            for(auto& inst : b.instructions)
                if(inst.opcode == IR::Opcode::Call) {
                    auto callee_name = inst.callee;
                    if(name2id.count(callee_name)) {
                        size_t callee_id = name2id[callee_name];
                        call_count[callee_id]++;
                    }
                }
        return ;
    }

    bool inlineFunction(IR::Function& caller) {
        bool changed = false;
        size_t caller_id = name2id[caller.symbol];
        for(size_t b = 0; b < caller.blocks.size(); b++) {
            for(size_t i = 0; i < caller.blocks[b].instructions.size(); i++) {
                auto& inst = caller.blocks[b].instructions[i];
                if(inst.opcode != IR::Opcode::Call) continue;
                if(!name2id.contains(inst.callee)) continue;
                size_t callee_id = name2id[inst.callee];
                if(!canInline(caller_id, callee_id)) continue;
                inlineCall(caller, b, i, *funcs[callee_id]);
                changed = true;
                break;
            }
        }
        return changed;
    }

    bool run() {
        analyzeCallGraph();
        bool changed = false;
        for(auto id : order) changed |= inlineFunction(*funcs[id]);
        return changed;
    }
};

}

bool runInline(IR::Module& module) {
    return Inliner(module).run();
}

}