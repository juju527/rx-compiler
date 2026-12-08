#pragma once
#include "ir.hpp"

namespace rx::Opt {

struct OptOptions {
    bool mem2reg = true;
    bool simplify_cfg = true;
    bool sccp = true;
};
void optimize(IR::Module& module, const OptOptions& options = {});

}