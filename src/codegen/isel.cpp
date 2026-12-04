#include "mir.hpp"
#include "passes.hpp"
#include <map>
#include <stdexcept>

using std::map;
using std::to_string;
using std::logic_error;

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

struct FunctionSelector{
    const IR::Module& module;
    const IR::Function& function;
    const CodegenOptions& options;
    MFunction& mfunction;
    optional<size_t> current_block = nullopt;
    map<uint32_t, uint32_t> alloca_frame = {}, vreg_map = {};
    vector<uint32_t> param_vregs = {};

    void emit(MInstruction inst) {
        if(current_block == nullopt) throw logic_error("no current block");
        mfunction.blocks[*current_block].instructions.push_back(std::move(inst));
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

    void lowerInstruction(const IR::Instruction& inst){
        switch(inst.opcode){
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
                if(inst.operands.size() > 8) throw logic_error("too many parameters");
                vector<MOperand> arg_regs;
                arg_regs.reserve(inst.operands.size());
                for(size_t i = 0; i < inst.operands.size(); i++){
                    auto arg = materializeOperand(inst.operands.at(i));
                    arg_regs.push_back(arg);
                }
                for(size_t i = 0; i < arg_regs.size(); i++)
                    emit({.opcode = MOpcode::Mv, .operands = {MOperand::makePhysReg(argReg(i)), arg_regs.at(i)}});
                emit({.opcode = MOpcode::Call, .operands = {MOperand::makeSymbol(inst.callee)}, .call_arg_regs = static_cast<uint8_t>(arg_regs.size())});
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

    void lowerTerminator(const IR::Instruction& inst){
        switch(inst.opcode){
            case IR::Opcode::Br:{
                emit({.opcode = MOpcode::J, .operands = {MOperand::makeBlockLabel(mfunction.blocks.at(inst.targets.at(0)).label)}});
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
            default: throw logic_error("unsupported terminator opcode");
        }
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
        if(param_cnt > 8) throw logic_error("too many parameters");
        current_block = 0;
        param_vregs.reserve(param_cnt);
        for(size_t i = 0; i < param_cnt; i++){
            int vreg = mfunction.newVReg();
            param_vregs.push_back(vreg);
            mfunction.blocks[0].instructions.push_back({.opcode = MOpcode::Mv, .operands = {MOperand::makeVReg(vreg), MOperand::makePhysReg(argReg(i))}});
        }

        for(size_t i = 0; i < function.blocks.size(); i++){
            current_block = i;
            const auto& block = function.blocks.at(i);
            for(const auto& inst: block.instructions) lowerInstruction(inst);
            if(block.terminator != nullopt) lowerTerminator(*block.terminator);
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