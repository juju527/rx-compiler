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

struct DiamondPhi {
    IR::Operand result;
    IR::Operand true_val;
    IR::Operand false_val;
    optional<IR::Operand> true_add_delta;
    optional<IR::Operand> false_add_delta;
};
struct DiamondInfo {
    IR::BlockId head = 0, t_bb = 0, f_bb = 0, join = 0;
    IR::Operand cond;// head 的 CondBr 条件，类型 I1
    vector<DiamondPhi> phis;// 只做 1 个或者 2 个 Phi 的情况。
};

bool isSpeculatableSimpleOp(IR::Opcode op) {
    switch(op) {
        case IR::Opcode::Add: case IR::Opcode::Sub:
        case IR::Opcode::And: case IR::Opcode::Or: case IR::Opcode::Xor:
        case IR::Opcode::ICmp: case IR::Opcode::ZExt: case IR::Opcode::Trunc:
            return true;
        default: 
            return false;
    }
}
vector<const IR::Instruction*> buildDefMap(const IR::Function& fn) {
    vector<const IR::Instruction*> defs(fn.next_value, nullptr);
    for(const auto& block : fn.blocks)
        for(const auto& inst : block.instructions)
            if(inst.result && inst.result->kind == IR::OperandKind::Register && inst.result->number < defs.size())
                defs[inst.result->number] = &inst;
    return defs;
}
bool isZeroOrOne(const IR::Operand& op, const vector<const IR::Instruction*>& defs, int depth = 0) {
    if(depth > 4) return false;
    if(op.type == IR::I1) return true;
    if(op.type != IR::I8) return false;
    if(op.kind == IR::OperandKind::Constant) return (op.number & 0xFFu) <= 1u;
    if(op.kind != IR::OperandKind::Register) return false;
    if(op.number >= defs.size() || !defs[op.number]) return false;
    const auto* def = defs[op.number];
    switch(def->opcode) {
        case IR::Opcode::ZExt:{
            if(!def->operands.empty() && def->operands[0].type == IR::I1) return true;
            return false;
        }
        case IR::Opcode::And: {
            const auto& lhs = def->operands[0], &rhs = def->operands[1];
            if(lhs.kind == IR::OperandKind::Constant && (lhs.number & 0xFFu) <= 1u) return true;
            if(rhs.kind == IR::OperandKind::Constant && (rhs.number & 0xFFu) <= 1u) return true;
            if(isZeroOrOne(lhs, defs, depth + 1) && isZeroOrOne(rhs, defs, depth + 1)) return true;
            return false;
        }
        case IR::Opcode::Or: case IR::Opcode::Xor: {
            const auto& lhs = def->operands[0], &rhs = def->operands[1];
            if(isZeroOrOne(lhs, defs, depth + 1) && isZeroOrOne(rhs, defs, depth + 1)) return true;
            return false;
        }
        case IR::Opcode::Phi: {
            for(const auto& op : def->operands) if(!isZeroOrOne(op, defs, depth + 1)) return false;
            return true;
        }
        default: return false;
    }
}
optional<IR::Operand> tryMatchAdd(const IR::Operand& cand, const IR::Operand& base, const vector<const IR::Instruction*>& defs) {
    if (cand.kind != IR::OperandKind::Register || cand.number >= defs.size() || !defs[cand.number]) return nullopt;
    auto def = defs[cand.number];
    if (def->opcode != IR::Opcode::Add || def->operands.size() != 2) return nullopt;
    if(sameOperand(def->operands[0], base)) return def->operands[1];
    if(sameOperand(def->operands[1], base)) return def->operands[0];
    return nullopt;
}

// 一大段乱七八糟的判断希望精准的拿到我们心目中的小菱形。
optional<DiamondInfo> matchSmallDiamond(IR::BlockId head, const IR::Function& fn, const CFGInfo& cfg, const vector<const IR::Instruction*>& defs) {
    if(!cfg.reachable(head) || fn.blocks[head].terminator == nullopt) return nullopt;
    auto& term = *fn.blocks[head].terminator;
    if(term.opcode != IR::Opcode::CondBr || term.operands.size() != 1 || term.targets.size() != 2) return nullopt;
    auto& cond = term.operands[0];
    if(cond.type != IR::I1) return nullopt;
    IR::BlockId t_bb = term.targets[0], f_bb = term.targets[1];
    if(t_bb == f_bb || t_bb == head || f_bb == head || t_bb == 0 || f_bb == 0) return nullopt;
    if(cfg.preds[t_bb].size() != 1 || cfg.preds[f_bb].size() != 1) return nullopt;
    if(fn.blocks[t_bb].terminator == nullopt || fn.blocks[f_bb].terminator == nullopt) return nullopt;
    auto& t_term = *fn.blocks[t_bb].terminator;
    auto& f_term = *fn.blocks[f_bb].terminator;
    if(t_term.opcode != IR::Opcode::Br || f_term.opcode != IR::Opcode::Br) return nullopt;
    if(t_term.targets.size() != 1 || f_term.targets.size() != 1) return nullopt;
    IR::BlockId join = t_term.targets[0];
    if(join != f_term.targets[0] || join == head || join == t_bb || join == f_bb || join == 0) return nullopt;
    if(cfg.preds[join].size() != 2) return nullopt;
    auto& t_insts = fn.blocks[t_bb].instructions;
    auto& f_insts = fn.blocks[f_bb].instructions;
    if(t_insts.size() + f_insts.size() > 4) return nullopt;
    for(auto& inst : t_insts) if(!isSpeculatableSimpleOp(inst.opcode)) return nullopt;
    for(auto& inst : f_insts) if(!isSpeculatableSimpleOp(inst.opcode)) return nullopt;
    DiamondInfo info;
    info.head = head;info.t_bb = t_bb;info.f_bb = f_bb;info.join = join;info.cond = cond;
    for(auto& inst : fn.blocks[join].instructions) {
        if(inst.opcode != IR::Opcode::Phi) break;
        if(!inst.result || inst.operands.size() != 2 || inst.targets.size() != 2) return nullopt;
        DiamondPhi phi;phi.result = *inst.result;
        if(inst.targets[0] == t_bb && inst.targets[1] == f_bb) {
            phi.true_val = inst.operands[0];phi.false_val = inst.operands[1];
        }
        else if(inst.targets[0] == f_bb && inst.targets[1] == t_bb) {
            phi.true_val = inst.operands[1];phi.false_val = inst.operands[0];
        }
        else return nullopt;
        auto ty = inst.result->type;
        if(ty == IR::I32) {
            phi.true_add_delta = tryMatchAdd(phi.true_val, phi.false_val, defs);
            phi.false_add_delta = tryMatchAdd(phi.false_val, phi.true_val, defs);
            info.phis.push_back(phi);
        }
        else if(ty == IR::I1 || ty == IR::I8) {
            if(!isZeroOrOne(phi.true_val, defs) || !isZeroOrOne(phi.false_val, defs)) return nullopt;
            if(phi.true_val.kind != IR::OperandKind::Constant && phi.false_val.kind != IR::OperandKind::Constant) return nullopt;
            info.phis.push_back(phi);
        }
        else return nullopt;
    }
    if(info.phis.size() > 2 || info.phis.empty()) return nullopt;
    return info;
}

bool flattenSmallDiamonds(IR::Function& fn) {
    auto cfg = buildCFG(fn);
    auto defs = buildDefMap(fn);
    map<uint32_t, IR::Operand> replace_map = {};
    for(size_t head = 0; head < fn.blocks.size(); head++) {
        auto info_opt = matchSmallDiamond(head, fn, cfg, defs);
        if(!info_opt) continue;
        auto& info = *info_opt;
        for(auto& inst : fn.blocks[info.t_bb].instructions) fn.blocks[info.head].instructions.push_back(std::move(inst));
        for(auto& inst : fn.blocks[info.f_bb].instructions) fn.blocks[info.head].instructions.push_back(std::move(inst));
        fn.blocks[info.t_bb].instructions.clear();fn.blocks[info.f_bb].instructions.clear();
        
        auto& head_insts = fn.blocks[info.head].instructions;
        auto emit = [&](IR::Opcode op, IR::TypeId res_ty, vector<IR::Operand> ops) -> IR::Operand {
            IR::Operand res{res_ty, IR::OperandKind::Register, fn.next_value++};
            head_insts.push_back({.opcode = op, .result = res, .operands = std::move(ops)});
            return res;
        };
        optional<IR::Operand> cond_i32, mask_i32, inv_mask_i32, cond_i8;
        auto getCondI32 = [&]() -> IR::Operand {
            if (!cond_i32) cond_i32 = emit(IR::Opcode::ZExt, IR::I32, {info.cond});
            return *cond_i32;
        };
        auto getMaskI32 = [&]() -> IR::Operand {
            if (!mask_i32) mask_i32 = emit(IR::Opcode::Sub, IR::I32, {IR::constant(IR::I32, 0), getCondI32()});
            return *mask_i32;
        };
        auto getInvMaskI32 = [&]() -> IR::Operand {
            if (!inv_mask_i32) inv_mask_i32 = emit(IR::Opcode::Sub, IR::I32, {getCondI32(), IR::constant(IR::I32, 1)});
            return *inv_mask_i32;
        };
        auto getCondBool = [&](IR::TypeId ty) -> IR::Operand {
            if(ty == IR::I1) return info.cond;
            if(ty == IR::I8) {
                if(!cond_i8) cond_i8 = emit(IR::Opcode::ZExt, IR::I8, {info.cond});
                return *cond_i8;
            }
            throw std::logic_error("unsupported type for getCondBool");
        };

        for(auto& phi: info.phis) {
            IR::Operand selected;
            auto ty = phi.result.type;
            auto x = phi.true_val;auto y = phi.false_val;
            if(sameOperand(x, y)) {selected = x;}
            else if(ty == IR::I32) {
                if(phi.true_add_delta) {
                    auto masked = emit(IR::Opcode::And, IR::I32, {getMaskI32(), *phi.true_add_delta});
                    selected = emit(IR::Opcode::Add, IR::I32, {y, masked});
                }
                else if(phi.false_add_delta) {
                    auto masked = emit(IR::Opcode::And, IR::I32, {getInvMaskI32(), *phi.false_add_delta});
                    selected = emit(IR::Opcode::Add, IR::I32, {x, masked});
                }
                else {
                    auto diff = emit(IR::Opcode::Xor, IR::I32, {x, y});
                    auto masked = emit(IR::Opcode::And, IR::I32, {getMaskI32(), diff});
                    selected = emit(IR::Opcode::Xor, IR::I32, {masked, y});
                }
            }
            else if(ty == IR::I1 || ty == IR::I8) {
                auto asBoolConst = [&](IR::Operand& op) -> optional<bool> {
                    if(op.kind == IR::OperandKind::Constant) return (op.number & (ty == IR::I1 ? 1u : 0xFFu)) != 0u;
                    return nullopt;
                };
                auto c = getCondBool(ty);
                auto one = IR::constant(ty, 1);
                auto notC = [&](){return emit(IR::Opcode::Xor, ty, {c, one});};
                
                auto cx = asBoolConst(x), cy = asBoolConst(y);
                if (cx && cy) {
                    if (*cx == *cy) selected = x;
                    else selected = *cx ? c : notC();   // 1:0 -> c，0:1 -> c ^ 1
                }
                else if (cx) {
                    // cond ? 1 : y -> c | y；  cond ? 0 : y -> (c ^ 1) & y
                    selected = *cx ? emit(IR::Opcode::Or, ty, {c, y}) : emit(IR::Opcode::And, ty, {notC(), y});
                }
                else if (cy) {
                    // cond ? x : 1 -> (c ^ 1) | x；  cond ? x : 0 -> c & x
                    selected = *cy ? emit(IR::Opcode::Or, ty, {notC(), x}) : emit(IR::Opcode::And, ty, {c, x});
                }
                else throw std::logic_error("flattenSmallDiamonds: expected constant bool arm");
            }
            replace_map[phi.result.number] = selected;
        }

        auto& join_insts = fn.blocks[info.join].instructions;
        join_insts.erase(join_insts.begin(), join_insts.begin() + info.phis.size());
        for(auto& block: fn.blocks) {
            for(auto& inst: block.instructions) for(auto& op: inst.operands) rewriteOp(op, replace_map);
            if(block.terminator) for(auto& op: block.terminator->operands) rewriteOp(op, replace_map);
        }
        fn.blocks[info.head].terminator->opcode = IR::Opcode::Br;
        fn.blocks[info.head].terminator->operands = {};
        fn.blocks[info.head].terminator->targets = {info.join};
        fn.blocks[info.t_bb].terminator = IR::Instruction{.opcode = IR::Opcode::Unreachable};
        fn.blocks[info.f_bb].terminator = IR::Instruction{.opcode = IR::Opcode::Unreachable};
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
        if (!changed) changed = flattenSmallDiamonds(fn);// 5. 扁平化小菱形
        if (!changed) break;
        any_changed = true;
    }
    return any_changed;
}

}