#pragma once

#include "ir.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>

using std::vector;

namespace rx::Opt {

struct CFGInfo {
    vector<vector<IR::BlockId>> succs;
    vector<vector<IR::BlockId>> preds;
    vector<IR::BlockId> rpo;
    vector<int> rpo_index;

    bool reachable(IR::BlockId b) const {return b < rpo_index.size() && rpo_index[b] != -1;}
};

struct DomTree {
    static constexpr IR::BlockId kInvalid = ~IR::BlockId(0);
    vector<IR::BlockId> idom;// 支配树父亲。
    vector<vector<IR::BlockId>> children;// 支配树孩子。
    vector<uint32_t> tin, tout;// 支配树 DFS 进出栈时间戳。
    vector<vector<IR::BlockId>> df;// 支配边界。

    bool dominates(IR::BlockId a, IR::BlockId b) const {
        if (a >= tin.size() || b >= tin.size() || tin[a] == 0 || tin[b] == 0) return false;
        return tin[a] <= tin[b] && tout[a] >= tout[b];
    }
    bool strictlyDominates(IR::BlockId a, IR::BlockId b) const { return a != b && dominates(a, b); }
};

CFGInfo buildCFG(const IR::Function& fn);
DomTree buildDomTree(const CFGInfo& cfg);

}