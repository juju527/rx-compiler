#include "codegen.hpp"
#include <algorithm>
#include <cstddef>
#include <iterator>
#include <stdexcept>

using std::logic_error;

namespace rx::Codegen {

namespace {

const char* opcodeName(MOpcode op) {
    static constexpr const char* kNames[] = {
        "add", "sub", "sll", "slt", "sltu", "xor", "srl", "sra", "or", "and",
        "mul", "div", "divu", "rem", "remu",
        "addi", "slti", "sltiu", "xori", "ori", "andi", "slli", "srli", "srai",
        "mv", "seqz", "snez",
        "lui", "li", "la", nullptr, nullptr,
        "lb", "lbu", "lh", "lhu", "lw",
        "sb", "sh", "sw",
        nullptr,
        "beq", "bne", "blt", "bge", "bltu", "bgeu",
        "call", "j", "ret", "nop"
    };
    static_assert(std::size(kNames) == static_cast<size_t>(MOpcode::Nop) + 1);

    const auto index = static_cast<size_t>(op);
    if (index >= std::size(kNames) || kNames[index] == nullptr) throw logic_error("opcodeName: unemittable or invalid opcode");
    return kNames[index];
}

void requireOperands(const MInstruction& inst, size_t expected) {
    if (inst.operands.size() != expected) throw logic_error("emitInstruction: unexpected operand count");
    return ;
}

const char* regText(const MOperand& op) {
    if (op.kind != MOperand::Kind::PhysReg) throw logic_error("emitInstruction: expected physical register operand");
    return regName(op.preg);
}

int32_t immValue(const MOperand& op) {
    if (op.kind != MOperand::Kind::Imm) throw logic_error("emitInstruction: expected immediate operand");
    return op.imm;
}

int32_t imm12Value(const MOperand& op) {
    const int32_t value = immValue(op);
    if (value < -2048 || value > 2047) throw logic_error("emitInstruction: 12-bit signed immediate out of range");
    return value;
}

int32_t shamtValue(const MOperand& op) {
    const int32_t value = immValue(op);
    if (value < 0 || value > 31) throw logic_error("emitInstruction: shift immediate out of range");
    return value;
}

const std::string& symbolText(const MOperand& op, MOperand::Kind expected) {
    if (op.kind != expected) throw logic_error("emitInstruction: unexpected symbol/label operand kind");
    return op.symbol;
}

uint32_t alignLog2(uint32_t align) {
    if (align == 0 || (align & (align - 1)) != 0) throw logic_error("emitGlobals: alignment must be a power of two");
    uint32_t shift = 0;
    while ((align >> shift) > 1) ++shift;
    return shift;
}

void emitInstruction(const MInstruction& inst, std::ostream& out) {
    const char* name = opcodeName(inst.opcode);
    switch (inst.opcode) {
        case MOpcode::Add: case MOpcode::Sub: case MOpcode::Sll: case MOpcode::Slt: case MOpcode::Sltu:
        case MOpcode::Xor: case MOpcode::Srl: case MOpcode::Sra: case MOpcode::Or: case MOpcode::And:
        case MOpcode::Mul: case MOpcode::Div: case MOpcode::Divu: case MOpcode::Rem: case MOpcode::Remu:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << ", " << regText(inst.operands[2]) << '\n';
            break;

        case MOpcode::Addi: case MOpcode::Slti: case MOpcode::Sltiu:
        case MOpcode::Xori: case MOpcode::Ori: case MOpcode::Andi:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << ", " << imm12Value(inst.operands[2]) << '\n';
            break;

        case MOpcode::Slli: case MOpcode::Srli: case MOpcode::Srai:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << ", " << shamtValue(inst.operands[2]) << '\n';
            break;

        case MOpcode::Mv: case MOpcode::Seqz: case MOpcode::Snez:
            requireOperands(inst, 2);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << '\n';
            break;

        case MOpcode::Lui: case MOpcode::Li:
            requireOperands(inst, 2);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << immValue(inst.operands[1]) << '\n';
            break;

        case MOpcode::La:
            requireOperands(inst, 2);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << symbolText(inst.operands[1], MOperand::Kind::Symbol) << '\n';
            break;

        case MOpcode::Lb: case MOpcode::Lbu: case MOpcode::Lh: case MOpcode::Lhu: case MOpcode::Lw:
        case MOpcode::Sb: case MOpcode::Sh: case MOpcode::Sw:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << imm12Value(inst.operands[2]) << '(' << regText(inst.operands[1]) << ")\n";
            break;

        case MOpcode::Beq: case MOpcode::Bne: case MOpcode::Blt: case MOpcode::Bge:
        case MOpcode::Bltu: case MOpcode::Bgeu:
            requireOperands(inst, 3);
            out << "  " << name << ' ' << regText(inst.operands[0]) << ", "
                << regText(inst.operands[1]) << ", "
                << symbolText(inst.operands[2], MOperand::Kind::BlockLabel) << '\n';
            break;

        case MOpcode::Call:
            requireOperands(inst, 1);
            out << "  " << name << ' ' << symbolText(inst.operands[0], MOperand::Kind::Symbol) << '\n';
            break;

        case MOpcode::J:
            requireOperands(inst, 1);
            out << "  " << name << ' ' << symbolText(inst.operands[0], MOperand::Kind::BlockLabel) << '\n';
            break;

        case MOpcode::Ret: case MOpcode::Nop:
            requireOperands(inst, 0);
            out << "  " << name << '\n';
            break;

        default: throw logic_error("emitInstruction: unsupported opcode");
    }
}

void emitGlobals(const vector<MGlobal>& globals, std::ostream& out) {
    if (globals.empty()) return;

    out << ".rodata\n.align 2\n";
    for (const auto& global : globals) {
        if (global.align > 1) out << ".align " << alignLog2(global.align) << '\n';
        out << global.symbol << ":\n";
        if (global.bytes.empty()) {
            out << "  .zero 1\n";
            continue;
        }
        for (size_t i = 0; i < global.bytes.size(); i += 16) {
            out << "  .byte ";
            const size_t end = std::min(i + 16, global.bytes.size());
            for (size_t j = i; j < end; ++j) {
                if (j > i) out << ", ";
                out << static_cast<unsigned>(global.bytes[j]);
            }
            out << '\n';
        }
    }
    out << '\n';
}

void emitFunction(const MFunction& fn, std::ostream& out) {
    if (fn.exported) out << ".globl " << fn.symbol << '\n';
    out << fn.symbol << ":\n";

    for (size_t i = 0; i < fn.blocks.size(); i++) {
        const auto& block = fn.blocks[i];
        if (i > 0) out << block.label << ":\n";
        for (size_t j = 0; j < block.instructions.size(); j++) {
            const auto& inst = block.instructions[j];
            if (j + 1 == block.instructions.size() && inst.opcode == MOpcode::J && i + 1 < fn.blocks.size()) {
                requireOperands(inst, 1);
                if (symbolText(inst.operands[0], MOperand::Kind::BlockLabel) == fn.blocks[i + 1].label) continue;
            }
            emitInstruction(inst, out);
        }
    }
    out << '\n';
}

}

void writeAsm(const MModule& module, std::ostream& out) {
    emitGlobals(module.globals, out);
    if (!module.functions.empty()) {
        out << ".text\n.align 2\n\n";
        for (const auto& fn : module.functions) emitFunction(fn, out);
    }
    return ;
}

}
