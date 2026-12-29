#include "ir.hpp"
#include "opt_passes.hpp"
#include "analysis.hpp"
#include <map>
#include <compare>
#include <string>
#include <stdexcept>
#include <utility>
#include <vector>

using std::map;
using std::string;
using std::vector;

namespace rx::Opt {

namespace {

uint32_t maskByType(uint32_t v, IR::TypeId ty) {
    if(ty == IR::I1) return v & 1u;
    if(ty == IR::I8) return v & 0xFFu;
    return v;
}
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
bool isCommutative(IR::Opcode op) {
    switch(op) {
        case IR::Opcode::Add: case IR::Opcode::Mul:
        case IR::Opcode::And: case IR::Opcode::Or: case IR::Opcode::Xor:
            return true;
        default:
            return false;
    }
}
bool isValueNumberable(IR::Opcode op) {
    switch(op) {
        case IR::Opcode::Add: case IR::Opcode::Sub: case IR::Opcode::Mul:
        case IR::Opcode::SDiv: case IR::Opcode::UDiv: case IR::Opcode::SRem: case IR::Opcode::URem:
        case IR::Opcode::And: case IR::Opcode::Or: case IR::Opcode::Xor:
        case IR::Opcode::Shl: case IR::Opcode::LShr: case IR::Opcode::AShr:
        case IR::Opcode::ICmp: case IR::Opcode::ZExt: case IR::Opcode::Trunc: case IR::Opcode::GEP:
            return true;
        default:
            return false;
    }
}

struct OperandKey {
    IR::OperandKind kind;
    IR::TypeId type;
    uint32_t number;
    string symbol;
    auto operator<=>(const OperandKey&) const = default;
};
OperandKey makeOperandKey(const IR::Operand& op) {
    switch(op.kind) {
        case IR::OperandKind::Constant:
            return OperandKey{op.kind, op.type, maskByType(op.number, op.type), ""};
        case IR::OperandKind::Global:
            return OperandKey{op.kind, op.type, 0, op.symbol};
        case IR::OperandKind::Register: case IR::OperandKind::Parameter:
            return OperandKey{op.kind, op.type, op.number, ""};
        default:
            throw std::logic_error("Unexpected operand kind");
    }
}

struct ExprKey {
    IR::Opcode op;
    IR::TypeId res_ty = IR::Void, mem_ty = IR::Void;
    IR::Predicate pred = IR::Predicate::EQ;
    vector<OperandKey> operands;
    auto operator<=>(const ExprKey&) const = default;
};
ExprKey makeExprKey(const IR::Instruction& inst) {
    ExprKey key;
    key.op = inst.opcode;
    key.res_ty = inst.result->type;
    key.mem_ty = (inst.opcode == IR::Opcode::GEP) ? inst.memory_type : IR::Void;
    key.pred = (inst.opcode == IR::Opcode::ICmp) ? inst.predicate : IR::Predicate::EQ;
    key.operands.reserve(inst.operands.size());
    for(auto& op: inst.operands) key.operands.push_back(makeOperandKey(op));
    if(key.operands.size() == 2 && key.operands[0] > key.operands[1]) {
        if(isCommutative(inst.opcode)) std::swap(key.operands[0], key.operands[1]);
        else if(inst.opcode == IR::Opcode::ICmp) {
            std::swap(key.operands[0], key.operands[1]);
            key.pred = swapPred(inst.predicate);
        }
    }
    return key;
}

struct MemKey {
    OperandKey addr;
    IR::TypeId mem_ty = IR::Void;
    auto operator<=>(const MemKey&) const = default;
};

struct GVNPass {
    IR::Function& fn;
    CFGInfo cfg;
    DomTree dom;
    map<ExprKey, IR::Operand> expr_table;
    map<uint32_t, IR::Operand> replace_map;
    explicit GVNPass(IR::Function& f) : fn(f), cfg(buildCFG(f)), dom(buildDomTree(cfg)) {}

    void rewriteOp(IR::Operand& op) {
        while (op.kind == IR::OperandKind::Register) {
            auto it = replace_map.find(op.number);
            if(it != replace_map.end()) op = it->second;
            else break;
        }
        return ;
    }
    void visitBlock(IR::BlockId b) {
        vector<ExprKey> ins;
        map<MemKey, IR::Operand> mem_table;
        for(auto& inst: fn.blocks[b].instructions) {
            if(inst.opcode == IR::Opcode::Phi) continue;
            for(auto& op: inst.operands) rewriteOp(op);
            if(inst.opcode == IR::Opcode::Call) { mem_table.clear(); continue; }
            else if(inst.opcode == IR::Opcode::Store) {
                mem_table.clear();
                if(inst.operands.size() == 2 && inst.operands[0].type == inst.memory_type) {
                    MemKey key{makeOperandKey(inst.operands[1]), inst.memory_type};
                    mem_table[key] = inst.operands[0];
                    continue;
                }
            }
            else if(inst.opcode == IR::Opcode::Load) {
                if(inst.result && inst.operands.size() == 1 && inst.result->type == inst.memory_type) {
                    MemKey key{makeOperandKey(inst.operands[0]), inst.memory_type};
                    auto it = mem_table.find(key);
                    if(it != mem_table.end()) replace_map[inst.result->number] = it->second;
                    else mem_table.emplace(std::move(key),*inst.result);
                    continue;
                }
            }
            if(!inst.result || !isValueNumberable(inst.opcode)) continue;
            auto key = makeExprKey(inst);
            auto it = expr_table.find(key);
            if(it == expr_table.end()) expr_table.emplace(key, *inst.result), ins.push_back(std::move(key));
            else replace_map[inst.result->number] = it->second;
        }
        mem_table.clear();
        for(auto child : dom.children[b]) visitBlock(child);
        for(auto& key: ins) expr_table.erase(key);
        return ;
    }
    bool applyReplacements() {
        if(replace_map.empty()) return false;
        for(auto& block: fn.blocks){
            vector<IR::Instruction> new_insts;
            new_insts.reserve(block.instructions.size());
            for(auto& inst: block.instructions) {
                for(auto& op: inst.operands) rewriteOp(op);
                if(inst.result && replace_map.contains(inst.result->number)) continue;
                new_insts.push_back(std::move(inst));
            }
            if(block.terminator)
                for(auto& op: block.terminator->operands) rewriteOp(op);
            block.instructions = std::move(new_insts);
        }
        return true;
    }
    bool run() {
        visitBlock(0);
        return applyReplacements();
    }
};


}


bool runGVN(IR::Function& fn) {
    if(fn.external || fn.blocks.empty()) return false;
    return GVNPass(fn).run();
}


}