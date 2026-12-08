#pragma once
#include "ir.hpp"

namespace rx::Opt {

void runMem2Reg(IR::Function& fn);

bool runSimplifyCFG(IR::Function& fn);

bool runSCCP(IR::Function& fn);

}