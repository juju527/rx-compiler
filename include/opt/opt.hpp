#pragma once
#include "ir.hpp"

namespace rx::Opt {

struct OptOptions {
    bool mem2reg = true;
};
void optimize(IR::Module& module, const OptOptions& options = {});

}