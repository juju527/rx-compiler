#include "codegen.hpp"
#include "passes.hpp"
#include <stdexcept>

using std::logic_error;

namespace rx::Codegen {

MModule compile(const IR::Module& module, const CodegenOptions& options){
    auto mmodule = selectInstructions(module, options);
    for(auto& fn : mmodule.functions) {
        if(options.regalloc == RegAllocStrategy::SpillAll) runSpillAllRegAlloc(fn);
        else throw logic_error("compile: unsupported regalloc strategy");
        finalizeFrames(fn, options);
        if(options.relax_branches) relaxBranches(fn);
    }
    return mmodule;
}

void compileAndWriteAsm(const IR::Module& module, std::ostream& out, const CodegenOptions& options){
    writeAsm(compile(module, options), out);
    return ;
}

}