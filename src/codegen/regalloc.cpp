#include "passes.hpp"
#include <algorithm>
#include <stdexcept>
#include <functional>
#include <optional>
#include <cstdint>
#include <vector>
#include <string>
#include <queue>
#include <array>
#include <bit>
#include <map>

using std::logic_error;
using std::vector;
using std::map;
using std::string;
using std::max;
using std::min;
using std::array;
using std::optional;
using std::pair;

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

constexpr size_t kInvalid = ~size_t(0);
struct CFGInfo {
    vector<vector<size_t>> succs, preds;
    vector<size_t> order, rpo;
    vector<int> rpo_index;
    bool reachable(size_t b) const {return b < rpo_index.size() && rpo_index[b] != -1;}
};

bool isConditionalBranch(MOpcode op) { return op == MOpcode::Beq || op == MOpcode::Bne || op == MOpcode::Blt || op == MOpcode::Bge || op == MOpcode::Bltu || op == MOpcode::Bgeu;}

CFGInfo buildCFG(const MFunction& fn) {
    CFGInfo cfg;
    if (fn.blocks.size() == 0) return cfg;
    map<string, size_t> label_to_idx = {};
    for(size_t i = 0; i < fn.blocks.size(); i++) label_to_idx[fn.blocks[i].label] = i;
    vector<vector<size_t>> succs(fn.blocks.size());
    auto add_edge = [&](size_t from, const MOperand& target_op) {
        if(target_op.kind != MOperand::Kind::BlockLabel) throw logic_error("buildSuccs: target operand is not a BlockLabel");
        auto it = label_to_idx.find(target_op.symbol);
        if(it == label_to_idx.end()) throw logic_error("buildSuccs: unknown label");
        size_t to = it->second;
        if(std::find(succs[from].begin(), succs[from].end(), to) != succs[from].end()) return ;
        succs[from].push_back(to);
    };
    for(size_t i = 0; i < fn.blocks.size(); i++) {
        const auto& block = fn.blocks[i];
        for(const auto& inst : block.instructions) {
            if(inst.opcode == MOpcode::J) add_edge(i, inst.operands[0]);
            else if(isConditionalBranch(inst.opcode)) add_edge(i, inst.operands[2]);
        }
    }
    size_t num_blocks = fn.blocks.size();
    vector<uint8_t> visited(num_blocks, 0);
    vector<size_t> order;order.reserve(num_blocks);
    std::function<void(size_t)> dfs = [&](size_t idx) {
        if(visited[idx]) return ;
        visited[idx] = 1;
        for(size_t s : succs[idx]) dfs(s);
        order.push_back(idx);
    };
    dfs(0);
    std::reverse(order.begin(), order.end());
    cfg.rpo = order;
    for(size_t i = 0; i < num_blocks; i++) if(!visited[i]) order.push_back(i);

    cfg.rpo_index.resize(num_blocks, -1);
    for(size_t i = 0; i < cfg.rpo.size(); i++) cfg.rpo_index[cfg.rpo[i]] = i;

    cfg.succs = std::move(succs);
    cfg.preds.resize(num_blocks);
    for(size_t i = 0; i < num_blocks; i++)
        for(size_t s : cfg.succs[i])
            cfg.preds[s].push_back(i);
    cfg.order = std::move(order);
    return cfg;
}

vector<size_t> computeBlockDepth(const CFGInfo& cfg) {
    size_t n = cfg.succs.size();
    vector<size_t> idom(n, kInvalid);
    if (n == 0) return {};
    idom[0] = 0;
    auto lca = [&](IR::BlockId b1, IR::BlockId b2) {
        while(b1 != b2) {
            while(cfg.rpo_index[b1] > cfg.rpo_index[b2]) b1 = idom[b1];
            while(cfg.rpo_index[b2] > cfg.rpo_index[b1]) b2 = idom[b2];
        }
        return b1;
    };
    bool changed = true;
    while(changed) {
        changed = false;
        for(size_t i = 1; i < cfg.rpo.size(); i++) {
            IR::BlockId b = cfg.rpo[i];
            IR::BlockId new_idom = kInvalid;
            for(auto p : cfg.preds[b]) {
                if(idom[p] == kInvalid) continue;
                if(new_idom == kInvalid) new_idom = p;
                else new_idom = lca(new_idom, p);
            }
            if(idom[b] != new_idom) changed = true, idom[b] = new_idom;
        }
    }
    auto dominates = [&](IR::BlockId h, IR::BlockId u) {
        while(cfg.rpo_index[u] > cfg.rpo_index[h]) u = idom[u];
        return u == h;
    };
    map<size_t, vector<size_t>> header_latches;
    for(auto u : cfg.rpo)
        for(auto h : cfg.succs[u])
            if(dominates(h, u))
                header_latches[h].push_back(u);
    vector<size_t> block_depth(n, 0);
    for(auto& [header, latches] : header_latches) {
        vector<uint8_t> in(n, 0);
        vector<size_t> worklist;
        in[header] = 1;
        for(auto u:latches) if(!in[u]) in[u] = 1, worklist.push_back(u);
        while(worklist.size()) {
            auto cur = worklist.back();
            worklist.pop_back();
            for(auto p : cfg.preds[cur]) {
                if(!cfg.reachable(p)) continue;
                if(!in[p]) in[p] = 1, worklist.push_back(p);
            }
        }
        for(size_t i = 0; i < n; i++) if(in[i]) block_depth[i]++;
    }
    return block_depth;
}

struct BitSet {
    vector<uint64_t> bits;
    explicit BitSet(size_t size) : bits((size + 63) / 64, 0) {}
    void set(size_t idx) {bits[idx >> 6] |= (1ull << (idx & 63));}
    bool get(size_t idx) const {return (bits[idx >> 6] & (1ull << (idx & 63))) != 0;}
    void clear() {std::fill(bits.begin(), bits.end(), 0);}
    void Union(const BitSet& other) {
        for(size_t i = 0; i < bits.size(); i++) bits[i] |= other.bits[i];
        return ;
    }
    bool updateLiveIn(const BitSet& ue_var, const BitSet& live_out, const BitSet& var_kill) {
        bool changed = false;
        for(size_t i = 0; i < bits.size(); i++) {
            auto new_in = ue_var.bits[i] | (live_out.bits[i] & ~var_kill.bits[i]);
            if(new_in != bits[i]) bits[i] = new_in, changed = true;
        }
        return changed;
    }
    template <class Fn>
    void forEach(Fn&& fn) const {
        for(size_t i = 0; i < bits.size(); i++) {
            uint64_t b = bits[i];
            while(b) {
                auto tz = std::countr_zero(b);
                fn((uint32_t)(i * 64 + tz));
                b &= (b-1);
            }
        }
    }
};

struct LivenessInfo {
    vector<BitSet> live_in;
    vector<BitSet> live_out;
};

LivenessInfo computeLiveness(const MFunction& fn, const CFGInfo& cfg) {
    auto block_size = fn.blocks.size();
    vector<BitSet> ue_var(block_size, BitSet(fn.next_vreg));
    vector<BitSet> var_kill(block_size, BitSet(fn.next_vreg));
    vector<BitSet> live_in(block_size, BitSet(fn.next_vreg));
    vector<BitSet> live_out(block_size, BitSet(fn.next_vreg));
    for(size_t i = 0; i < block_size; i++) {
        const auto& block = fn.blocks[i];
        for(const auto& inst : block.instructions) {
            const auto roles = operandRoles(inst.opcode);
            for(size_t idx : roles.uses) {
                const MOperand& op = inst.operands[idx];
                if(op.kind == MOperand::Kind::VReg && !var_kill[i].get(op.vreg)) ue_var[i].set(op.vreg);
            }
            if(roles.def) {
                const MOperand& op = inst.operands[*roles.def];
                if(op.kind == MOperand::Kind::VReg) var_kill[i].set(op.vreg);
            }
        }
    }
    bool changed = true;
    while(changed) {
        changed = false;
        for(size_t i = cfg.order.size(); i-- > 0; ) {
            size_t idx = cfg.order[i];
            live_out[idx].clear();
            for(size_t s : cfg.succs[idx]) live_out[idx].Union(live_in[s]);
            changed |= live_in[idx].updateLiveIn(ue_var[idx], live_out[idx], var_kill[idx]);
        }
    }
    return {std::move(live_in), std::move(live_out)};
}

struct LiveInterval {
    uint32_t vreg = 0, start = 0, end = 0;
    bool cross_call = false;
    optional<PhysReg> hint = nullopt;
    uint64_t weight = 0;
    bool operator<(const LiveInterval& other) const {return start == other.start ? end == other.end ? vreg < other.vreg : end < other.end : start < other.start;}
};

using FixedRanges = array<vector<pair<uint32_t, uint32_t>>, 8>;

struct IntervalInfo { vector<LiveInterval> intervals; FixedRanges fixed; };

bool isArgReg(PhysReg reg) {return reg >= PhysReg::a0 && reg <= PhysReg::a7;}
uint8_t argRegIndex(PhysReg reg) {return static_cast<uint8_t>(reg) - static_cast<uint8_t>(PhysReg::a0);}

IntervalInfo buildIntervals(const MFunction& fn, const CFGInfo& cfg, const LivenessInfo& liveness, const vector<size_t>& block_depth) {
    vector<uint64_t> weights(fn.next_vreg, 0);

    vector<LiveInterval> range(fn.next_vreg);
    vector<uint8_t> valid(fn.next_vreg, 0);
    
    auto extend = [&](uint32_t vreg, uint32_t pos) {
        if(!valid[vreg]) valid[vreg] = 1, range[vreg] = {vreg, pos, pos, false};
        else range[vreg].start = min(range[vreg].start, pos), range[vreg].end = max(range[vreg].end, pos);
    };

    uint32_t pos = 2;
    vector<uint32_t> call_positions;
    FixedRanges fixed;
    vector<optional<PhysReg>> hints(fn.next_vreg, nullopt);
    for(auto b: cfg.order) {
        uint32_t d = min(block_depth[b], (size_t)10);
        uint64_t step_w = 1ull << (d * 5);
        const auto& block = fn.blocks[b];
        uint32_t block_start = pos;
        array<optional<uint32_t>, 8> open_start;
        liveness.live_in[b].forEach([&](uint32_t vreg){extend(vreg, block_start);});
        for(size_t i = 0; i < block.instructions.size(); i++) {
            const auto& inst = block.instructions[i];
            uint32_t inst_pos = pos; pos+=2;
            if(inst.opcode == MOpcode::Call) call_positions.push_back(inst_pos);
            const auto roles = operandRoles(inst.opcode);
            for(size_t idx : roles.uses) {
                const MOperand& op = inst.operands[idx];
                if(op.kind == MOperand::Kind::VReg) extend(op.vreg, inst_pos), weights[op.vreg] += step_w;
                else if(op.kind == MOperand::Kind::PhysReg && isArgReg(op.preg)) {
                    uint8_t arg_idx = argRegIndex(op.preg);
                    if(open_start[arg_idx]) {
                        fixed[arg_idx].push_back({*open_start[arg_idx], inst_pos});
                        open_start[arg_idx] = nullopt;
                    }
                    else if(b == 0) fixed[arg_idx].push_back({0, inst_pos});
                }
            }
            if(roles.def) {
                const MOperand& op = inst.operands[*roles.def];
                if(op.kind == MOperand::Kind::VReg) extend(op.vreg, inst_pos), weights[op.vreg] += step_w;
                else if(op.kind == MOperand::Kind::PhysReg && isArgReg(op.preg)) open_start[argRegIndex(op.preg)] = inst_pos;
            }

            if(inst.opcode == MOpcode::Call) {
                for(size_t a = 0; a < inst.call_arg_regs; a++)
                    if(open_start[a])
                        fixed[a].push_back({*open_start[a], inst_pos});
                open_start.fill(nullopt);
                if(i + 1 < block.instructions.size() && block.instructions[i+1].opcode == MOpcode::Mv && block.instructions[i+1].operands[1].kind == MOperand::Kind::PhysReg && block.instructions[i+1].operands[1].preg == PhysReg::a0) open_start[0] = inst_pos;
            }
            else if(inst.opcode == MOpcode::Ret) {
                if(fn.has_return_value && open_start[0]) fixed[0].push_back({*open_start[0], inst_pos}), open_start[0] = nullopt;
            }
            else if(inst.opcode == MOpcode::Mv) {
                if(inst.operands[0].kind == MOperand::Kind::VReg && inst.operands[1].kind == MOperand::Kind::PhysReg && isArgReg(inst.operands[1].preg)){
                    if(!hints[inst.operands[0].vreg]) hints[inst.operands[0].vreg] = inst.operands[1].preg;
                }
                else if(inst.operands[0].kind == MOperand::Kind::PhysReg && isArgReg(inst.operands[0].preg) && inst.operands[1].kind == MOperand::Kind::VReg) {
                    if(!hints[inst.operands[1].vreg]) hints[inst.operands[1].vreg] = inst.operands[0].preg;
                }
            }
        }
        if(block.instructions.empty()) pos+=2;
        uint32_t block_end = pos - 1;
        liveness.live_out[b].forEach([&](uint32_t vreg){extend(vreg, block_end);});
    }
    vector<LiveInterval> intervals;
    intervals.reserve(fn.next_vreg);
    for(size_t i = 0; i < range.size(); i++) {
        if(!valid[i]) continue;
        auto it = std::lower_bound(call_positions.begin(), call_positions.end(), range[i].start);
        bool cross = false;
        if(it != call_positions.end() && *it <= range[i].end) cross = true;
        intervals.push_back({range[i].vreg, range[i].start, range[i].end, cross, hints[i], weights[i]});
    }
    std::sort(intervals.begin(), intervals.end());
    return {std::move(intervals), std::move(fixed)};
}

bool conflictsFixed(const LiveInterval& iv, PhysReg reg, const FixedRanges& fixed) {
    if(!isArgReg(reg)) return false;
    const auto& ranges = fixed[argRegIndex(reg)];
    auto it = std::lower_bound(ranges.begin(), ranges.end(), iv.start, [](const auto& a, uint32_t b) { return a.second <= b; });
    return it != ranges.end() && it->first < iv.end;
}

vector<size_t> linearScanRegisters(const IntervalInfo& info, AllocationPlan& plan) {
    const auto& intervals = info.intervals;
    const auto& fixed = info.fixed;
    array<PhysReg,12> kCallerRegs = {PhysReg::t3, PhysReg::t4, PhysReg::t5, PhysReg::t6, PhysReg::a7, PhysReg::a6, PhysReg::a5, PhysReg::a4, PhysReg::a3, PhysReg::a2, PhysReg::a1, PhysReg::a0};
    array<PhysReg,14> kCalleeRegs = {PhysReg::s0, PhysReg::s1, PhysReg::s2, PhysReg::s3, PhysReg::s4, PhysReg::s5, PhysReg::s6, PhysReg::s7, PhysReg::s8, PhysReg::s9, PhysReg::s10, PhysReg::s11, PhysReg::gp, PhysReg::tp};
    uint32_t free_mask = 0;
    vector<size_t> active, spill;
    auto take_reg = [&](const LiveInterval& cur, const auto& pool) -> optional<PhysReg> {
        for(PhysReg reg : pool) {
            if(free_mask & regBit(reg) && !conflictsFixed(cur, reg, fixed)) {
                free_mask ^= regBit(reg);
                return reg;
            }
        }
        return nullopt;
    };
    for(size_t i = 0; i < kCallerRegs.size(); i++) free_mask |= regBit(kCallerRegs[i]);
    for(size_t i = 0; i < kCalleeRegs.size(); i++) free_mask |= regBit(kCalleeRegs[i]);

    auto isCheaperToSpill = [&](const LiveInterval& a, const LiveInterval& b) {
        return a.weight < b.weight || (a.weight == b.weight && a.end > b.end);
    };

    for(size_t i = 0; i < intervals.size(); i++) {
        const auto& cur = intervals[i];
        for(size_t j = 0; j < active.size(); ) {
            const auto& active_interval = intervals[active[j]];
            if(active_interval.end > cur.start) {j++; continue;}
            PhysReg preg = plan[active_interval.vreg].preg;
            free_mask |= regBit(preg);
            active.erase(active.begin() + j);
        }
        
        optional<PhysReg> preg;
        if(cur.cross_call) preg = take_reg(cur, kCalleeRegs);
        else {
            if(cur.hint && (free_mask & regBit(*cur.hint)) && !conflictsFixed(cur, *cur.hint, fixed)) preg = *cur.hint, free_mask ^= regBit(*cur.hint);
            else {
                preg = take_reg(cur, kCallerRegs);
                if(preg == nullopt) preg = take_reg(cur, kCalleeRegs);
            }
        }
        if(preg != nullopt) {
            plan[cur.vreg] = VRegLocation::makeReg(*preg);
            active.push_back(i);
            continue;
        }
        
        optional<size_t> victim_pos = nullopt;
        for(size_t j = 0; j < active.size(); j++) {
            const auto& cand = intervals[active[j]];
            PhysReg preg = plan[cand.vreg].preg;
            if(cur.cross_call && !isCalleeSaved(preg)) continue;
            if(conflictsFixed(cur, preg, fixed)) continue;
            if(!victim_pos || isCheaperToSpill(cand, intervals[active[*victim_pos]])) victim_pos = j;
        }
        if(victim_pos != nullopt && isCheaperToSpill(intervals[active[*victim_pos]], cur)) {
            size_t victim_idx = active[*victim_pos];
            PhysReg preg = plan[intervals[victim_idx].vreg].preg;
            plan[intervals[victim_idx].vreg] = {};
            plan[cur.vreg] = VRegLocation::makeReg(preg);
            active[*victim_pos] = i;
            spill.push_back(victim_idx);
        }
        else spill.push_back(i);
    }

    return spill;
}

vector<optional<uint32_t>> collectIncomingArgs(const MFunction& fn) {
    vector<uint32_t> def_count(fn.next_vreg, 0);
    vector<optional<uint32_t>> incoming_fi(fn.next_vreg, nullopt);
    for(const auto& block : fn.blocks) {
        for(const auto& inst : block.instructions) {
            auto roles = operandRoles(inst.opcode);
            if(roles.def && inst.operands[*roles.def].kind == MOperand::Kind::VReg) 
                def_count[inst.operands[*roles.def].vreg]++;
            if(inst.opcode == MOpcode::LoadFrame && inst.operands[1].kind == MOperand::Kind::FrameIndex && inst.operands[1].imm == 0 
            && inst.mem_bytes == 4 && fn.frames.at(inst.operands[1].frame_index).kind == FrameObject::Kind::IncomingArg)
                incoming_fi[inst.operands[0].vreg] = inst.operands[1].frame_index;
        }
    }
    for(size_t i = 0; i < fn.next_vreg; i++) if(def_count[i] != 1) incoming_fi[i] = nullopt;
    return incoming_fi;
}

void assignSpillSlots(MFunction& fn, const vector<LiveInterval>& intervals, vector<size_t>& spilled, AllocationPlan& plan) {
    auto incoming_fi = collectIncomingArgs(fn);
    std::sort(spilled.begin(), spilled.end());
    vector<uint32_t> free_slots;
    std::priority_queue<pair<uint32_t, uint32_t>, vector<pair<uint32_t, uint32_t>>, std::greater<>> active_spills;
    for(auto idx : spilled) {
        const auto& cur = intervals[idx];
        if(incoming_fi[cur.vreg] != nullopt) {
            plan[cur.vreg] = VRegLocation::makeSpill(*incoming_fi[cur.vreg]);
            continue;
        }
        while(!active_spills.empty() && active_spills.top().first <= cur.start) {
            free_slots.push_back(active_spills.top().second);
            active_spills.pop();
        }
        uint32_t fi;
        if(!free_slots.empty()) fi = free_slots.back(), free_slots.pop_back();
        else fi = fn.addFrame({.kind = FrameObject::Kind::SpillSlot, .size = 4, .alignment = 4});
        plan[cur.vreg] = VRegLocation::makeSpill(fi);
        active_spills.push({cur.end, fi});
    }
    return ;
}

constexpr array<PhysReg, 2> kScratch = {PhysReg::t0, PhysReg::t1};

void rewriteFunction(MFunction& fn, const AllocationPlan& plan){
    uint32_t callee_mask = 0;
    for(auto& block : fn.blocks) {
        array<optional<uint32_t>, 2> cached = {nullopt, nullopt};
        size_t last_used = 1;

        vector<MInstruction> rewritten;
        rewritten.reserve(block.instructions.size() * 2);
        for(const auto& inst : block.instructions) {
            if(inst.opcode == MOpcode::LoadFrame && 
                inst.operands[0].kind == MOperand::Kind::VReg && inst.operands[1].kind == MOperand::Kind::FrameIndex && 
                inst.operands[1].imm == 0 && inst.mem_bytes == 4) {
                auto tmp = plan.at(inst.operands[0].vreg);
                if(tmp.kind == VRegLocation::Kind::Spill && tmp.frame_index == inst.operands[1].frame_index)continue;
            }
            const auto roles = operandRoles(inst.opcode);
            auto newinst = inst;

            array<bool, 2> locked = {false, false};
            vector<size_t> miss_uses;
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
                        auto fi = loc.frame_index;
                        if(cached[0] == fi) newinst.operands[idx] = MOperand::makePhysReg(kScratch[0]), locked[0] = true, last_used = 0;
                        else if(cached[1] == fi) newinst.operands[idx] = MOperand::makePhysReg(kScratch[1]), locked[1] = true, last_used = 1;
                        else miss_uses.push_back(idx);
                        break;
                    }
                }
            }
            for(auto idx : miss_uses) {
                auto fi = plan.at(inst.operands[idx].vreg).frame_index;
                if(cached[0] == fi || cached[1] == fi) newinst.operands[idx] = MOperand::makePhysReg(cached[0] == fi ? kScratch[0] : kScratch[1]);
                else {
                    size_t slot = 0;
                    if(!locked[0] && !locked[1]) slot = (cached[0] != nullopt && cached[1] != nullopt) ? last_used ^ 1 : (cached[0] == nullopt ? 0 : 1);
                    else if(!locked[0]) slot = 0;
                    else if(!locked[1]) slot = 1;
                    else throw logic_error("both scratch registers locked");
                    newinst.operands[idx] = MOperand::makePhysReg(kScratch[slot]);
                    rewritten.push_back({.opcode = MOpcode::LoadFrame, .operands = {MOperand::makePhysReg(kScratch[slot]), MOperand::makeFrameIndex(fi, 0)}, .mem_bytes = 4});
                    cached[slot] = fi, locked[slot] = true, last_used = slot;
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
            
            if(inst.opcode == MOpcode::Call) cached = {nullopt, nullopt};
            if(spill_def_fi != nullopt) {
                cached[0] = *spill_def_fi, last_used = 0;
                if(cached[1] == *spill_def_fi) cached[1] = nullopt;
            }
        }
        block.instructions = std::move(rewritten);
    }
    fn.used_callee_saved_mask = callee_mask;
    return ;
}

}

void runSpillAllRegAlloc(MFunction& fn) {
    rewriteFunction(fn, buildSpillAllPlan(fn));
    return ;
}

void runLinearScanRegAlloc(MFunction& fn) {
    auto cfg = buildCFG(fn);
    auto liveness = computeLiveness(fn, cfg);
    auto block_depth = computeBlockDepth(cfg);
    auto info = buildIntervals(fn, cfg, liveness, block_depth);
    AllocationPlan plan(fn.next_vreg);
    auto spilled = linearScanRegisters(info, plan);
    assignSpillSlots(fn, info.intervals, spilled, plan);
    rewriteFunction(fn, plan);
    return ;
}

}