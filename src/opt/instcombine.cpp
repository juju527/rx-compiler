#include "ir.hpp"
#include "opt_passes.hpp"
#include "analysis.hpp"
#include <optional>
#include <map>
#include <bit>

using std::map;
using std::optional;
using std::nullopt;

namespace rx::Opt {

namespace {

uint32_t maskByType(uint32_t v, IR::TypeId ty) {
    if(ty == IR::I1) return v & 1u;
    if(ty == IR::I8) return v & 0xFFu;
    return v;
}
uint32_t allOnes(IR::TypeId ty) {
    if(ty == IR::I1) return 1u;
    if(ty == IR::I8) return 0xFFu;
    return 0xFFFFFFFFu;
}
bool sameOperand(const IR::Operand& a, const IR::Operand& b) {
    if(a.kind != b.kind || a.type != b.type) return false;
    if(a.kind == IR::OperandKind::Global) return a.symbol == b.symbol;
    return a.number == b.number;
}
bool isConstant(const IR::Operand& op) {return op.kind == IR::OperandKind::Constant;}
bool isConstVal(const IR::Operand& op, uint32_t val) {return isConstant(op) && maskByType(op.number, op.type) == val;}
// 交换左右操作数
IR::Predicate swapPred(IR::Predicate pred) {
    switch(pred) {
        case IR::Predicate::EQ: return IR::Predicate::EQ;
        case IR::Predicate::NE: return IR::Predicate::NE;
        case IR::Predicate::SLT: return IR::Predicate::SGT;
        case IR::Predicate::SLE: return IR::Predicate::SGE;
        case IR::Predicate::SGT: return IR::Predicate::SLT;
        case IR::Predicate::SGE: return IR::Predicate::SLE;
        case IR::Predicate::ULT: return IR::Predicate::UGT;
        case IR::Predicate::ULE: return IR::Predicate::UGE;
        case IR::Predicate::UGT: return IR::Predicate::ULT;
        case IR::Predicate::UGE: return IR::Predicate::ULE;
        default: return pred;
    }
}
// 逻辑取反
IR::Predicate invertPred(IR::Predicate pred) {
    switch(pred) {
        case IR::Predicate::EQ: return IR::Predicate::NE;
        case IR::Predicate::NE: return IR::Predicate::EQ;
        case IR::Predicate::SLT: return IR::Predicate::SGE;
        case IR::Predicate::SLE: return IR::Predicate::SGT;
        case IR::Predicate::SGT: return IR::Predicate::SLE;
        case IR::Predicate::SGE: return IR::Predicate::SLT;
        case IR::Predicate::ULT: return IR::Predicate::UGE;
        case IR::Predicate::ULE: return IR::Predicate::UGT;
        case IR::Predicate::UGT: return IR::Predicate::ULE;
        case IR::Predicate::UGE: return IR::Predicate::ULT;
        default: return pred;
    }
}

constexpr IR::BlockId kNoDef = ~size_t(0);
struct Site {
    IR::BlockId block = kNoDef;
    size_t inst_idx = 0;
};

struct  InstCombinePass {
    IR::Function& fn;
    CFGInfo cfg;
    vector<Site> def_site;
    map<uint32_t, IR::Operand> replace_map;
    bool changed = false;
    explicit InstCombinePass(IR::Function& fn): fn(fn), cfg(buildCFG(fn)), def_site(fn.next_value){}

    void buildDefs() {
        for(size_t b = 0; b < fn.blocks.size(); b++) {
            auto& block = fn.blocks[b];
            for(size_t i = 0; i < block.instructions.size(); i++) {
                auto& inst = block.instructions[i];
                if(inst.result) def_site[inst.result->number] = {b, i};
            }
        }
        return ;
    }

    void rewriteOp(IR::Operand& op) {
        while(op.kind == IR::OperandKind::Register) {
            if(replace_map.contains(op.number)) op = replace_map.at(op.number);
            else break;
        }
        return ;
    }
    const IR::Instruction* getDefInst(const IR::Operand& op) {
        if(op.kind != IR::OperandKind::Register || op.number >= def_site.size()) return nullptr;
        auto d = def_site[op.number];
        if(d.block == kNoDef) return nullptr;
        return &fn.blocks[d.block].instructions[d.inst_idx];
    }

    void canonicalize(IR::Instruction& inst) {
        switch(inst.opcode) {
            case IR::Opcode::Add: case IR::Opcode::Mul:
            case IR::Opcode::And: case IR::Opcode::Or: case IR::Opcode::Xor: {
                if(isConstant(inst.operands[0]) && !isConstant(inst.operands[1]))
                    std::swap(inst.operands[0], inst.operands[1]), changed = true;
                break;
            }
            case IR::Opcode::ICmp: {
                if(isConstant(inst.operands[0]) && !isConstant(inst.operands[1])) {
                    std::swap(inst.operands[0], inst.operands[1]);
                    inst.predicate = swapPred(inst.predicate);
                    changed = true;
                }
                break;
            }
            default: break;
        }
        return ;
    }

    optional<IR::Operand> trySimplify(IR::Instruction& inst) {
        switch(inst.opcode) {
            case IR::Opcode::Add: {
                if(isConstVal(inst.operands[1], 0)) return inst.operands[0];
                break;
            }
            case IR::Opcode::Sub: {
                if(isConstVal(inst.operands[1], 0)) return inst.operands[0];
                if(sameOperand(inst.operands[0], inst.operands[1])) return IR::constant(inst.result->type, 0);
                break;
            }
            case IR::Opcode::Mul: {
                if(isConstVal(inst.operands[1], 1)) return inst.operands[0];
                if(isConstVal(inst.operands[1], 0)) return IR::constant(inst.result->type, 0);
                break;
            }
            case IR::Opcode::SDiv: case IR::Opcode::UDiv: {
                if(isConstVal(inst.operands[1], 1)) return inst.operands[0];
                break;
            }
            case IR::Opcode::SRem: case IR::Opcode::URem: {
                if(isConstVal(inst.operands[1], 1)) return IR::constant(inst.result->type, 0);
                break;
            }
            case IR::Opcode::And: {
                if(isConstVal(inst.operands[1], allOnes(inst.result->type))) return inst.operands[0];
                if(isConstVal(inst.operands[1], 0)) return IR::constant(inst.result->type, 0);
                if(sameOperand(inst.operands[0], inst.operands[1])) return inst.operands[0];
                break;
            }
            case IR::Opcode::Or: {
                if(isConstVal(inst.operands[1], 0)) return inst.operands[0];
                if(isConstVal(inst.operands[1], allOnes(inst.result->type))) return IR::constant(inst.result->type, allOnes(inst.result->type));
                if(sameOperand(inst.operands[0], inst.operands[1])) return inst.operands[0];
                break;
            }
            case IR::Opcode::Xor: {
                if(isConstVal(inst.operands[1], 0)) return inst.operands[0];
                if(sameOperand(inst.operands[0], inst.operands[1])) return IR::constant(inst.result->type, 0);
                break;
            }
            case IR::Opcode::Shl: case IR::Opcode::LShr: case IR::Opcode::AShr: {
                if(isConstVal(inst.operands[1], 0)) return inst.operands[0];
                if(isConstVal(inst.operands[0], 0)) return IR::constant(inst.result->type, 0);
                break;
            }
            case IR::Opcode::ICmp: {
                if(sameOperand(inst.operands[0], inst.operands[1])) {
                    if(inst.predicate == IR::Predicate::EQ || inst.predicate == IR::Predicate::SLE || inst.predicate == IR::Predicate::SGE || inst.predicate == IR::Predicate::ULE || inst.predicate == IR::Predicate::UGE) return IR::constant(IR::I1, 1);
                    return IR::constant(IR::I1, 0);
                }
                if(inst.operands[0].type == IR::I1 && inst.operands[1].type == IR::I1 && isConstant(inst.operands[1])) {
                    if(inst.predicate == IR::Predicate::EQ && inst.operands[1].number == 1) return inst.operands[0];
                    else if(inst.predicate == IR::Predicate::NE && inst.operands[1].number == 0) return inst.operands[0];
                }
                break;
            }
            case IR::Opcode::ZExt: {
                if(inst.operands[0].type == inst.result->type) return inst.operands[0];
                break;
            }
            case IR::Opcode::Trunc: {
                if(inst.operands[0].type == inst.result->type) return inst.operands[0];
                auto def_inst = getDefInst(inst.operands[0]);
                if(def_inst && def_inst->opcode == IR::Opcode::ZExt && def_inst->operands[0].type == inst.result->type) return def_inst->operands[0];
                break;
            }
            case IR::Opcode::GEP: {
                if(inst.operands.size() == 2 && isConstVal(inst.operands[1], 0)) return inst.operands[0];
                break;
            }
            default: break;
        }
        return nullopt;
    }

    bool combineInPlace(IR::Instruction& inst) {
        if(inst.opcode == IR::Opcode::Mul && inst.result->type == IR::I32 && isConstant(inst.operands[1])) {
            uint32_t c= inst.operands[1].number;
            if(c > 1 && (c & (c - 1)) == 0) {
                inst.opcode = IR::Opcode::Shl;
                inst.operands[1] = IR::constant(inst.operands[0].type, std::countr_zero(c));
                return true;
            }
        }
        switch(inst.opcode) {
            case IR::Opcode::Add: case IR::Opcode::Sub: case IR::Opcode::And: case IR::Opcode::Or: case IR::Opcode::Xor: {
                auto def = getDefInst(inst.operands[0]);
                if(isConstant(inst.operands[1]) && def && def->operands.size() == 2 && isConstant(def->operands[1])) {
                    uint32_t c1 = inst.operands[1].number;
                    uint32_t c2 = def->operands[1].number;
                    if(inst.opcode == def->opcode) {
                        uint32_t new_c = 0;
                        switch(inst.opcode) {
                            case IR::Opcode::Add: new_c = maskByType(c1 + c2, inst.result->type); break;
                            case IR::Opcode::Sub: new_c = maskByType(c2 + c1, inst.result->type); break;
                            case IR::Opcode::And: new_c = maskByType(c1 & c2, inst.result->type); break;
                            case IR::Opcode::Or: new_c = maskByType(c1 | c2, inst.result->type); break;
                            case IR::Opcode::Xor: new_c = maskByType(c1 ^ c2, inst.result->type); break;
                            default: break;
                        }
                        inst.operands[0] = def->operands[0];
                        inst.operands[1] = IR::constant(inst.result->type, new_c);
                        return true;
                    }
                    if(inst.opcode == IR::Opcode::Add && def->opcode == IR::Opcode::Sub) {
                        uint32_t new_c = maskByType(c1 - c2, inst.result->type);
                        inst.operands[0] = def->operands[0];
                        inst.operands[1] = IR::constant(inst.result->type, new_c);
                        return true;
                    }
                    if(inst.opcode == IR::Opcode::Sub && def->opcode == IR::Opcode::Add) {
                        uint32_t new_c = maskByType(c1 - c2, inst.result->type);
                        inst.operands[0] = def->operands[0];
                        inst.operands[1] = IR::constant(inst.result->type, new_c);
                        return true;
                    }
                }
                break;
            }
            default: break;
        }

        bool local = false;
        if(inst.opcode == IR::Opcode::ICmp && inst.operands[0].type == IR::I1 && inst.operands[1].type == IR::I1 && isConstant(inst.operands[1])) {
            if((inst.predicate == IR::Predicate::EQ && inst.operands[1].number == 0) || (inst.predicate == IR::Predicate::NE && inst.operands[1].number == 1)) {
                inst.opcode = IR::Opcode::Xor;
                inst.operands[1] = IR::constant(IR::I1, 1);
                local = true;
            }
        }
        if(inst.opcode == IR::Opcode::Xor && inst.result->type == IR::I1 && isConstVal(inst.operands[1], 1)) {
            auto def = getDefInst(inst.operands[0]);
            if(def && def->opcode == IR::Opcode::ICmp) {
                inst.opcode = IR::Opcode::ICmp;
                inst.predicate = invertPred(def->predicate);
                inst.operands = def->operands;
                local = true;
            }
        }
        return local;
    }

    bool splitIndexedGepOffset() {
        bool flag = false;
        def_site.assign(fn.next_value, {});
        buildDefs();
        auto elemStride = [&](IR::TypeId ty) -> int64_t {
            if(ty == IR::I1 || ty == IR::I8) return 1;
            if(ty == IR::I32 || ty == IR::Ptr) return 4;
            return 0;
        };
        for(auto b : cfg.rpo) {
            auto& block = fn.blocks[b];
            bool tag = false;
            vector<IR::Instruction> newinst;newinst.reserve(block.instructions.size());
            for(size_t i = 0; i < block.instructions.size(); i++) {
                auto &inst = block.instructions[i];
                if(inst.opcode != IR::Opcode::GEP || inst.result == nullopt || inst.operands.size() != 2) {
                    newinst.push_back(inst);
                    continue;
                }
                int64_t stride = elemStride(inst.memory_type);
                if(stride == 0) {newinst.push_back(inst); continue;}
                auto def = getDefInst(inst.operands[1]);
                if(def && def->operands.size() == 2 && def->result->type == IR::I32) {
                    if(def->opcode == IR::Opcode::Add || def->opcode == IR::Opcode::Sub) {
                        if(isConstant(def->operands[1])) {
                            int64_t c = (int32_t)(def->operands[1].number);
                            int64_t delta = (def->opcode == IR::Opcode::Add ? c : -c);
                            int64_t off = delta * stride;
                            if(off != 0 && off >= -2048 && off < 2048) {
                                IR::Operand tmp{.type = IR::Ptr, .kind = IR::OperandKind::Register, .number = fn.next_value++};
                                IR::Instruction newgep{.opcode = IR::Opcode::GEP, .result = tmp, .operands = {inst.operands[0], def->operands[0]}, .memory_type = inst.memory_type,};
                                newinst.push_back(newgep);
                                inst.operands[0] = tmp, inst.operands[1] = IR::constant(IR::I32, delta);
                                newinst.push_back(inst);
                                tag = true;
                                continue;
                            }
                        }
                    }
                }
                newinst.push_back(inst);
            }
            if(tag) {
                block.instructions = std::move(newinst);
                def_site.resize(fn.next_value);
                for(size_t i = 0; i < block.instructions.size(); i++) {
                    const auto& result = block.instructions[i].result;
                    if(result) def_site[result->number] = {b, i};
                }
                flag = true;
            }
        }
        return flag;
    }

    bool run() {
        buildDefs();
        for(auto b : cfg.rpo) {
            auto& block = fn.blocks[b];
            for(size_t i = 0; i < block.instructions.size(); i++) {
                auto& inst = block.instructions[i];
                if(inst.opcode == IR::Opcode::Phi) continue;
                for(auto& op : inst.operands) rewriteOp(op);
                canonicalize(inst);
                auto rep = trySimplify(inst);
                if(rep) {
                    replace_map[inst.result->number] = *rep;
                    changed = true;
                    continue;
                }
                if(combineInPlace(inst)) {
                    changed = true;
                    auto rep = trySimplify(inst);
                    if(rep) replace_map[inst.result->number] = *rep;
                }
            }
            if(block.terminator == nullopt) continue;
            auto& term = *block.terminator;
            for(auto& op : term.operands) rewriteOp(op);
            if(term.opcode == IR::Opcode::CondBr) {
                auto def = getDefInst(term.operands[0]);
                if(def && def->opcode == IR::Opcode::Xor && def->result->type == IR::I1 && isConstVal(def->operands[1], 1)) {
                    term.opcode = IR::Opcode::CondBr;
                    term.operands[0] = def->operands[0];
                    std::swap(term.targets[0], term.targets[1]);
                    changed = true;
                }
            }
        }
        if(!replace_map.empty()) {
            for(size_t b = 0; b < fn.blocks.size(); b++) {
                auto& block = fn.blocks[b];
                vector<IR::Instruction> new_insts;new_insts.reserve(block.instructions.size());
                for(auto& inst : block.instructions) {
                    for(auto& op : inst.operands) rewriteOp(op);
                    if(inst.result && replace_map.contains(inst.result->number)) continue;
                    new_insts.push_back(std::move(inst));
                }
                if(block.terminator) for(auto& op : block.terminator->operands) rewriteOp(op);
                block.instructions = std::move(new_insts);
            }
            changed = true;
        }
        changed |= splitIndexedGepOffset();
        return changed;
    }
};

}

bool runInstCombine(IR::Function& fn) {
    if(fn.external || fn.blocks.empty()) return false;    
    return InstCombinePass(fn).run();
}

}