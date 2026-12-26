#pragma once
#include "ir.hpp"

namespace rx::Opt {

void runMem2Reg(IR::Function& fn);

bool runSimplifyCFG(IR::Function& fn);

bool runSCCP(IR::Function& fn);

bool runDCE(IR::Function& fn);

bool runDeadFunctionElimination(IR::Module& module);

bool runInstCombine(IR::Function& fn);

bool runInline(IR::Module& module);

bool runSROA(IR::Module& module, IR::Function& fn);

bool runGVN(IR::Function& fn);

bool runLICM(IR::Function& fn);

}