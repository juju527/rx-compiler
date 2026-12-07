#pragma once
#include "codegen.hpp"

namespace rx::Codegen {

MModule selectInstructions(const IR::Module& module, const CodegenOptions& options);

void runSpillAllRegAlloc(MFunction& fn);

void runLinearScanRegAlloc(MFunction& fn);

void finalizeFrames(MFunction& fn, const CodegenOptions& options);

constexpr int64_t kMaxBranchDistance = 3800;
void relaxBranches(MFunction& fn);

}