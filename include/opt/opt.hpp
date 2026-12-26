#pragma once
#include "ir.hpp"

namespace rx::Opt {

struct OptOptions {
    bool mem2reg = true;
    bool simplify_cfg = true;
    bool sccp = true;
    bool dce = true;
    bool dead_function_elim = true;
    bool instcombine = true;
    bool inlining = true;
    bool sroa = true;
    bool gvn = true;
    bool licm = true;
};
void optimize(IR::Module& module, const OptOptions& options = {});

}