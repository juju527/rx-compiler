#include "ir.hpp"
#include "opt_passes.hpp"
#include "analysis.hpp"
#include <cstdint>
#include <set>
#include <vector>
#include <utility>

using std::vector;
using std::pair;
using std::set;

namespace rx::Opt {

namespace {

struct Lattice {
    enum class Kind : uint8_t { Top, Const, Overdefined };
    Kind kind = Kind::Top;
    uint32_t bits = 0;// Const 使用。

    static Lattice top() { return {Kind::Top, 0}; }
    static Lattice constant(uint32_t v) { return {Kind::Const, v}; }
    static Lattice overdefined() { return {Kind::Overdefined, 0}; }
    bool operator==(const Lattice& o) const { return kind == o.kind && (kind != Kind::Const || bits == o.bits); }
};

Lattice meet(const Lattice& a, const Lattice& b) {
    if (a.kind == Lattice::Kind::Top) return b;
    if (b.kind == Lattice::Kind::Top) return a;
    if (a.kind == Lattice::Kind::Const && b.kind == Lattice::Kind::Const) {
        if (a.bits == b.bits) return a;
        return Lattice::overdefined();
    }
    return Lattice::overdefined();
}

uint32_t maskByType(uint32_t v, IR::TypeId ty) {
    if(ty == IR::I1) return v & 1u;
    if(ty == IR::I8) return v & 0xFFu;
    return v;
}

Lattice foldBinary(IR::Opcode op, IR::TypeId ty, uint32_t lhs_bits, uint32_t rhs_bits) {
    Lattice res = Lattice::constant(0);
    switch(op) {
        case IR::Opcode::Add: res.bits = maskByType(lhs_bits + rhs_bits, ty); break;
        case IR::Opcode::Sub: res.bits = maskByType(lhs_bits - rhs_bits, ty); break;
        case IR::Opcode::Mul: res.bits = maskByType(lhs_bits * rhs_bits, ty); break;
        case IR::Opcode::UDiv: case IR::Opcode::URem: {
            if(rhs_bits == 0) return Lattice::overdefined();
            if(op == IR::Opcode::UDiv) res.bits = maskByType(lhs_bits / rhs_bits, ty);
            else res.bits = maskByType(lhs_bits % rhs_bits, ty);
            break;
        }
        case IR::Opcode::SDiv: case IR::Opcode::SRem: {
            int32_t lhs_s = lhs_bits;
            int32_t rhs_s = rhs_bits;
            if(rhs_s == 0) return Lattice::overdefined();
            if(lhs_s == INT32_MIN && rhs_s == -1) res.bits = op == IR::Opcode::SDiv ? 0x80000000u : 0u;
            else if(op == IR::Opcode::SDiv) res.bits = maskByType(lhs_s / rhs_s, ty);
            else res.bits = maskByType(lhs_s % rhs_s, ty);
            break;
        }
        case IR::Opcode::And: res.bits = maskByType(lhs_bits & rhs_bits, ty); break;
        case IR::Opcode::Or:  res.bits = maskByType(lhs_bits | rhs_bits, ty); break;
        case IR::Opcode::Xor: res.bits = maskByType(lhs_bits ^ rhs_bits, ty); break;
        case IR::Opcode::Shl: case IR::Opcode::LShr: case IR::Opcode::AShr: {
            uint32_t shift = rhs_bits & 0x1Fu;
            if(op == IR::Opcode::Shl) res.bits = maskByType(lhs_bits << shift, ty);
            else if(op == IR::Opcode::LShr) res.bits = maskByType(lhs_bits >> shift, ty);
            else res.bits = maskByType((int32_t)(lhs_bits) >> shift, ty);
            break;
        }
        default: return Lattice::overdefined();
    }
    return res;
}

Lattice foldICmp(IR::Predicate pred, IR::TypeId lhs_ty, IR::TypeId rhs_ty, uint32_t lhs_bits, uint32_t rhs_bits) {
    auto a = maskByType(lhs_bits, lhs_ty);
    auto b = maskByType(rhs_bits, rhs_ty);
    switch(pred) {
        case IR::Predicate::EQ:  return Lattice::constant(a == b ? 1 : 0);
        case IR::Predicate::NE:  return Lattice::constant(a != b ? 1 : 0);
        case IR::Predicate::UGT: return Lattice::constant(a > b ? 1 : 0);
        case IR::Predicate::UGE: return Lattice::constant(a >= b ? 1 : 0);
        case IR::Predicate::ULT: return Lattice::constant(a < b ? 1 : 0);
        case IR::Predicate::ULE: return Lattice::constant(a <= b ? 1 : 0);
        case IR::Predicate::SGT: return Lattice::constant((int32_t)a > (int32_t)b ? 1 : 0);
        case IR::Predicate::SGE: return Lattice::constant((int32_t)a >= (int32_t)b ? 1 : 0);
        case IR::Predicate::SLT: return Lattice::constant((int32_t)a < (int32_t)b ? 1 : 0);
        case IR::Predicate::SLE: return Lattice::constant((int32_t)a <= (int32_t)b ? 1 : 0);
        default: return Lattice::overdefined();
    }
}

constexpr size_t kTerminator = ~size_t(0);
struct UseSite {
    IR::BlockId block;
    size_t inst_idx;
};

struct SCCPSolver {
    IR::Function& fn;
    vector<Lattice> values;
    vector<vector<UseSite>> users;
    vector<uint8_t> block_exec;
    set<pair<IR::BlockId, IR::BlockId>> edge_exec;
    vector<pair<IR::BlockId, IR::BlockId>> cfg_worklist;
    vector<uint32_t> ssa_worklist;

    explicit SCCPSolver(IR::Function& f): fn(f), values(f.next_value, Lattice::top()), users(f.next_value), block_exec(f.blocks.size(), 0) {}

    void init() {
        for(const auto& inst : fn.allocas) values[inst.result->number] = Lattice::overdefined();
        for(size_t b = 0; b < fn.blocks.size(); b++) {
            const auto& block = fn.blocks[b];
            for(size_t i = 0; i < block.instructions.size(); i++) {
                const auto& inst = block.instructions[i];
                for(const auto& op : inst.operands) if(op.kind == IR::OperandKind::Register) users[op.number].push_back({b, i});
            }
            for(const auto& op : block.terminator->operands) if(op.kind == IR::OperandKind::Register) users[op.number].push_back({b, kTerminator});
        }
        return ;
    }

    Lattice evalOperand(const IR::Operand& op) const {
        if(op.kind == IR::OperandKind::Constant) return Lattice::constant(op.number);
        if(op.kind == IR::OperandKind::Register) return values[op.number];
        return Lattice::overdefined();
    }

    void updateValue(uint32_t reg, Lattice next) {
        next = meet(values[reg], next);
        if(next == values[reg]) return ;
        values[reg] = next;
        ssa_worklist.push_back(reg);
        return ;
    }

    void markEdge(IR::BlockId from, IR::BlockId to) {
        if(edge_exec.insert({from, to}).second) cfg_worklist.push_back({from, to});
        return ;
    }

    Lattice evalPhi(IR::BlockId b, const IR::Instruction& inst) const {
        Lattice res = Lattice::top();
        for(size_t k = 0; k < inst.operands.size(); k++)
            if(edge_exec.contains({inst.targets[k], b}))
                res = meet(res, evalOperand(inst.operands[k]));
        return res;
    }

    Lattice evalBinary(const IR::Instruction& inst) const {
        auto lhs = evalOperand(inst.operands[0]);
        auto rhs = evalOperand(inst.operands[1]);
        if(inst.opcode == IR::Opcode::Mul || inst.opcode == IR::Opcode::And) {
            if(lhs.kind == Lattice::Kind::Const && lhs.bits == 0) return Lattice::constant(0);
            if(rhs.kind == Lattice::Kind::Const && rhs.bits == 0) return Lattice::constant(0);
        }
        if(lhs.kind == Lattice::Kind::Overdefined || rhs.kind == Lattice::Kind::Overdefined) return Lattice::overdefined();
        if(lhs.kind == Lattice::Kind::Top || rhs.kind == Lattice::Kind::Top) return Lattice::top();
        return foldBinary(inst.opcode, inst.result->type, lhs.bits, rhs.bits);
    }

    Lattice evalICmp(const IR::Instruction& inst) const {
        auto lhs = evalOperand(inst.operands[0]);
        auto rhs = evalOperand(inst.operands[1]);
        if(lhs.kind == Lattice::Kind::Overdefined || rhs.kind == Lattice::Kind::Overdefined) return Lattice::overdefined();
        if(lhs.kind == Lattice::Kind::Top || rhs.kind == Lattice::Kind::Top) return Lattice::top();
        return foldICmp(inst.predicate, inst.operands[0].type, inst.operands[1].type, lhs.bits, rhs.bits);
    }

    Lattice evalConvert(const IR::Instruction& inst) const {
        auto src = evalOperand(inst.operands[0]);
        if(src.kind == Lattice::Kind::Overdefined) return Lattice::overdefined();
        if(src.kind == Lattice::Kind::Top) return Lattice::top();
        if(inst.opcode == IR::Opcode::ZExt) return Lattice::constant(maskByType(src.bits, inst.operands[0].type));
        return Lattice::constant(maskByType(src.bits, inst.result->type));
    }

    void visitInst(IR::BlockId b, size_t i) {
        if(i == kTerminator) {
            const auto& term = fn.blocks[b].terminator;
            if(term->opcode == IR::Opcode::Br) markEdge(b, term->targets[0]);
            else if(term->opcode == IR::Opcode::CondBr) {
                auto cond = evalOperand(term->operands[0]);
                if(cond.kind == Lattice::Kind::Const) {
                    if(cond.bits != 0) markEdge(b, term->targets[0]);
                    else markEdge(b, term->targets[1]);
                }
                else if(cond.kind == Lattice::Kind::Overdefined) {
                    markEdge(b, term->targets[0]);
                    markEdge(b, term->targets[1]);
                }
            }
            return ;
        }
        const auto& inst = fn.blocks[b].instructions[i];
        switch(inst.opcode) {
            case IR::Opcode::Phi: updateValue(inst.result->number, evalPhi(b, inst)); break;
            case IR::Opcode::Add: case IR::Opcode::Sub: case IR::Opcode::Mul: case IR::Opcode::UDiv:
            case IR::Opcode::URem: case IR::Opcode::SDiv: case IR::Opcode::SRem:
            case IR::Opcode::And: case IR::Opcode::Or:  case IR::Opcode::Xor:
            case IR::Opcode::Shl: case IR::Opcode::LShr: case IR::Opcode::AShr:
                updateValue(inst.result->number, evalBinary(inst));
                break;
            case IR::Opcode::ICmp: updateValue(inst.result->number, evalICmp(inst)); break;
            case IR::Opcode::ZExt: case IR::Opcode::Trunc: updateValue(inst.result->number, evalConvert(inst)); break;
            default: if(inst.result) updateValue(inst.result->number, Lattice::overdefined()); break;
        }
        return ;
    }

    void visitBlockFirstTime(IR::BlockId b) {
        block_exec[b] = 1;
        for (size_t i = 0; i < fn.blocks[b].instructions.size(); i++) visitInst(b, i);
        visitInst(b, kTerminator);
        return ;
    }

    void solve() {
        visitBlockFirstTime(0);
        while (!cfg_worklist.empty() || !ssa_worklist.empty()) {
            while (!cfg_worklist.empty()) {
                auto v = cfg_worklist.back().second;
                cfg_worklist.pop_back();
                if (!block_exec[v]) visitBlockFirstTime(v);
                else {
                    for (size_t i = 0; i < fn.blocks[v].instructions.size(); i++) {
                        if (fn.blocks[v].instructions[i].opcode != IR::Opcode::Phi) break;
                        visitInst(v, i);
                    }
                }
            }
            while (!ssa_worklist.empty()) {
                uint32_t reg = ssa_worklist.back();
                ssa_worklist.pop_back();
                for (const auto& site : users[reg]) {
                    if (!block_exec[site.block]) continue;
                    visitInst(site.block, site.inst_idx);
                }
            }
        }
        return ;
    }

    bool rewrite() {
        bool changed = false;
        for(size_t b = 0; b < fn.blocks.size(); b++) {
            for(auto& inst : fn.blocks[b].instructions) {
                for(auto& op : inst.operands) {
                    if(op.kind == IR::OperandKind::Register && values[op.number].kind == Lattice::Kind::Const) {
                        op = IR::constant(op.type, values[op.number].bits);
                        changed = true;
                    }
                }
            }
            for(auto& op : fn.blocks[b].terminator->operands) {
                if(op.kind == IR::OperandKind::Register && values[op.number].kind == Lattice::Kind::Const) {
                    op = IR::constant(op.type, values[op.number].bits);
                    changed = true;
                }
            }
            if(!block_exec[b]) continue;
            vector<IR::Instruction> new_insts;
            for(auto& inst : fn.blocks[b].instructions) {
                if(inst.result && values[inst.result->number].kind == Lattice::Kind::Const && inst.opcode != IR::Opcode::Call) {
                    changed = true;
                    continue;
                }
                new_insts.push_back(std::move(inst));
            }
            fn.blocks[b].instructions = std::move(new_insts);
        }
        return changed;
    }
};

}

bool runSCCP(IR::Function& fn) {
    if (fn.external || fn.blocks.empty()) return false;
    SCCPSolver solver(fn);
    solver.init();
    solver.solve();
    return solver.rewrite();
}

}