#include "opt.hpp"
#include "opt_passes.hpp"

namespace rx::Opt {

void optimize(IR::Module& module, const OptOptions& options) {
    if(options.mem2reg) for(auto& [name, fn]: module.functions) runMem2Reg(fn);
    return ;
}

}