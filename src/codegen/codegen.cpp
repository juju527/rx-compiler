#include "codegen.hpp"
#include "passes.hpp"
#include <stdexcept>

using std::logic_error;

namespace rx::Codegen {

MModule compile(const IR::Module& module, const CodegenOptions& options){
    auto mmodule = selectInstructions(module, options);
    for(auto& fn : mmodule.functions) {
        placeOutgoingArgStoresEarly(fn);
        switch(options.regalloc) {
            case RegAllocStrategy::SpillAll: runSpillAllRegAlloc(fn); break;
            case RegAllocStrategy::LinearScan: runLinearScanRegAlloc(fn); break;
            default: throw logic_error("compile: unknown regalloc strategy");
        }
        finalizeFrames(fn, options);
        optimizeBlockLayout(fn);
        invertBranchesToFallthrough(fn);
        if(options.relax_branches) relaxBranches(fn);
    }
    return mmodule;
}

void compileAndWriteAsm(const IR::Module& module, std::ostream& out, const CodegenOptions& options){
    writeAsm(compile(module, options), out);
    return ;
}

}