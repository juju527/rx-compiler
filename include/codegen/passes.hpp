#pragma once
#include "codegen.hpp"

namespace rx::Codegen {

MModule selectInstructions(const IR::Module& module, const CodegenOptions& options);

void runSpillAllRegAlloc(MFunction& fn);

void finalizeFrames(MFunction& fn, const CodegenOptions& options);

}