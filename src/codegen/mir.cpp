#include "mir.hpp"
#include <optional> 
#include <stdexcept>

using std::nullopt;
using std::logic_error;

namespace rx::Codegen {

const char* regName(PhysReg reg) {
    static constexpr const char* names[32] = {
        "zero", "ra", "sp", "gp", "tp",
        "t0", "t1", "t2", "s0", "s1",
        "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
        "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11",
        "t3", "t4", "t5", "t6"
    };
    return names[static_cast<uint8_t>(reg)];
}

uint32_t regBit(PhysReg reg) {return 1u << static_cast<uint8_t>(reg); }

bool isCalleeSaved(PhysReg reg) {return (reg >= PhysReg::s0 && reg <= PhysReg::s1) || (reg >= PhysReg::s2 && reg <= PhysReg::s11) || reg == PhysReg::gp || reg == PhysReg::tp;}
bool isCallerSavedAllocatable(PhysReg reg) {return (reg >= PhysReg::t3 && reg <= PhysReg::t6) || (reg >= PhysReg::a0 && reg <= PhysReg::a7);}


OperandRoles operandRoles(MOpcode op) {
    switch (op) {
        case MOpcode::Add: case MOpcode::Sub: case MOpcode::Sll: case MOpcode::Slt: case MOpcode::Sltu:
        case MOpcode::Xor: case MOpcode::Srl: case MOpcode::Sra: case MOpcode::Or: case MOpcode::And:
        case MOpcode::Mul: case MOpcode::Mulh: case MOpcode::Mulhu: case MOpcode::Div: case MOpcode::Divu: case MOpcode::Rem: case MOpcode::Remu:
            return {.def = 0, .uses = {1, 2}};
        case MOpcode::Addi: case MOpcode::Slti: case MOpcode::Sltiu:
        case MOpcode::Xori: case MOpcode::Ori: case MOpcode::Andi:
        case MOpcode::Slli: case MOpcode::Srli: case MOpcode::Srai:
        case MOpcode::Mv: case MOpcode::Seqz: case MOpcode::Snez:
        case MOpcode::Lb: case MOpcode::Lbu: case MOpcode::Lh: case MOpcode::Lhu: case MOpcode::Lw:
            return {.def = 0, .uses = {1}};
        case MOpcode::Lui: case MOpcode::Li: case MOpcode::La: case MOpcode::AddrOfFrame: case MOpcode::LoadFrame:
            return {.def = 0, .uses = {}};
        case MOpcode::Sb: case MOpcode::Sh: case MOpcode::Sw:
        case MOpcode::Beq: case MOpcode::Bne: case MOpcode::Blt: case MOpcode::Bge: case MOpcode::Bltu: case MOpcode::Bgeu:
            return {.def = nullopt, .uses = {0, 1}};
        case MOpcode::StoreFrame:
            return {.def = nullopt, .uses = {0}};
        case MOpcode::Call: case MOpcode::J: case MOpcode::Ret: case MOpcode::Nop:
            return {.def = nullopt, .uses = {}};
        default:
            throw logic_error("operandRoles: invalid opcode");
    }
}


}