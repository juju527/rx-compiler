#include "analysis.hpp"
#include "ir.hpp"
#include <map>
#include <algorithm>
#include <stdexcept>
#include <functional>

using std::map;
using std::max;

namespace rx::Opt {

CFGInfo buildCFG(const IR::Function& fn) {
    size_t n = fn.blocks.size();
    CFGInfo cfg;
    cfg.succs.resize(n);cfg.preds.resize(n);
    cfg.rpo_index.resize(n, -1);

    if(n == 0) return cfg;

    for(size_t u = 0; u < n; u++) {
        if(!fn.blocks[u].terminator) throw std::logic_error("unterminated block");
        const auto& term = *fn.blocks[u].terminator;
        for(auto v : term.targets) {
            if(v >= n) throw std::logic_error("invalid target block");
            if(std::find(cfg.succs[u].begin(), cfg.succs[u].end(), v) == cfg.succs[u].end()) cfg.succs[u].push_back(v);
            if(std::find(cfg.preds[v].begin(), cfg.preds[v].end(), u) == cfg.preds[v].end()) cfg.preds[v].push_back(u);
        }
    }
    vector<uint8_t> visited(n, 0);
    std::function<void(size_t)> dfs = [&](size_t u) {
        visited[u] = 1;
        for(auto v : cfg.succs[u]) if(!visited[v]) dfs(v);
        cfg.rpo.push_back(u);
    };
    dfs(0);
    std::reverse(cfg.rpo.begin(), cfg.rpo.end());
    for(size_t i = 0; i < cfg.rpo.size(); i++) cfg.rpo_index[cfg.rpo[i]] = i;
    return cfg;
}

DomTree buildDomTree(const CFGInfo& cfg) {
    size_t n = cfg.succs.size();
    DomTree dom;
    dom.idom.resize(n, DomTree::kInvalid);
    dom.children.resize(n);
    dom.tin.resize(n);dom.tout.resize(n);
    dom.df.resize(n);

    if(n == 0) return dom;
    dom.idom[0] = 0;
    
    auto lca = [&](IR::BlockId b1, IR::BlockId b2) {
        while(b1 != b2) {
            while(cfg.rpo_index[b1] > cfg.rpo_index[b2]) b1 = dom.idom[b1];
            while(cfg.rpo_index[b2] > cfg.rpo_index[b1]) b2 = dom.idom[b2];
        }
        return b1;
    };

    bool changed = true;
    while(changed) {
        changed = false;
        for(size_t i = 1; i < cfg.rpo.size(); i++) {
            IR::BlockId b = cfg.rpo[i];
            IR::BlockId new_idom = DomTree::kInvalid;
            for(auto p : cfg.preds[b]) {
                if(dom.idom[p] == DomTree::kInvalid) continue;
                if(new_idom == DomTree::kInvalid) new_idom = p;
                else new_idom = lca(new_idom, p);
            }
            if(dom.idom[b] != new_idom) changed = true, dom.idom[b] = new_idom;
        }
    }

    for(size_t i = 1; i < cfg.rpo.size(); i++) {
        IR::BlockId b = cfg.rpo[i];
        if(dom.idom[b] != DomTree::kInvalid) dom.children[dom.idom[b]].push_back(b);
    }

    uint32_t timer = 0;
    std::function<void(IR::BlockId)> dfs = [&](IR::BlockId b) {
        dom.tin[b] = ++timer;
        for(auto c : dom.children[b]) dfs(c);
        dom.tout[b] = timer;
    };
    dfs(0);

    for(auto b : cfg.rpo) {
        size_t cnt = 0;
        for(auto p : cfg.preds[b]) if(cfg.reachable(p)) cnt++;
        if(cnt < 2) continue;
        for(auto p : cfg.preds[b]) {
            if(!cfg.reachable(p)) continue;
            IR::BlockId runner = p;
            while(runner != dom.idom[b]) {
                if(std::find(dom.df[runner].begin(), dom.df[runner].end(), b) == dom.df[runner].end()) dom.df[runner].push_back(b);
                runner = dom.idom[runner];
            }
        }
    }

    return dom;
}

LoopInfo buildLoopInfo(const CFGInfo& cfg, const DomTree& dom) {
    LoopInfo info;
    size_t n = cfg.succs.size();
    if(n == 0) return info;
    info.block_depth.assign(n, 0);
    map<IR::BlockId, size_t> header_to_idx;
    for(auto u :cfg.rpo) {
        for(auto h : cfg.succs[u]) {
            if(dom.dominates(h, u)) {
                auto it =header_to_idx.find(h);
                size_t idx;
                if(it == header_to_idx.end()) info.loops.push_back({.header = h}), idx = info.loops.size() - 1, header_to_idx[h] = idx;
                else idx = it->second;
                info.loops[idx].latches.push_back(u);
            }
        }
    }
    for(auto& loop : info.loops) {
        loop.block_set.insert(loop.header);
        vector<IR::BlockId> worklist;
        for(auto u : loop.latches) if(loop.block_set.insert(u).second) worklist.push_back(u);
        while(worklist.size()) {
            auto cur = worklist.back();
            worklist.pop_back();
            for(auto p : cfg.preds[cur]) {
                if(!cfg.reachable(p)) continue;
                if(loop.block_set.insert(p).second) worklist.push_back(p);
            }
        }
        loop.blocks.assign(loop.block_set.begin(), loop.block_set.end());
        std::sort(loop.blocks.begin(), loop.blocks.end(), [&](IR::BlockId a, IR::BlockId b) {return cfg.rpo_index[a] < cfg.rpo_index[b];});
    }

    for(size_t i = 0; i < info.loops.size(); i++) {
        auto& loop = info.loops[i];
        size_t p = Loop::kNoLoop;
        for(size_t j = 0; j < info.loops.size(); j++) {
            if(i == j) continue;
            auto& other = info.loops[j];
            if(!other.block_set.count(loop.header)) continue;
            if(other.blocks.size() <= loop.blocks.size()) continue;
            if(p == Loop::kNoLoop || info.loops[p].blocks.size() > other.blocks.size()) p = j;
        }
        loop.parent = p;
        if(p != Loop::kNoLoop) info.loops[p].children.push_back(i);
    }

    for(size_t i = 0; i < info.loops.size(); i++) {
        auto& loop = info.loops[i];
        size_t dep = 0, x = i;
        while(x != Loop::kNoLoop) x = info.loops[x].parent, dep++;
        loop.depth = dep;
    }
    for(size_t i = 0; i < info.loops.size(); i++) {
        auto& loop = info.loops[i];
        for(auto b : loop.blocks) info.block_depth[b] = max(info.block_depth[b], loop.depth);
    }

    return info;
}

}