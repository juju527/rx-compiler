#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <ostream>
#include <optional>
#include <utility>
using std::string;
using std::vector;
using std::ostream;
using std::optional;
using std::nullopt;

namespace rx::Codegen {

enum class PhysReg : uint8_t {
    zero, ra, sp, gp, tp,
    t0, t1, t2, s0, s1,
    a0, a1, a2, a3, a4, a5, a6, a7,
    s2, s3, s4, s5, s6, s7, s8, s9, s10, s11,
    t3, t4, t5, t6
};

const char* regName(PhysReg reg);

uint32_t regBit(PhysReg reg);

bool isCalleeSaved(PhysReg reg);
bool isCallerSavedAllocatable(PhysReg reg);


//MOperand 在 Codegen 中从 IR 操作数开始逐步降级。
struct MOperand {
    enum class Kind { PhysReg, VReg, Imm, FrameIndex, Symbol, BlockLabel };
    Kind kind = Kind::Imm;
    PhysReg preg = PhysReg::zero;
    uint32_t vreg = 0;       // VReg 编号
    int32_t imm = 0;         // Imm 或 FrameIndex 内部偏移附加量
    uint32_t frame_index = 0;
    string symbol;      // Symbol 或 BlockLabel

    static MOperand makePhysReg(PhysReg r) {return {.kind = Kind::PhysReg, .preg = r};}
    static MOperand makeVReg(uint32_t v) {return {.kind = Kind::VReg, .vreg = v};}
    static MOperand makeImm(int32_t i) {return {.kind = Kind::Imm, .imm = i};}
    static MOperand makeFrameIndex(uint32_t fi, int32_t offset = 0) {return {.kind = Kind::FrameIndex, .imm = offset, .frame_index = fi};}
    static MOperand makeSymbol(string s) {return {.kind = Kind::Symbol, .symbol = std::move(s)};}
    static MOperand makeBlockLabel(string s) {return {.kind = Kind::BlockLabel, .symbol = std::move(s)};}
};

enum class MOpcode : uint8_t {
    Add, Sub, Sll, Slt, Sltu, Xor, Srl, Sra, Or, And, Mul, Mulh, Mulhu, Div, Divu, Rem, Remu,
    Addi, Slti, Sltiu, Xori, Ori, Andi, Slli, Srli, Srai,
    Mv, Seqz, Snez,
    Lui, Li, La, AddrOfFrame, LoadFrame,
    Lb, Lbu, Lh, Lhu, Lw,
    Sb, Sh, Sw,
    StoreFrame,
    Beq, Bne, Blt, Bge, Bltu, Bgeu,
    Call, J, Ret, Nop
};


struct OperandRoles {
    optional<size_t> def;
    vector<size_t> uses;
};
OperandRoles operandRoles(MOpcode op);

struct MInstruction {
    MOpcode opcode;
    vector<MOperand> operands;
    uint8_t mem_bytes = 4; // 供 LoadFrame, StoreFrame 区分 1/4 字节。
    uint8_t call_arg_regs = 0; // 供 Call 记录用了多少个 a0-a7 寄存器传参。
};

struct FrameObject {
    enum class Kind { LocalAlloca, SpillSlot, IncomingArg, OutgoingArg };
    Kind kind;
    uint32_t size = 4;
    uint32_t alignment = 4;
    int32_t offset = 0;      // frame.cpp 完成后填入相对当前 sp 的字节偏移
    uint32_t arg_index = 0;  // 仅 IncomingArg (>= 8) 有效
};

struct MBlock {
    string label;
    vector<MInstruction> instructions;
};

struct MFunction {
    string symbol;
    bool exported = false;
    bool has_return_value = false;
    bool has_call = false; // 标记是否有 Call，知道是否要提前保存、最后恢复 ra。
    uint32_t next_vreg = 0;
    uint32_t max_outgoing_stack_bytes = 0;
    uint32_t frame_size = 0;
    uint32_t used_callee_saved_mask = 0; // 位掩码：哪些 s0..s11 实际被分配
    vector<FrameObject> frames;
    vector<MBlock> blocks;

    uint32_t newVReg() {return next_vreg++;}
    uint32_t addFrame(FrameObject obj) {frames.push_back(obj); return frames.size() - 1;}
};

struct MGlobal {
    string symbol;
    vector<uint8_t> bytes;
    uint32_t align = 1;
};

struct MModule {
    vector<MGlobal> globals;
    vector<MFunction> functions;
};

}