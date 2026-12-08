.DEFAULT_GOAL := build

include config.mk

# Use the system C++ toolchain (GCC on the OJ, Clang on macOS).
# Command-line assignments override these defaults.
CXX ?= c++
CXXFLAGS ?= -std=c++20 -g -O0
COMPILEDB ?= compiledb
ANTLR ?= antlr
# Optional override for an existing ANTLR 4.13.2 installation.
# By default, compile the pinned runtime sources and link them statically.
ANTLR4_RUNTIME_PREFIX ?=

CPP_BUILD_DIR := .antlr
OBJECT_DIR := $(CPP_BUILD_DIR)/obj
GENERATED_DIR := generated
ANTLR_OUTPUT_DIR := $(CPP_BUILD_DIR)/generated
GRAMMAR_COPY_DIR := $(CPP_BUILD_DIR)/grammar
GENERATED_NAMES := RxLexer RxParser RxParserBaseVisitor RxParserVisitor
GENERATED_SOURCES := $(addprefix $(GENERATED_DIR)/,$(addsuffix .cpp,$(GENERATED_NAMES)))
GENERATED_HEADERS := $(addprefix $(GENERATED_DIR)/,$(addsuffix .h,$(GENERATED_NAMES)))
COMPILER := $(CPP_BUILD_DIR)/rx-compiler
IR_COMPILER := $(CPP_BUILD_DIR)/rx-compiler-ir
CODEGEN_COMPILER := $(CPP_BUILD_DIR)/rx-compiler-codegen
CPP_SOURCES := src/main.cpp $(wildcard src/ast/*.cpp src/semantic/*.cpp)
IR_SOURCES := $(wildcard src/ir/*.cpp)
OPT_SOURCES := $(wildcard src/opt/*.cpp)
CODEGEN_SOURCES := $(wildcard src/codegen/*.cpp)
CPP_OBJECTS := $(patsubst %.cpp,$(OBJECT_DIR)/%.o,$(CPP_SOURCES) $(GENERATED_SOURCES))
IR_OBJECTS := $(patsubst %.cpp,$(OBJECT_DIR)/%.o,$(IR_SOURCES))
OPT_OBJECTS := $(patsubst %.cpp,$(OBJECT_DIR)/%.o,$(OPT_SOURCES))
CODEGEN_OBJECTS := $(patsubst %.cpp,$(OBJECT_DIR)/%.o,$(CODEGEN_SOURCES))
CPP_HEADERS := $(wildcard include/ast/*.hpp include/semantic/*.hpp include/ir/*.hpp include/opt/*.hpp include/codegen/*.hpp)
CPP_INCLUDE_FLAGS := -Iinclude -Iinclude/ast -Iinclude/semantic -Iinclude/ir -Iinclude/opt -Iinclude/codegen -I$(GENERATED_DIR)

ifneq ($(strip $(ANTLR4_RUNTIME_PREFIX)),)
CPP_INCLUDE_FLAGS += -I$(ANTLR4_RUNTIME_PREFIX)/include/antlr4-runtime
CPP_LINK_FLAGS := -L$(ANTLR4_RUNTIME_PREFIX)/lib -lantlr4-runtime \
    -Wl,-rpath,$(ANTLR4_RUNTIME_PREFIX)/lib
else
ANTLR_RUNTIME_DIR := vendor/antlr4-runtime/src
ANTLR_RUNTIME_SOURCES := $(wildcard $(ANTLR_RUNTIME_DIR)/*.cpp \
    $(ANTLR_RUNTIME_DIR)/*/*.cpp $(ANTLR_RUNTIME_DIR)/*/*/*.cpp)
ANTLR_RUNTIME_OBJECTS := $(patsubst $(ANTLR_RUNTIME_DIR)/%.cpp,$(CPP_BUILD_DIR)/runtime/%.o,$(ANTLR_RUNTIME_SOURCES))
ANTLR_RUNTIME_LIB := $(CPP_BUILD_DIR)/libantlr4-runtime.a
CPP_INCLUDE_FLAGS += -I$(ANTLR_RUNTIME_DIR) -DANTLR4CPP_STATIC -pthread
CPP_LINK_FLAGS := $(ANTLR_RUNTIME_LIB) -pthread
endif

PYTHON ?= python3
VERBOSE ?= false
# Directory paths below tests, joined with ':'; separate selections with ','.
FILTER ?=
# Optional single stage: semantic, ir, codegen, or optimization.
STAGE ?=
# Use a local Homebrew LLVM toolchain on Apple Silicon when it is available.
ifeq ($(shell uname -sm),Darwin arm64)
LOCAL_CLANG := $(firstword $(wildcard /opt/homebrew/opt/llvm@22/bin/clang /opt/homebrew/opt/llvm/bin/clang))
endif
CLANG ?= $(if $(LOCAL_CLANG),$(abspath $(LOCAL_CLANG)),clang-22)
COMPILE_TIMEOUT ?= 30
RUN_TIMEOUT ?= 10

# Export commands as data, so shell quoting survives Make's recipe expansion.
export RX_TEST_BUILD = $(BUILD)
export RX_TEST_SEMANTIC = $(SEMANTIC)
export RX_TEST_IR = $(IR)
export RX_TEST_CODEGEN = $(CODEGEN)
export RX_TEST_RUN = $(RUN)
export FILTER STAGE CLANG COMPILE_TIMEOUT RUN_TIMEOUT VERBOSE

.PHONY: build ir codegen compdb compile_commands.json generate run clean test

build: $(COMPILER)
ir: $(IR_COMPILER)
codegen: $(CODEGEN_COMPILER)

# Read a full dry run so the database also covers unfinished or up-to-date sources.
compdb: compile_commands.json
compile_commands.json:
	@set -e; tmpdir=$$(mktemp -d "$@.XXXXXX"); trap 'rm -rf "$$tmpdir"' 0; \
	    "$(MAKE_COMMAND)" -Bn codegen > "$$tmpdir/commands"; \
	    $(COMPILEDB) --full-path --parse "$$tmpdir/commands" -o "$$tmpdir/$@"; \
	    mv -f "$$tmpdir/$@" "$@"

# Normal builds use committed C++ sources: no generator or network is needed.
# Regenerate locally with ANTLR 4.13.2 after editing either grammar, then commit.
# Rx-prefixed copies avoid collisions with the ANTLR runtime class names.
generate: grammar/Lexer.g4 grammar/Parser.g4
	@$(ANTLR) 2>&1 | head -n 1 | grep -Fq 'Version 4.13.2' || { \
	    echo 'make generate requires ANTLR 4.13.2; set ANTLR to its command.' >&2; exit 1; }
	@mkdir -p $(GRAMMAR_COPY_DIR) $(ANTLR_OUTPUT_DIR) $(GENERATED_DIR)
	sed 's/^lexer grammar Lexer;/lexer grammar RxLexer;/' \
	    grammar/Lexer.g4 > $(GRAMMAR_COPY_DIR)/RxLexer.g4
	sed -e 's/^parser grammar Parser;/parser grammar RxParser;/' \
	    -e 's/tokenVocab=Lexer/tokenVocab=RxLexer/' \
	    grammar/Parser.g4 > $(GRAMMAR_COPY_DIR)/RxParser.g4
	$(ANTLR) -Dlanguage=Cpp -visitor -no-listener -package rx \
	    -Xexact-output-dir -o $(ANTLR_OUTPUT_DIR) $(GRAMMAR_COPY_DIR)/RxLexer.g4
	$(ANTLR) -Dlanguage=Cpp -visitor -no-listener -package rx \
	    -Xexact-output-dir -lib $(ANTLR_OUTPUT_DIR) -o $(ANTLR_OUTPUT_DIR) \
	    $(GRAMMAR_COPY_DIR)/RxParser.g4
	cp $(ANTLR_OUTPUT_DIR)/*.cpp $(ANTLR_OUTPUT_DIR)/*.h $(GENERATED_DIR)/

$(COMPILER) $(IR_COMPILER) $(CODEGEN_COMPILER): $(CPP_OBJECTS) $(IR_OBJECTS) $(OPT_OBJECTS) $(CODEGEN_OBJECTS) $(ANTLR_RUNTIME_LIB)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) $(CPP_LINK_FLAGS) $(LDLIBS) -o $@

$(OBJECT_DIR)/%.o: %.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(CPP_INCLUDE_FLAGS) -MMD -MP -c $< -o $@

ifeq ($(strip $(ANTLR4_RUNTIME_PREFIX)),)
$(ANTLR_RUNTIME_LIB): $(ANTLR_RUNTIME_OBJECTS)
	$(AR) rcs $@ $^

$(CPP_BUILD_DIR)/runtime/%.o: $(ANTLR_RUNTIME_DIR)/%.cpp Makefile
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) -I$(ANTLR_RUNTIME_DIR) -DANTLR4CPP_STATIC -pthread \
	    -MMD -MP -c $< -o $@
endif

-include $(CPP_OBJECTS:.o=.d) $(IR_OBJECTS:.o=.d) $(OPT_OBJECTS:.o=.d) $(CODEGEN_OBJECTS:.o=.d) $(ANTLR_RUNTIME_OBJECTS:.o=.d)

run: build
	@test -n "$(SOURCE)" || { echo 'Usage: make run SOURCE=path/to/file.rx' >&2; exit 2; }
	$(COMPILER) "$(SOURCE)"

clean:
	rm -rf $(OBJECT_DIR) $(ANTLR_OUTPUT_DIR) $(GRAMMAR_COPY_DIR) $(CPP_BUILD_DIR)/runtime $(COMPILER).dSYM $(IR_COMPILER).dSYM $(CODEGEN_COMPILER).dSYM
	rm -f $(COMPILER) $(IR_COMPILER) $(CODEGEN_COMPILER) $(CPP_BUILD_DIR)/libantlr4-runtime.a $(CPP_BUILD_DIR)/generated.stamp

test:
	@$(PYTHON) scripts/test.py
