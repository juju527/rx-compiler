#include "ir.hpp"
#include "mir.hpp"
#include "passes.hpp"
#include <bit>
#include <map>
#include <cstdint>
#include <utility>
#include <stdexcept>
#include <algorithm>

using std::map;
using std::to_string;
using std::logic_error;
using std::max;
using std::min;
using std::pair;

namespace rx::Codegen {

namespace {

PhysReg argReg(size_t index){
    if (index >= 8) throw logic_error("too many parameters");
    return static_cast<PhysReg>(static_cast<uint8_t>(PhysReg::a0) + index);
}

uint8_t memBytes(IR::TypeId type){
    switch(type){
        case IR::I1: case IR::I8: return 1;
        case IR::I32: case IR::Ptr: return 4;
        default: throw logic_error("unsupported type for memory access");
    }
}

bool fitsImm12(int64_t val) { return val >= -2048 && val < 2048;}

struct FunctionSelector{
    const IR::Module& module;
    const IR::Function& function;
    const CodegenOptions& options;
    MFunction& mfunction;
    optional<size_t> current_block = nullopt;
    map<uint32_t, uint32_t> alloca_frame = {}, vreg_map = {};
    vector<uint32_t> param_vregs = {};
    optional<uint32_t> outgoing_frame = nullopt;

    struct PhiCopy {
        uint32_t dst_vreg;
        IR::Operand src;
    };
    map<pair<IR::BlockId, IR::BlockId>, vector<PhiCopy>> edge_copies = {};
    uint32_t edge_block_counter = 0;

    void emit(MInstruction inst) {
        if(current_block == nullopt) throw logic_error("no current block");
        mfunction.blocks[*current_block].instructions.push_back(std::move(inst));
        return ;
    }
    void emitTo(size_t block, MInstruction inst) {
        if(block >= mfunction.blocks.size()) throw logic_error("invalid block");
        mfunction.blocks[block].instructions.push_back(std::move(inst));
        return ;
    }
    
    uint32_t getVReg(uint32_t ir_reg) {
        if(alloca_frame.contains(ir_reg)) throw logic_error("cannot get vreg for alloca");
        auto it = vreg_map.find(ir_reg);
        if(it != vreg_map.end()) return it->second;
        auto vreg = mfunction.newVReg();
        vreg_map[ir_reg] = vreg;
        return vreg;
    }
    
    optional<uint32_t> lookupAlloca(const IR::Operand& op) const {
        if(op.kind != IR::OperandKind::Register) return nullopt;
        auto it = alloca_frame.find(op.number);
        if(it == alloca_frame.end()) return nullopt;
        return it->second;
    }

    MOperand materializeOperand(const IR::Operand& op){
        switch(op.kind){
            case IR::OperandKind::Constant:{
                if(op.number == 0) return MOperand::makePhysReg(PhysReg::zero);
                auto vreg = mfunction.newVReg();
                emit({.opcode = MOpcode::Li, .operands = {MOperand::makeVReg(vreg), MOperand::makeImm(op.number)}});
                return MOperand::makeVReg(vreg);
            }
            case IR::OperandKind::Register:{
                auto fi = lookupAlloca(op);
                if(fi == nullopt) return MOperand::makeVReg(getVReg(op.number));
                auto vreg = mfunction.newVReg();
                emit({.opcode = MOpcode::AddrOfFrame, .operands = {MOperand::makeVReg(vreg), MOperand::makeFrameIndex(*fi, 0)}});
                return MOperand::makeVReg(vreg);
            }
            case IR::OperandKind::Parameter:
                return MOperand::makeVReg(param_vregs.at(op.number));
            case IR::OperandKind::Global:{
                auto vreg = mfunction.newVReg();
                emit({.opcode = MOpcode::La, .operands = {MOperand::makeVReg(vreg), MOperand::makeSymbol(op.symbol)}});
                return MOperand::makeVReg(vreg);
            }
            default: throw logic_error("unsupported operand kind");
        }
    }

    bool tryLowerConstMul(MOperand dst, MOperand lhs, uint32_t c) {
        if(c == 0) {
            emit({.opcode = MOpcode::Mv, .operands = {dst, MOperand::makePhysReg(PhysReg::zero)}});
            return true;
        }
        if(c == 1) {
            emit({.opcode = MOpcode::Mv, .operands = {dst, lhs}});
            return true;
        }
        if(c == 0xFFFFFFFFu) {
            emit({.opcode = MOpcode::Sub, .operands = {dst, MOperand::makePhysReg(PhysReg::zero), lhs}});
            return true;
        }
        if(std::has_single_bit(c)) {
            uint32_t shift = std::countr_zero(c);
            emit({.opcode = MOpcode::Slli, .operands = {dst, lhs, MOperand::makeImm(shift)}});
            return true;
        }
        
        uint32_t neg = 0u - c;
        if(std::has_single_bit(neg)) {
            auto t1 = MOperand::makeVReg(mfunction.newVReg());
            emit({.opcode = MOpcode::Slli, .operands = {t1, lhs, MOperand::makeImm(std::countr_zero(neg))}});
            emit({.opcode = MOpcode::Sub, .operands = {dst, MOperand::makePhysReg(PhysReg::zero), t1}});
            return true;
        }
        if(neg != 0xFFFFFFFFu && std::has_single_bit(neg + 1)) {
            auto k = std::countr_zero(neg + 1);
            auto t1 = MOperand::makeVReg(mfunction.newVReg());
            emit({.opcode = MOpcode::Slli, .operands = {t1, lhs, MOperand::makeImm(k)}});
            emit({.opcode = MOpcode::Sub, .operands = {dst, lhs, t1}});
            return true;
        }

        auto m = std::countr_zero(c);
        auto odd = c >> m;
        if(std::has_single_bit(odd - 1)) {
            auto k = std::countr_zero(odd - 1);
            auto t1 = MOperand::makeVReg(mfunction.newVReg());
            emit({.opcode = MOpcode::Slli, .operands = {t1, lhs, MOperand::makeImm(k)}});
            if(m == 0) emit({.opcode = MOpcode::Add, .operands = {dst, t1, lhs}});
            else {
                auto t2 = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Add, .operands ={t2, t1, lhs}});
                emit({.opcode = MOpcode::Slli, .operands = {dst, t2, MOperand::makeImm(m)}});
            }
            return true;
        }
        if(odd != 0xFFFFFFFFu && std::has_single_bit(odd + 1)) {
            auto k = std::countr_zero(odd + 1);
            auto t1 = MOperand::makeVReg(mfunction.newVReg());
            emit({.opcode = MOpcode::Slli, .operands = {t1, lhs, MOperand::makeImm(k)}});
            if(m == 0) emit({.opcode = MOpcode::Sub, .operands = {dst, t1, lhs}});
            else {
                auto t2 = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Sub, .operands ={t2, t1, lhs}});
                emit({.opcode = MOpcode::Slli, .operands = {dst, t2, MOperand::makeImm(m)}});
            }
            return true;
        }
        
        if(std::has_single_bit(neg - 1)) {
            auto k = std::countr_zero(neg - 1);
            auto t1 = MOperand::makeVReg(mfunction.newVReg());
            auto t2 = MOperand::makeVReg(mfunction.newVReg());
            emit({.opcode = MOpcode::Slli, .operands = {t1, lhs, MOperand::makeImm(k)}});
            emit({.opcode = MOpcode::Add, .operands ={t2, t1, lhs}});
            emit({.opcode = MOpcode::Sub, .operands = {dst, MOperand::makePhysReg(PhysReg::zero), t2}});
            return true;
        }
        

        if(m == 0 && std::popcount(c) == 3) {
            auto rest = c ^ 1u;
            auto b1 = std::countr_zero(rest);
            rest &= rest - 1;
            auto b2 = std::countr_zero(rest);
            auto t1 = MOperand::makeVReg(mfunction.newVReg());
            auto t2 = MOperand::makeVReg(mfunction.newVReg());
            auto t3 = MOperand::makeVReg(mfunction.newVReg());
            emit({.opcode = MOpcode::Slli, .operands = {t1, lhs, MOperand::makeImm(b1)}});
            emit({.opcode = MOpcode::Add, .operands ={t2, t1, lhs}});
            emit({.opcode = MOpcode::Slli, .operands = {t3, lhs, MOperand::makeImm(b2)}});
            emit({.opcode = MOpcode::Add, .operands ={dst, t2, t3}});
            return true;
        }

        return false;
    }

    void lowerBinary(const IR::Instruction& inst) {
        if(!inst.result) throw logic_error("binary instruction has no result");
        auto dst = MOperand::makeVReg(getVReg(inst.result -> number));
        const auto& lhs_op = inst.operands.at(0);
        const auto& rhs_op = inst.operands.at(1);
        auto lhs = materializeOperand(lhs_op);

        switch(inst.opcode) {
            case IR::Opcode::Add: case IR::Opcode::And: case IR::Opcode::Or: case IR::Opcode::Xor:{
                bool tag = rhs_op.kind == IR::OperandKind::Constant && fitsImm12(int32_t(rhs_op.number));
                MOpcode opcode;
                switch(inst.opcode){
                    case IR::Opcode::Add: opcode = tag ? MOpcode::Addi : MOpcode::Add; break;
                    case IR::Opcode::And: opcode = tag ? MOpcode::Andi : MOpcode::And; break;
                    case IR::Opcode::Or: opcode = tag ? MOpcode::Ori : MOpcode::Or; break;
                    case IR::Opcode::Xor: opcode = tag ? MOpcode::Xori : MOpcode::Xor; break;
                    default: throw logic_error("unreachable");
                }
                if(tag) emit({.opcode = opcode, .operands = {dst, lhs, MOperand::makeImm(rhs_op.number)}});
                else {
                    auto rhs = materializeOperand(rhs_op);
                    emit({.opcode = opcode, .operands = {dst, lhs, rhs}});
                }
                break;
            }
            case IR::Opcode::Sub:{
                if(rhs_op.kind == IR::OperandKind::Constant && fitsImm12(-int64_t(int32_t(rhs_op.number)))){
                    emit({.opcode = MOpcode::Addi, .operands = {dst, lhs, MOperand::makeImm(-int32_t(rhs_op.number))}});
                    break;
                }
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Sub, .operands = {dst, lhs, rhs}});
                break;
            }
            case IR::Opcode::Mul: {
                if(inst.result->type == IR::I32 && rhs_op.kind == IR::OperandKind::Constant) {
                    if(tryLowerConstMul(dst, lhs, rhs_op.number)) break;
                }
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Mul, .operands = {dst, lhs, rhs}});
                break;
            }
            case IR::Opcode::SDiv: case IR::Opcode::UDiv: case IR::Opcode::SRem: case IR::Opcode::URem:{
                auto rhs = materializeOperand(rhs_op);
                MOpcode opcode;
                switch(inst.opcode){
                    case IR::Opcode::SDiv: opcode = MOpcode::Div; break;
                    case IR::Opcode::UDiv: opcode = MOpcode::Divu; break;
                    case IR::Opcode::SRem: opcode = MOpcode::Rem; break;
                    case IR::Opcode::URem: opcode = MOpcode::Remu; break;
                    default: throw logic_error("unreachable");
                }
                emit({.opcode = opcode, .operands = {dst, lhs, rhs}});
                break;
            }
            case IR::Opcode::Shl: case IR::Opcode::AShr: case IR::Opcode::LShr:{
                bool tag = rhs_op.kind == IR::OperandKind::Constant;
                MOpcode opcode;
                switch(inst.opcode){
                    case IR::Opcode::Shl: opcode = tag ? MOpcode::Slli : MOpcode::Sll; break;
                    case IR::Opcode::AShr: opcode = tag ? MOpcode::Srai : MOpcode::Sra; break;
                    case IR::Opcode::LShr: opcode = tag ? MOpcode::Srli : MOpcode::Srl; break;
                    default: throw logic_error("unreachable");
                }
                if(tag) emit({.opcode = opcode, .operands = {dst, lhs, MOperand::makeImm(rhs_op.number&31u)}});
                else {
                    auto rhs = materializeOperand(rhs_op);
                    emit({.opcode = opcode, .operands = {dst, lhs, rhs}});
                }
                break;
            }
            default: throw logic_error("unsupported binary opcode");
        }
        return ;
    }

    void lowerIcmp(const IR::Instruction& inst) {
        if(!inst.result) throw logic_error("icmp instruction has no result");
        auto dst = MOperand::makeVReg(getVReg(inst.result -> number));
        auto lhs = materializeOperand(inst.operands.at(0));
        auto rhs_op = inst.operands.at(1);
        bool rhs_is_zero = (rhs_op.kind == IR::OperandKind::Constant && rhs_op.number == 0);
        bool rhs_imm12 = (rhs_op.kind == IR::OperandKind::Constant && fitsImm12(int32_t(rhs_op.number)));
        switch(inst.predicate){
            case IR::Predicate::EQ:{
                if(rhs_is_zero) {
                    emit({.opcode = MOpcode::Seqz, .operands = {dst, lhs}});
                    break;
                }
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                if(rhs_imm12) {
                    emit({.opcode = MOpcode::Xori, .operands = {tmp, lhs, MOperand::makeImm(rhs_op.number)}});
                    emit({.opcode = MOpcode::Seqz, .operands = {dst, tmp}});
                    break;
                }
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Xor, .operands = {tmp, lhs, rhs}});
                emit({.opcode = MOpcode::Seqz, .operands = {dst, tmp}});
                break;
            }
            case IR::Predicate::NE: {
                if(rhs_is_zero) {
                    emit({.opcode = MOpcode::Snez, .operands = {dst, lhs}});
                    break;
                }
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                if(rhs_imm12) {
                    emit({.opcode = MOpcode::Xori, .operands = {tmp, lhs, MOperand::makeImm(rhs_op.number)}});
                    emit({.opcode = MOpcode::Snez, .operands = {dst, tmp}});
                    break;
                }
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Xor, .operands = {tmp, lhs, rhs}});
                emit({.opcode = MOpcode::Snez, .operands = {dst, tmp}});
                break;
            }
            case IR::Predicate::SLT: {
                if(rhs_imm12) {
                    emit({.opcode = MOpcode::Slti, .operands = {dst, lhs, MOperand::makeImm(rhs_op.number)}});
                    break;
                }
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Slt, .operands = {dst, lhs, rhs}}); break;
            }
            case IR::Predicate::SGT: {
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Slt, .operands = {dst, rhs, lhs}}); break;
            }
            case IR::Predicate::ULT: {
                if(rhs_imm12) {
                    emit({.opcode = MOpcode::Sltiu, .operands = {dst, lhs, MOperand::makeImm(rhs_op.number)}});
                    break;
                }
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Sltu, .operands = {dst, lhs, rhs}}); break;
            }
            case IR::Predicate::UGT: {
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Sltu, .operands = {dst, rhs, lhs}}); break;
            }
            case IR::Predicate::SLE:{
                auto rhs = materializeOperand(rhs_op);
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Slt, .operands = {tmp, rhs, lhs}});
                emit({.opcode = MOpcode::Xori, .operands = {dst, tmp, MOperand::makeImm(1)}});
                break;
            }
            case IR::Predicate::SGE:{
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                if(rhs_imm12) {
                    emit({.opcode = MOpcode::Slti, .operands = {tmp, lhs, MOperand::makeImm(rhs_op.number)}});
                    emit({.opcode = MOpcode::Xori, .operands = {dst, tmp, MOperand::makeImm(1)}});
                    break;
                }
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Slt, .operands = {tmp, lhs, rhs}});
                emit({.opcode = MOpcode::Xori, .operands = {dst, tmp, MOperand::makeImm(1)}});
                break;
            }
            case IR::Predicate::ULE:{
                auto rhs = materializeOperand(rhs_op);
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Sltu, .operands = {tmp, rhs, lhs}});
                emit({.opcode = MOpcode::Xori, .operands = {dst, tmp, MOperand::makeImm(1)}});
                break;
            }
            case IR::Predicate::UGE:{
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                if(rhs_imm12) {
                    emit({.opcode = MOpcode::Sltiu, .operands = {tmp, lhs, MOperand::makeImm(rhs_op.number)}});
                    emit({.opcode = MOpcode::Xori, .operands = {dst, tmp, MOperand::makeImm(1)}});
                    break;
                }
                auto rhs = materializeOperand(rhs_op);
                emit({.opcode = MOpcode::Sltu, .operands = {tmp, lhs, rhs}});
                emit({.opcode = MOpcode::Xori, .operands = {dst, tmp, MOperand::makeImm(1)}});
                break;
            }
            default: throw logic_error("unsupported icmp predicate");
        }
        return ;
    }
    
    void lowerConvert(const IR::Instruction& inst) {
        if(!inst.result) throw logic_error("convert instruction has no result");
        auto dst = MOperand::makeVReg(getVReg(inst.result -> number));
        auto src = materializeOperand(inst.operands.at(0));
        switch(inst.opcode){
            case IR::Opcode::ZExt: emit({.opcode = MOpcode::Mv, .operands = {dst, src}}); break;
            case IR::Opcode::Trunc: emit({.opcode = MOpcode::Andi, .operands = {dst, src, MOperand::makeImm(1)}}); break;
            default: throw logic_error("unsupported convert opcode");
        }
        return ;
    }

    void lowerGEP(const IR::Instruction& inst) {
        if(!inst.result) throw logic_error("gep instruction has no result");
        IR::TypeId cur_type_id = inst.memory_type;
        int64_t const_offset = 0;
        optional<MOperand> dyn_offset = nullopt;
        auto addScaledIndex = [&](const IR::Operand& idx_op, uint32_t stride) {
            if(stride == 0) return ;
            if(idx_op.kind == IR::OperandKind::Constant){
                const_offset += int64_t(idx_op.number) * int32_t(stride);
                return ;
            }
            auto idx = materializeOperand(idx_op);
            MOperand scaled;
            if(stride == 1) scaled = idx;
            else if(stride > 1 && (stride & (stride - 1)) == 0){
                auto shift = 0;
                while((stride >> shift) > 1) shift++;
                scaled = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Slli, .operands = {scaled, idx, MOperand::makeImm(shift)}});
            }
            else {
                scaled = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Li, .operands = {scaled, MOperand::makeImm(stride)}});
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Mul, .operands = {tmp, idx, scaled}});
                scaled = tmp;
            }
            if(dyn_offset == nullopt) dyn_offset = scaled;
            else {
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Add, .operands = {tmp, *dyn_offset, scaled}});
                dyn_offset = tmp;
            }
        };

        for(size_t i = 1; i < inst.operands.size(); i++){
            if(i == 1) {
                uint32_t stride = module.type(cur_type_id).size;
                addScaledIndex(inst.operands.at(1), stride);
                continue;
            }
            const auto& cur_type = module.type(cur_type_id);
            const auto& idx_op = inst.operands.at(i);
            if(cur_type.kind == IR::TypeKind::Struct){
                if(idx_op.kind != IR::OperandKind::Constant) throw logic_error("struct index must be constant");
                size_t idx = idx_op.number;
                const_offset += int64_t(cur_type.field_offsets.at(idx));
                cur_type_id = cur_type.fields.at(idx);
            }
            else if(cur_type.kind == IR::TypeKind::Array){
                uint32_t elem_size = module.type(cur_type.element).size;
                addScaledIndex(idx_op, elem_size);
                cur_type_id = cur_type.element;
            }
            else throw logic_error("gep: unexpected type kind");
        }

        auto dst = MOperand::makeVReg(getVReg(inst.result -> number));
        int32_t final_off = static_cast<int32_t>(const_offset);
        auto fi = lookupAlloca(inst.operands.at(0));
        if(fi != nullopt){
            if(dyn_offset == nullopt) emit({.opcode = MOpcode::AddrOfFrame, .operands = {dst, MOperand::makeFrameIndex(*fi, final_off)}});
            else {
                auto tmp = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::AddrOfFrame, .operands = {tmp, MOperand::makeFrameIndex(*fi, final_off)}});
                emit({.opcode = MOpcode::Add, .operands = {dst, tmp, *dyn_offset}});
            }
        }
        else {
            MOperand cur = materializeOperand(inst.operands.at(0));
            if(dyn_offset == nullopt && final_off == 0) {emit({.opcode = MOpcode::Mv, .operands = {dst, cur}}); return ;}
            if(dyn_offset) {
                MOperand target;
                if(final_off == 0) target = dst;
                else target = MOperand::makeVReg(mfunction.newVReg());
                emit({.opcode = MOpcode::Add, .operands = {target, cur, *dyn_offset}});
                cur = target;
            }
            if(final_off != 0) {
                if(fitsImm12(final_off)) emit({.opcode = MOpcode::Addi, .operands = {dst, cur, MOperand::makeImm(final_off)}});
                else {
                    auto tmp = MOperand::makeVReg(mfunction.newVReg());
                    emit({.opcode = MOpcode::Li, .operands = {tmp, MOperand::makeImm(final_off)}});
                    emit({.opcode = MOpcode::Add, .operands = {dst, cur, tmp}});
                }
            }
        }

        return ;
    }

    uint32_t getOutgoingFrame() {
        if(outgoing_frame != nullopt) return *outgoing_frame;
        auto fi = mfunction.addFrame({.kind = FrameObject::Kind::OutgoingArg, .size = 0, .alignment = 4});
        outgoing_frame = fi;
        return fi;
    }

    void lowerInstruction(const IR::Instruction& inst){
        switch(inst.opcode){
            case IR::Opcode::Phi: break;
            case IR::Opcode::Add: case IR::Opcode::Sub: case IR::Opcode::Mul: case IR::Opcode::SDiv: case IR::Opcode::UDiv: case IR::Opcode::SRem: case IR::Opcode::URem: 
            case IR::Opcode::And: case IR::Opcode::Or: case IR::Opcode::Xor: case IR::Opcode::Shl: case IR::Opcode::AShr: case IR::Opcode::LShr:
                lowerBinary(inst);
                break;
            case IR::Opcode::ICmp:
                lowerIcmp(inst);
                break;
            case IR::Opcode::ZExt: case IR::Opcode::Trunc:
                lowerConvert(inst);
                break;
            case IR::Opcode::GEP:
                lowerGEP(inst);
                break;
            case IR::Opcode::Load:{
                auto dst = MOperand::makeVReg(getVReg(inst.result -> number));
                auto bytes = memBytes(inst.memory_type);
                auto fi =lookupAlloca(inst.operands.at(0));
                if(fi != nullopt) emit({.opcode = MOpcode::LoadFrame, .operands = {dst, MOperand::makeFrameIndex(*fi, 0)}, .mem_bytes = bytes});
                else{
                    auto base = materializeOperand(inst.operands.at(0));
                    if(bytes == 1) emit({.opcode = MOpcode::Lbu, .operands = {dst, base, MOperand::makeImm(0)}});
                    else if(bytes == 4) emit({.opcode = MOpcode::Lw, .operands = {dst, base, MOperand::makeImm(0)}});
                    else throw logic_error("unsupported memory access size");
                }
                break;
            }
            case IR::Opcode::Store:{
                auto val = materializeOperand(inst.operands.at(0));
                auto bytes = memBytes(inst.memory_type);
                auto fi = lookupAlloca(inst.operands.at(1));
                if (fi != nullopt) emit({.opcode = MOpcode::StoreFrame, .operands = {val, MOperand::makeFrameIndex(*fi, 0)}, .mem_bytes = bytes});
                else{
                    auto base = materializeOperand(inst.operands.at(1));
                    if(bytes == 1) emit({.opcode = MOpcode::Sb, .operands = {val, base, MOperand::makeImm(0)}});
                    else if(bytes == 4) emit({.opcode = MOpcode::Sw, .operands = {val, base, MOperand::makeImm(0)}});
                    else throw logic_error("unsupported memory access size");
                }
                break;
            }
            case IR::Opcode::Call:{
                vector<MOperand> arg_regs;
                arg_regs.reserve(inst.operands.size());
                for(size_t i = 0; i < inst.operands.size(); i++){
                    auto arg = materializeOperand(inst.operands.at(i));
                    arg_regs.push_back(arg);
                }
                if(arg_regs.size() > 8){
                    auto stack_bytes = uint32_t((arg_regs.size() - 8) * 4);
                    mfunction.max_outgoing_stack_bytes = max(mfunction.max_outgoing_stack_bytes, stack_bytes);
                    auto fi = getOutgoingFrame();
                    for(size_t i = 8; i < arg_regs.size(); i++){
                        auto slot_off = int32_t((i - 8) * 4);
                        emit({.opcode = MOpcode::StoreFrame, .operands = {arg_regs.at(i), MOperand::makeFrameIndex(fi, slot_off)}, .mem_bytes = 4});
                    }
                }
                uint32_t reg_args = static_cast<uint32_t>(min(arg_regs.size(), size_t(8)));
                for(size_t i = 0; i < reg_args; i++)
                    emit({.opcode = MOpcode::Mv, .operands = {MOperand::makePhysReg(argReg(i)), arg_regs.at(i)}});
                emit({.opcode = MOpcode::Call, .operands = {MOperand::makeSymbol(inst.callee)}, .call_arg_regs = static_cast<uint8_t>(reg_args)});
                mfunction.has_call = true;
                if(inst.result != nullopt){
                    auto dst = MOperand::makeVReg(getVReg(inst.result -> number));
                    emit({.opcode = MOpcode::Mv, .operands = {dst, MOperand::makePhysReg(PhysReg::a0)}});
                }
                break;
            }

            default: throw logic_error("unsupported instruction opcode");
        }
    }

    string resolveCondTarget(IR::BlockId from, IR::BlockId to) {
        auto it = edge_copies.find({from, to});
        if(it == edge_copies.end() || it->second.empty()) return mfunction.blocks.at(to).label;
        string target_label = mfunction.blocks.at(to).label;
        string split_label = ".L." + function.symbol + ".e" + to_string(edge_block_counter++);
        mfunction.blocks.push_back({.label = split_label});
        size_t split_idx = mfunction.blocks.size() - 1;
        emitParallelCopies(split_idx, it->second);
        emitTo(split_idx, {.opcode = MOpcode::J, .operands = {MOperand::makeBlockLabel(target_label)}});
        return split_label;
    }

    void lowerTerminator(const IR::Instruction& inst, const IR::Instruction* fused_icmp = nullptr){
        switch(inst.opcode){
            case IR::Opcode::Br:{
                IR::BlockId to = inst.targets.at(0);
                auto it =edge_copies.find({*current_block, to});
                if(it != edge_copies.end() && !it->second.empty()) emitParallelCopies(*current_block, it->second);
                emit({.opcode = MOpcode::J, .operands = {MOperand::makeBlockLabel(mfunction.blocks.at(to).label)}});
                break;
            }
            case IR::Opcode::CondBr:{
                IR::BlockId yes = inst.targets.at(0), no = inst.targets.at(1);
                string yes_label = resolveCondTarget(*current_block, yes);
                string no_label = (no == yes) ? yes_label : resolveCondTarget(*current_block, no);
                if(fused_icmp != nullptr) {
                    auto lhs = materializeOperand(fused_icmp -> operands.at(0));
                    auto rhs = materializeOperand(fused_icmp -> operands.at(1));
                    auto yes_block = MOperand::makeBlockLabel(yes_label);
                    auto no_block = MOperand::makeBlockLabel(no_label);
                    switch(fused_icmp -> predicate){
                        case IR::Predicate::EQ: emit({.opcode = MOpcode::Beq, .operands = {lhs, rhs, yes_block}}); break;
                        case IR::Predicate::NE: emit({.opcode = MOpcode::Bne, .operands = {lhs, rhs, yes_block}}); break;
                        case IR::Predicate::SLT: emit({.opcode = MOpcode::Blt, .operands = {lhs, rhs, yes_block}}); break;
                        case IR::Predicate::SGT: emit({.opcode = MOpcode::Blt, .operands = {rhs, lhs, yes_block}}); break;
                        case IR::Predicate::ULT: emit({.opcode = MOpcode::Bltu, .operands = {lhs, rhs, yes_block}}); break;
                        case IR::Predicate::UGT: emit({.opcode = MOpcode::Bltu, .operands = {rhs, lhs, yes_block}}); break;
                        case IR::Predicate::SLE: emit({.opcode = MOpcode::Bge, .operands = {rhs, lhs, yes_block}}); break;
                        case IR::Predicate::SGE: emit({.opcode = MOpcode::Bge, .operands = {lhs, rhs, yes_block}}); break;
                        case IR::Predicate::ULE: emit({.opcode = MOpcode::Bgeu, .operands = {rhs, lhs, yes_block}}); break;
                        case IR::Predicate::UGE: emit({.opcode = MOpcode::Bgeu, .operands = {lhs, rhs, yes_block}}); break;
                        default: throw logic_error("unsupported icmp predicate");
                    }
                    emit({.opcode = MOpcode::J, .operands = {no_block}});
                    break;
                }
                auto cond = materializeOperand(inst.operands.at(0));
                auto yes_block = MOperand::makeBlockLabel(yes_label);
                auto no_block = MOperand::makeBlockLabel(no_label);
                emit({.opcode = MOpcode::Bne, .operands = {cond, MOperand::makePhysReg(PhysReg::zero), yes_block}});
                emit({.opcode = MOpcode::J, .operands = {no_block}});
                break;
            }
            case IR::Opcode::Ret:{
                if(inst.operands.empty()) emit({.opcode = MOpcode::Ret, .operands = {}});
                else{
                    auto val = materializeOperand(inst.operands.at(0));
                    emit({.opcode = MOpcode::Mv, .operands = {MOperand::makePhysReg(PhysReg::a0), val}});
                    emit({.opcode = MOpcode::Ret, .operands = {}});
                }
                break;
            }
            case IR::Opcode::Unreachable:{
                emit({.opcode = MOpcode::Nop});
                break;
            }
            default: throw logic_error("unsupported terminator opcode");
        }
    }

    void collectPhiCopies() {
        for(size_t i = 0; i < function.blocks.size(); i++){
            const auto& block = function.blocks.at(i);
            for(const auto& inst: block.instructions){
                if(inst.opcode != IR::Opcode::Phi) continue;
                uint32_t dst_vreg = getVReg(inst.result -> number);
                for(size_t j = 0; j < inst.operands.size(); j++)
                    edge_copies[{inst.targets.at(j), i}].push_back({.dst_vreg = dst_vreg, .src = inst.operands.at(j)});
            }
        }
        return ;
    }

    void emitParallelCopies(size_t block_idx, const vector<PhiCopy>& copies) {
        vector<pair<uint32_t, uint32_t>> reg_copies;
        vector<PhiCopy> non_reg_copies;
        for(const auto& copy: copies){
            if(copy.src.kind == IR::OperandKind::Parameter) {
                auto src_vreg = param_vregs.at(copy.src.number);
                if(copy.dst_vreg == src_vreg) continue;
                reg_copies.push_back({copy.dst_vreg, src_vreg});
            }
            else if(copy.src.kind == IR::OperandKind::Register && lookupAlloca(copy.src) == nullopt) {
                auto src_vreg = getVReg(copy.src.number);
                if(copy.dst_vreg == src_vreg) continue;
                reg_copies.push_back({copy.dst_vreg, src_vreg});
            }
            else non_reg_copies.push_back(copy);
        }

        map<uint32_t, uint32_t> src_cnt;
        for(const auto& [dst, src]: reg_copies) src_cnt[src]++;
        bool progress = true;
        while(progress){
            progress = false;
            for(size_t i = 0; i < reg_copies.size(); i++){
                auto [dst, src] = reg_copies.at(i);
                if(src_cnt[dst] == 0){
                    emitTo(block_idx, {.opcode = MOpcode::Mv, .operands = {MOperand::makeVReg(dst), MOperand::makeVReg(src)}});
                    src_cnt[src]--;
                    reg_copies.erase(reg_copies.begin() + i);
                    progress = true;
                    break;
                }
            }
            if(!progress && !reg_copies.empty()){
                auto [dst, src] = reg_copies.back();
                auto tmp = mfunction.newVReg();
                emitTo(block_idx, {.opcode = MOpcode::Mv, .operands = {MOperand::makeVReg(tmp), MOperand::makeVReg(dst)}});
                for(auto& [d, s]: reg_copies) if(s == dst) s = tmp;
                src_cnt[tmp] = src_cnt[dst]; src_cnt[dst] = 0;
                progress = true;
            }
        }

        for(const auto& copy: non_reg_copies){
            auto dst = MOperand::makeVReg(copy.dst_vreg);
            switch(copy.src.kind){
                case IR::OperandKind::Constant: {
                    if(copy.src.number == 0) emitTo(block_idx, {.opcode = MOpcode::Mv, .operands = {dst, MOperand::makePhysReg(PhysReg::zero)}});
                    else emitTo(block_idx, {.opcode = MOpcode::Li, .operands = {dst, MOperand::makeImm(copy.src.number)}});
                    break;
                }
                case IR::OperandKind::Global: {
                    emitTo(block_idx, {.opcode = MOpcode::La, .operands = {dst, MOperand::makeSymbol(copy.src.symbol)}});
                    break;
                }
                case IR::OperandKind::Register: {
                    auto fi = lookupAlloca(copy.src);
                    emitTo(block_idx, {.opcode = MOpcode::AddrOfFrame, .operands = {dst, MOperand::makeFrameIndex(*fi, 0)}});
                    break;
                }
                default: throw logic_error("unsupported operand kind in phi copy");
            }
        }
        return ;
    }

    void run() {
        mfunction.blocks.reserve(function.blocks.size());
        for(size_t i = 0; i < function.blocks.size(); i++)
            mfunction.blocks.push_back({.label = ".L." + function.symbol + ".b" + to_string(i)});
        
        for(const auto& alloca: function.allocas){
            const auto& type = module.type(alloca.memory_type);
            auto fi = mfunction.addFrame({.kind = FrameObject::Kind::LocalAlloca, .size = type.size, .alignment = type.align});
            alloca_frame[alloca.result -> number] = fi;
        }
        size_t param_cnt = function.signature.parameters.size();
        current_block = 0;
        param_vregs.reserve(param_cnt);
        for(size_t i = 0; i < param_cnt; i++){
            auto vreg = mfunction.newVReg();
            param_vregs.push_back(vreg);
            if(i < 8) mfunction.blocks[0].instructions.push_back({.opcode = MOpcode::Mv, .operands = {MOperand::makeVReg(vreg), MOperand::makePhysReg(argReg(i))}});
            else {
                FrameObject obj = {.kind = FrameObject::Kind::IncomingArg, .size = 4, .alignment = 4, .arg_index = uint32_t(i)};
                emit({.opcode = MOpcode::LoadFrame, .operands = {MOperand::makeVReg(vreg), MOperand::makeFrameIndex(mfunction.addFrame(obj), 0)}, .mem_bytes = 4});
            }
        }

        vector<uint32_t> use_count(function.next_value, 0);
        for(const auto& block: function.blocks){
            for(const auto& inst: block.instructions)
                for(const auto& op: inst.operands)
                    if(op.kind == IR::OperandKind::Register) use_count[op.number]++;
            if(block.terminator != nullopt){
                for(const auto& op: block.terminator->operands)
                    if(op.kind == IR::OperandKind::Register) use_count[op.number]++;
            }
        }

        collectPhiCopies();

        for(size_t i = 0; i < function.blocks.size(); i++){
            current_block = i;
            const auto& block = function.blocks.at(i);
            const IR::Instruction* fused_icmp = nullptr;
            size_t lim = block.instructions.size();
            if(options.fuse_icmp_branch && block.terminator != nullopt && block.terminator->opcode == IR::Opcode::CondBr && 
                block.instructions.size() && block.instructions.back().opcode == IR::Opcode::ICmp && 
                block.terminator->operands.at(0).kind == IR::OperandKind::Register && block.instructions.back().result &&
                block.terminator->operands.at(0).number == block.instructions.back().result->number && 
                use_count[block.terminator->operands.at(0).number] == 1){
                fused_icmp = &block.instructions.back();
                lim = block.instructions.size() - 1;
            }
            for(size_t j = 0; j < lim; j++) lowerInstruction(block.instructions.at(j));
            if(block.terminator != nullopt) lowerTerminator(*block.terminator, fused_icmp);
        }
        return ;
    }
};
}

MModule selectInstructions(const IR::Module& module, const CodegenOptions& options){
    MModule mmodule;
    for(const auto& global: module.globals){
        MGlobal mg;
        mg.symbol = global.symbol;
        mg.bytes = global.bytes;
        mg.align = module.type(global.type).align;
        mmodule.globals.push_back(std::move(mg));
    }
    for(const auto& data: module.functions){
        const auto& fn = data.second;
        if(fn.external) continue;
        MFunction mfn;
        mfn.symbol = fn.symbol;
        mfn.exported = fn.exported;
        mfn.has_return_value = (fn.signature.result != IR::Void);
        
        FunctionSelector selector{module, fn, options, mfn};
        selector.run();

        mmodule.functions.push_back(std::move(mfn));
    }

    return mmodule;
}

}