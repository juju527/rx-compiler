#include "ir.hpp"
#include "opt_passes.hpp"
#include <vector>

using std::vector;

namespace rx::Opt {

namespace {

struct SROAPass {
    IR::Module& module;
    IR::Function& fn;
    uint32_t origin;
    vector<int32_t> reg2alloca;
    vector<IR::TypeId> origin_types;
    vector<uint8_t> candidate;
    vector<uint8_t> reg_used;
    vector<vector<IR::Operand>> field_slots;
    vector<IR::Operand> replace_map;
    SROAPass(IR::Module& module, IR::Function& fn) : 
        module(module), fn(fn), origin(fn.next_value), 
        reg2alloca(origin, -1), origin_types(fn.allocas.size()), 
        candidate(fn.allocas.size(), 0), reg_used(origin, 0), 
        field_slots(fn.allocas.size()), replace_map(origin) {}
    
    bool isScalar(IR::TypeId ty) {return ty == IR::I1 || ty == IR::I8 || ty == IR::I32 || ty == IR::Ptr;}
    bool isFlatScalarStruct(IR::TypeId ty) {
        auto& t = module.types[ty];
        if(t.kind != IR::TypeKind::Struct) return false;
        if(t.fields.size() > 16 || !t.fields.size()) return false;
        for(auto f : t.fields) if(!isScalar(f)) return false;
        return true;
    }

    bool collectCandidates() {
        for(size_t i = 0; i < fn.allocas.size(); i++) {
            auto& a = fn.allocas[i];
            reg2alloca[fn.allocas[i].result->number] = i;
            origin_types[i] = a.memory_type;
            candidate[i] = isFlatScalarStruct(a.memory_type);
        }
        for(auto& b : fn.blocks){
            for(auto& inst : b.instructions)
                for(auto& op : inst.operands)
                    if(op.kind == IR::OperandKind::Register) reg_used[op.number] = 1;
            if(b.terminator) for(auto& op : b.terminator->operands) if(op.kind == IR::OperandKind::Register) reg_used[op.number] = 1;
        }

        auto lookupAlloca =[&](IR::Operand& op) {
            if(op.kind == IR::OperandKind::Register && op.number < origin) return reg2alloca[op.number];
            return -1;
        };
        auto veto = [&](IR::Operand& op) {
            int32_t ai = lookupAlloca(op);
            if(ai != -1) candidate[ai] = 0;
        };

        for(auto& b : fn.blocks){
            for(auto& inst : b.instructions) {
                if(inst.opcode == IR::Opcode::GEP) {
                    int32_t ai = lookupAlloca(inst.operands[0]);
                    if(ai != -1 && candidate[ai]) {
                        if(inst.memory_type != origin_types[ai]){candidate[ai] = 0; continue;}
                        if(inst.operands.size() != 3){candidate[ai] = 0; continue;}
                        if(inst.operands[1].kind != IR::OperandKind::Constant || inst.operands[1].number != 0){candidate[ai] = 0; continue;}
                        if(inst.operands[2].kind != IR::OperandKind::Constant){candidate[ai] = 0; continue;}
                    }
                    else for(size_t j = 1; j < inst.operands.size(); j++) veto(inst.operands[j]);
                }
                else if(inst.opcode == IR::Opcode::Call) {
                    if((inst.callee == "memcpy" || inst.callee == "memmove") && inst.operands.size() == 3) {
                        veto(inst.operands[2]);
                        int32_t dst = lookupAlloca(inst.operands[0]), src = lookupAlloca(inst.operands[1]);
                        if(dst == -1 && src == -1) continue;
                        if(dst != -1 && src != -1 && origin_types[dst] != origin_types[src]) {candidate[dst] = 0; candidate[src] = 0; continue;}
                        uint8_t res_used = (inst.result && reg_used[inst.result->number]);
                        uint8_t const_size = (inst.operands[2].kind == IR::OperandKind::Constant);
                        uint32_t size = const_size ? inst.operands[2].number : 0;
                        if(dst != -1 && (res_used || !const_size || size != module.types[origin_types[dst]].size)) candidate[dst] = 0;
                        if(src != -1 && (res_used || !const_size || size != module.types[origin_types[src]].size)) candidate[src] = 0;
                    }
                    else for(auto& op : inst.operands) veto(op);
                }
                else for(auto& op : inst.operands) veto(op);
            }
            if(b.terminator) for(auto& op : b.terminator->operands) veto(op);
        }
        bool has_candidate = false;
        for(auto c : candidate) if(c) {has_candidate = true; break;}
        return has_candidate;
    }

    void splitAllocas() {
        vector<IR::Instruction> new_allocas;
        for(size_t i = 0; i < fn.allocas.size(); i++) {
            if(!candidate[i]){new_allocas.push_back(std::move(fn.allocas[i])); continue;}
            for(size_t j = 0; j < module.types[origin_types[i]].fields.size(); j++) {
                IR::Instruction new_alloca;
                new_alloca.opcode = IR::Opcode::Alloca;
                new_alloca.memory_type = module.types[origin_types[i]].fields[j];
                new_alloca.result = IR::Operand{IR::Ptr, IR::OperandKind::Register, fn.next_value++};
                field_slots[i].push_back(*new_alloca.result);
                new_allocas.push_back(std::move(new_alloca));
            }
        }
        fn.allocas = std::move(new_allocas);
        return ;
    }

    int32_t lookupPromoted(IR::Operand& op) {
        if(op.kind == IR::OperandKind::Register && op.number < origin && reg2alloca[op.number] != -1 && candidate[reg2alloca[op.number]]) return reg2alloca[op.number];
        return -1;
    }

    void rewriteBlocks() {
        for(auto& b : fn.blocks) {
            vector<IR::Instruction> new_insts;
            auto getFieldPtr = [&](const IR::Operand& base, int32_t ai, size_t k, IR::TypeId ty) {
                if(ai != -1) return field_slots[ai][k];
                IR::Instruction gep;
                gep.opcode = IR::Opcode::GEP;
                gep.operands.push_back(base);
                gep.operands.push_back(IR::constant(IR::I32, 0));
                gep.operands.push_back(IR::constant(IR::I32, k));
                gep.memory_type = ty;
                gep.result = IR::Operand{IR::Ptr, IR::OperandKind::Register, fn.next_value++};
                auto res = *gep.result;
                new_insts.push_back(std::move(gep));
                return res;
            };
            for(auto& inst : b.instructions) {
                if(inst.opcode == IR::Opcode::GEP) {
                    int32_t ai = lookupPromoted(inst.operands[0]);
                    if(ai != -1) replace_map[inst.result->number] = field_slots[ai][inst.operands[2].number];
                    else new_insts.push_back(std::move(inst));
                }
                else if(inst.opcode == IR::Opcode::Call) {
                    if((inst.callee == "memcpy" || inst.callee == "memmove") && inst.operands.size() == 3) {
                        int32_t dst = lookupPromoted(inst.operands[0]), src = lookupPromoted(inst.operands[1]);
                        if(dst == -1 && src == -1) {new_insts.push_back(std::move(inst)); continue;}
                        if(dst == src) continue;
                        IR::TypeId ty = (dst != -1) ? origin_types[dst] : origin_types[src];
                        auto fields = module.types[ty].fields;
                        vector<IR::Operand> vals(fields.size());
                        for(size_t k = 0; k < fields.size(); k++) {
                            auto src_ptr = getFieldPtr(inst.operands[1], src, k, ty);
                            IR::Instruction load;
                            load.opcode = IR::Opcode::Load;
                            load.operands.push_back(src_ptr);
                            load.memory_type = fields[k];
                            load.result = IR::Operand{fields[k], IR::OperandKind::Register, fn.next_value++};
                            vals[k] = *load.result;
                            new_insts.push_back(std::move(load));
                        }
                        for(size_t k = 0; k < fields.size(); k++) {
                            auto dst_ptr = getFieldPtr(inst.operands[0], dst, k, ty);
                            IR::Instruction store;
                            store.opcode = IR::Opcode::Store;
                            store.operands.push_back(vals[k]);
                            store.operands.push_back(dst_ptr);
                            store.memory_type = fields[k];
                            new_insts.push_back(std::move(store));
                        }
                    }
                    else new_insts.push_back(std::move(inst));
                }
                else new_insts.push_back(std::move(inst));
            }
            b.instructions = std::move(new_insts);
        }
        return ;
    }

    void applyReplacements() {
        for(auto& b : fn.blocks) {
            for(auto& inst : b.instructions)
                for(auto& op : inst.operands)
                    if(op.kind == IR::OperandKind::Register && op.number < origin && replace_map[op.number].kind != IR::OperandKind::Constant) op = replace_map[op.number];
            if(b.terminator) 
                for(auto& op : b.terminator->operands)
                    if(op.kind == IR::OperandKind::Register && op.number < origin && replace_map[op.number].kind != IR::OperandKind::Constant) op = replace_map[op.number];
        }
        return ;
    }

    bool run() {
        if(fn.external || fn.allocas.empty()) return false;
        if(!collectCandidates()) return false;
        splitAllocas();
        rewriteBlocks();
        applyReplacements();
        return true;
    }
};

}

bool runSROA(IR::Module& module, IR::Function& fn) {

    return SROAPass(module, fn).run();
}

}