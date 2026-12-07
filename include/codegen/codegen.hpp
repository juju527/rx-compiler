#pragma once
#include "ir.hpp"
#include "mir.hpp"
#include <ostream>

namespace rx::Codegen {

enum class RegAllocStrategy {SpillAll, LinearScan,};

struct CodegenOptions {
    RegAllocStrategy regalloc = RegAllocStrategy::LinearScan;
    bool fuse_icmp_branch = true;
    bool omit_leaf_ra = true;
    bool relax_branches = true;
};

MModule compile(const IR::Module& module, const CodegenOptions& options = {});
void writeAsm(const MModule& module, std::ostream& out);
void compileAndWriteAsm(const IR::Module& module, std::ostream& out, const CodegenOptions& options = {});

}