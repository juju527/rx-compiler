#include "opt.hpp"
#include "opt_passes.hpp"

namespace rx::Opt {

void optimize(IR::Module& module, const OptOptions& options) {
    bool again = false;
    do {
        again = false;
        if(options.mem2reg) for(auto& [name, fn]: module.functions) runMem2Reg(fn);
        for(auto& [name, fn]: module.functions) {
            bool changed = true;
            while (changed) {
                changed = false;
                if (options.sccp) changed |= runSCCP(fn);
                if (options.instcombine) changed |= runInstCombine(fn);
                if (options.simplify_cfg) changed |= runSimplifyCFG(fn);
                if (options.gvn) changed |= runGVN(fn);
                if (options.licm) changed |= runLICM(fn);
                if (options.dce) changed |= runDCE(fn);
            }
        }
        if(options.dead_function_elim) runDeadFunctionElimination(module);
        if(options.inlining) again = runInline(module);
        if(!again && options.sroa) for (auto& [name, fn] : module.functions) again |= runSROA(module, fn);
    }while(again);
    return ;
}

}