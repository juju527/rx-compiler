#include <antlr4-runtime.h>
#include "RxLexer.h"
#include "RxParser.h"
#include "builder.hpp"
#include "checker.hpp"
#include "lower.hpp"
#include "codegen.hpp"

#include <fstream>
#include <iostream>
#include <sstream>

using std::string;

int STAGE = 0;
string OutputFile = "";

int main(int argc, char* argv[]) {
    string filename = "";
    for (int i = 1; i < argc; i++) {
        const string arg = argv[i];
        if (arg == "--stage" && i + 1 < argc) {
            if (string(argv[i + 1]) == "semantic") STAGE = 1;
            else if (string(argv[i + 1]) == "ir") STAGE = 2;
            else if (string(argv[i + 1]) == "codegen") STAGE = 3;
            else STAGE = 4;
            i++;
        }
        else if (arg == "-o" && i + 1 < argc) {
            OutputFile = argv[i + 1];
            i++;
        }
        else if (filename.empty() && !arg.empty() && arg.front() != '-') filename = arg;
    }

    if (filename.empty()){ std::cerr << "no input file \n"; return 2; }

    std::ifstream source(filename, std::ios::binary);
    if (!source) { std::cerr << "cannot open file\n"; return 2; }

    antlr4::ANTLRInputStream input(source);
    rx::RxLexer lexer(&input);
    antlr4::CommonTokenStream tokens(&lexer);
    rx::RxParser parser(&tokens);
    auto tree = parser.crate();
    if (lexer.getNumberOfSyntaxErrors() != 0 || parser.getNumberOfSyntaxErrors() != 0) return 1;

    rx::AST::ASTbuilder builder;
    auto rt = builder.build(tree);

    try {
        rx::semantic::Checker checker;
        auto result = checker.run(*rt);
        if (STAGE == 1) return 0;
        auto module = rx::IR::lower(*rt, result);
        if(STAGE == 2)  {
            std::ostringstream text;
            rx::IR::writeLLVM(module, text);

            if (OutputFile.empty()) std::cout << text.str();
            else {
                std::ofstream output(OutputFile, std::ios::binary | std::ios::trunc);
                if (!output) { std::cerr << "cannot create output file\n"; return 2; }
                output << text.str();
                if (!output) { std::cerr << "failed writing output file\n"; return 2; }
            }
            return 0;
        }
        if(STAGE == 3) {
            rx::Codegen::CodegenOptions options;
            std::ostringstream text;
            rx::Codegen::compileAndWriteAsm(module, text, options);
            if (OutputFile.empty()) std::cout << text.str();
            else {
                std::ofstream output(OutputFile, std::ios::binary | std::ios::trunc);
                if (!output) { std::cerr << "cannot create output file\n"; return 2; }
                output << text.str();
                if (!output) { std::cerr << "failed writing output file\n"; return 2; }
            }
            return 0;
        }
    }
    catch (const rx::semantic::Diagnostic& e) {
        std::cerr << "error: " << e.what() << std::endl;
        return 1;
    }
    catch (const std::exception& e) {
        std::cerr << "internal error: " << e.what() << std::endl;
        return 2;
    }

    return 0;
}
