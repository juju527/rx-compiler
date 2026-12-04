#include "passes.hpp"
#include <stdexcept>

using std::logic_error;

namespace rx::Codegen {

namespace {

struct VRegLocation {
    enum class Kind { Unassigned, PhysReg, Spill };

    Kind kind = Kind::Unassigned;
    PhysReg preg = PhysReg::zero;
    uint32_t frame_index = 0;

    static VRegLocation makeReg(PhysReg r) {return {.kind = Kind::PhysReg, .preg = r};}
    static VRegLocation makeSpill(uint32_t fi) {return {.kind = Kind::Spill, .frame_index = fi};}
};

using AllocationPlan = vector<VRegLocation>;

void rewriteFunction(MFunction& fn, const AllocationPlan& plan){
    uint32_t callee_mask = 0;
    for(auto& block : fn.blocks) {
        vector<MInstruction> rewritten;
        rewritten.reserve(block.instructions.size() * 2);
        for(const auto& inst : block.instructions) {
            const auto roles = operandRoles(inst.opcode);
            auto newinst = inst;

            size_t used_scratch = 0;
            uint32_t scratch_vreg = 0;
            PhysReg scratch_preg = PhysReg::zero;
            for(size_t idx : roles.uses) {
                const MOperand& op = inst.operands.at(idx);
                if(op.kind != MOperand::Kind::VReg) continue;
                const auto& loc = plan.at(op.vreg);
                switch(loc.kind) {
                    case VRegLocation::Kind::Unassigned: throw logic_error("unassigned vreg");
                    case VRegLocation::Kind::PhysReg:{
                        if(isCalleeSaved(loc.preg)) callee_mask |= regBit(loc.preg);
                        newinst.operands[idx] = MOperand::makePhysReg(loc.preg);
                        break;
                    }
                    case VRegLocation::Kind::Spill: {
                        if(used_scratch > 1) throw logic_error("too many scratch registers needed");
                        if(used_scratch){
                            if(scratch_vreg == op.vreg) newinst.operands[idx] = MOperand::makePhysReg(scratch_preg);
                            else {
                                rewritten.push_back({.opcode = MOpcode::LoadFrame, .operands = {MOperand::makePhysReg(PhysReg::t1), MOperand::makeFrameIndex(loc.frame_index, 0)}, .mem_bytes = 4});
                                newinst.operands[idx] = MOperand::makePhysReg(PhysReg::t1);
                            }
                        }
                        else{
                            scratch_vreg = op.vreg;scratch_preg = PhysReg::t0;
                            rewritten.push_back({.opcode = MOpcode::LoadFrame, .operands = {MOperand::makePhysReg(scratch_preg), MOperand::makeFrameIndex(loc.frame_index, 0)}, .mem_bytes = 4});
                            newinst.operands[idx] = MOperand::makePhysReg(scratch_preg);
                        }
                        used_scratch++;
                        break;
                    }
                }
            }
            optional<uint32_t> spill_def_fi = nullopt;
            if(roles.def){
                const MOperand& op = inst.operands.at(*roles.def);
                if(op.kind == MOperand::Kind::VReg){
                    const auto& loc = plan.at(op.vreg);
                    if(loc.kind == VRegLocation::Kind::Unassigned) throw logic_error("unassigned vreg");
                    if(loc.kind == VRegLocation::Kind::PhysReg){
                        newinst.operands[*roles.def] = MOperand::makePhysReg(loc.preg);
                        if(isCalleeSaved(loc.preg)) callee_mask |= regBit(loc.preg);
                    }
                    else if(loc.kind == VRegLocation::Kind::Spill){
                        newinst.operands[*roles.def] = MOperand::makePhysReg(PhysReg::t0);
                        spill_def_fi = loc.frame_index;
                    }
                }
            }
            if(!(newinst.opcode == MOpcode::Mv && newinst.operands[0].preg == newinst.operands[1].preg)) rewritten.push_back(std::move(newinst));
            if(spill_def_fi != nullopt) rewritten.push_back({.opcode = MOpcode::StoreFrame, .operands = {MOperand::makePhysReg(PhysReg::t0), MOperand::makeFrameIndex(*spill_def_fi, 0)}, .mem_bytes = 4});
        }
        block.instructions = std::move(rewritten);
    }
    fn.used_callee_saved_mask = callee_mask;
    return ;
}

AllocationPlan buildSpillAllPlan(MFunction& fn) {
    AllocationPlan plan(fn.next_vreg);
    for(const auto& block : fn.blocks) {
        for(const auto& inst : block.instructions) {
            const auto roles = operandRoles(inst.opcode);
            for(size_t idx : roles.uses) {
                const MOperand& op = inst.operands.at(idx);
                if(op.kind != MOperand::Kind::VReg) continue;
                if(plan[op.vreg].kind != VRegLocation::Kind::Unassigned) continue;
                plan[op.vreg] = VRegLocation::makeSpill(fn.addFrame({.kind = FrameObject::Kind::SpillSlot, .size = 4, .alignment = 4}));
            }
            if(roles.def){
                const MOperand& op = inst.operands.at(*roles.def);
                if(op.kind != MOperand::Kind::VReg) continue;
                if(plan[op.vreg].kind != VRegLocation::Kind::Unassigned) continue;
                plan[op.vreg] = VRegLocation::makeSpill(fn.addFrame({.kind = FrameObject::Kind::SpillSlot, .size = 4, .alignment = 4}));
            }
        }
    }
    return plan;
}

}

void runSpillAllRegAlloc(MFunction& fn) {
    rewriteFunction(fn, buildSpillAllPlan(fn));
    return ;
}

}