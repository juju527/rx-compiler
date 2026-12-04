#include "passes.hpp"
#include <algorithm>
#include <stdexcept>

using std::logic_error;

namespace rx::Codegen {

namespace {

uint32_t alignUp(uint32_t value, uint32_t align) {
    if(align == 0) return value;
    return (value + align - 1) / align * align;
}

bool fitsImm12(int32_t value) {return value >= -2048 && value <= 2047;}

struct SavedSlot {PhysReg reg; int32_t offset;};

vector<SavedSlot> layoutFrame(MFunction& fn, const CodegenOptions& options) {
    uint32_t cursor = 0;
    vector<SavedSlot> result;
    vector<PhysReg> saved_regs;
    if(fn.has_call || !options.omit_leaf_ra) saved_regs.push_back(PhysReg::ra);
    for(uint8_t i = 0; i < 32; i++){
        PhysReg reg = static_cast<PhysReg>(i);
        if(isCalleeSaved(reg) && (fn.used_callee_saved_mask & (1u << i))) saved_regs.push_back(reg);
    }

    cursor = alignUp(fn.max_outgoing_stack_bytes, 4);
    for(auto& frame : fn.frames) if(frame.kind == FrameObject::Kind::OutgoingArg) frame.offset = 0;
    for(auto reg : saved_regs) {
        cursor = alignUp(cursor, 4);
        SavedSlot slot{.reg = reg, .offset = static_cast<int32_t>(cursor)};
        result.push_back(slot);
        cursor += 4;
    }
    for(auto& frame : fn.frames) {
        if(frame.kind != FrameObject::Kind::SpillSlot) continue;
        cursor = alignUp(cursor, frame.alignment);
        frame.offset = int32_t(cursor);
        cursor += frame.size;
    }

    for(auto& frame : fn.frames) {
        if(frame.kind != FrameObject::Kind::LocalAlloca) continue;
        if(frame.size > 64) continue;
        cursor = alignUp(cursor, frame.alignment);
        frame.offset = int32_t(cursor);
        cursor += frame.size;
    }
    for(auto& frame : fn.frames) {
        if(frame.kind != FrameObject::Kind::LocalAlloca) continue;
        if(frame.size <= 64) continue;
        cursor = alignUp(cursor, frame.alignment);
        frame.offset = int32_t(cursor);
        cursor += frame.size;
    }

    fn.frame_size = alignUp(cursor, 16);
    for(auto& frame : fn.frames) if(frame.kind == FrameObject::Kind::IncomingArg) frame.offset = int32_t(fn.frame_size + (frame.arg_index-8) * 4);

    return result;
}

void emitLoadFromSp(vector<MInstruction>& out, PhysReg dst, int32_t offset, uint8_t mem_bytes) {
    MOpcode opcode = (mem_bytes == 1) ? MOpcode::Lbu : MOpcode::Lw;
    if(mem_bytes != 1 && mem_bytes != 4) throw logic_error("Invalid memory size");
    if(fitsImm12(offset)) out.push_back({opcode, {MOperand::makePhysReg(dst), MOperand::makePhysReg(PhysReg::sp), MOperand::makeImm(offset)}});
    else {
        out.push_back({MOpcode::Li, {MOperand::makePhysReg(PhysReg::t2), MOperand::makeImm(offset)}});
        out.push_back({MOpcode::Add, {MOperand::makePhysReg(PhysReg::t2), MOperand::makePhysReg(PhysReg::sp), MOperand::makePhysReg(PhysReg::t2)}});
        out.push_back({opcode, {MOperand::makePhysReg(dst), MOperand::makePhysReg(PhysReg::t2), MOperand::makeImm(0)}});
    }
    return ;
}

void emitStoreToSp(vector<MInstruction>& out, PhysReg src, int32_t offset, uint8_t mem_bytes) {
    MOpcode opcode = (mem_bytes == 1) ? MOpcode::Sb : MOpcode::Sw;
    if(mem_bytes != 1 && mem_bytes != 4) throw logic_error("Invalid memory size");
    if(fitsImm12(offset)) out.push_back({opcode, {MOperand::makePhysReg(src), MOperand::makePhysReg(PhysReg::sp), MOperand::makeImm(offset)}});
    else {
        out.push_back({MOpcode::Li, {MOperand::makePhysReg(PhysReg::t2), MOperand::makeImm(offset)}});
        out.push_back({MOpcode::Add, {MOperand::makePhysReg(PhysReg::t2), MOperand::makePhysReg(PhysReg::sp), MOperand::makePhysReg(PhysReg::t2)}});
        out.push_back({opcode, {MOperand::makePhysReg(src), MOperand::makePhysReg(PhysReg::t2), MOperand::makeImm(0)}});
    }
    return ;
}

void emitAddrFromSp(vector<MInstruction>& out, PhysReg dst, int32_t offset) {
    if(offset == 0) out.push_back({MOpcode::Mv, {MOperand::makePhysReg(dst), MOperand::makePhysReg(PhysReg::sp)}});
    else if(fitsImm12(offset)) out.push_back({MOpcode::Addi, {MOperand::makePhysReg(dst), MOperand::makePhysReg(PhysReg::sp), MOperand::makeImm(offset)}});
    else {
        out.push_back({MOpcode::Li, {MOperand::makePhysReg(dst), MOperand::makeImm(offset)}});
        out.push_back({MOpcode::Add, {MOperand::makePhysReg(dst), MOperand::makePhysReg(PhysReg::sp), MOperand::makePhysReg(dst)}});
    }
    return ;
}

void emitAdjustSp(vector<MInstruction>& out, int32_t delta) {
    if(delta == 0) return ;
    if(fitsImm12(delta)) out.push_back({MOpcode::Addi, {MOperand::makePhysReg(PhysReg::sp), MOperand::makePhysReg(PhysReg::sp), MOperand::makeImm(delta)}});
    else {
        out.push_back({MOpcode::Li, {MOperand::makePhysReg(PhysReg::t0), MOperand::makeImm(delta)}});
        out.push_back({MOpcode::Add, {MOperand::makePhysReg(PhysReg::sp), MOperand::makePhysReg(PhysReg::sp), MOperand::makePhysReg(PhysReg::t0)}});
    }
}

void emitPrologue(vector<MInstruction>& out, uint32_t frame_size, const vector<SavedSlot>& saved_slots) {
    emitAdjustSp(out, -int32_t(frame_size));
    for(auto slot : saved_slots) emitStoreToSp(out, slot.reg, slot.offset, 4);
    return ;
}

void emitEpilogue(vector<MInstruction>& out, uint32_t frame_size, const vector<SavedSlot>& saved_slots) {
    for(auto slot : saved_slots) emitLoadFromSp(out, slot.reg, slot.offset, 4);
    emitAdjustSp(out, int32_t(frame_size));
    return ;
}

}

void finalizeFrames(MFunction& fn, const CodegenOptions& options){
    auto saved_slots = layoutFrame(fn, options);
    if(fn.blocks.empty()) return ;
    for(size_t i = 0; i < fn.blocks.size(); i++) {
        auto& block = fn.blocks[i];
        vector<MInstruction> rewritten;
        if(i == 0) emitPrologue(rewritten, fn.frame_size, saved_slots);
        for(auto& inst : block.instructions) {
            switch(inst.opcode) {
                case MOpcode::LoadFrame: case MOpcode::StoreFrame: case MOpcode::AddrOfFrame: {
                    auto dst = inst.operands[0].preg;
                    auto fi_op = inst.operands[1];
                    auto offset = fn.frames.at(fi_op.frame_index).offset + fi_op.imm;
                    if(inst.opcode == MOpcode::LoadFrame)emitLoadFromSp(rewritten, dst, offset, inst.mem_bytes);
                    else if(inst.opcode == MOpcode::StoreFrame) emitStoreToSp(rewritten, dst, offset, inst.mem_bytes);
                    else emitAddrFromSp(rewritten, dst, offset);
                    break;
                }
                case MOpcode::Ret: {
                    emitEpilogue(rewritten, fn.frame_size, saved_slots);
                    rewritten.push_back(std::move(inst));
                    break;
                }
                default: rewritten.push_back(std::move(inst));
            }
        }
        block.instructions = std::move(rewritten);
    }
    return ;
}

}