#include "lower.hpp"

using std::make_pair;
using std::to_string;

namespace rx::IR {

using namespace AST;

// 会调用 C 的标准库函数。
void Lowerer::emitRuntimeSupport() {
    module.declare("printf", {I32, {Ptr}, true}, true);
    module.declare("scanf", {I32, {Ptr}, true}, true);
    module.declare("malloc", {Ptr, {I32}}, true);
    module.declare("memmove", {Ptr, {Ptr,Ptr, I32}}, true);
    module.declare("memcpy", {Ptr, {Ptr, Ptr, I32}}, true);
    auto format_type = module.array(I8, 3);
    auto line_type = module.array(I8, 4);
    module.globals.push_back({"rx.rt.fmt", {'%', 'd', 0}, format_type});
    module.globals.push_back({"rx.rt.line", {'%', 'd', 10, 0}, line_type});

    beginFunction(module.declare("rx.rt.print", {Void, {I32}}));
    builder().call("printf", {global("rx.rt.fmt"), builder().parameter(0)});
    builder().ret();
    endFunction();

    beginFunction(module.declare("rx.rt.println", {Void, {I32}}));
    builder().call("printf", {global("rx.rt.line"), builder().parameter(0)});
    builder().ret();
    endFunction();

    beginFunction(module.declare("rx.rt.get", {I32, {}}), semantic::i32);
    auto slot = builder().slot(I32);
    builder().call("scanf", {global("rx.rt.fmt"), slot});
    builder().ret(builder().load(I32, slot));
    endFunction();
}

string Lowerer::ensureRuntimeFunction(RuntimeOp operation, SourceTypeId type) {
    const auto key = make_pair(operation, type);
    if (auto found = runtime_symbols.find(key); found != runtime_symbols.end()) return found->second;

    if (operation == RuntimeOp::Clone || operation == RuntimeOp::Equal) {
        auto capability = operation == RuntimeOp::Clone ? semantic::Capability::Clone : semantic::Capability::PartialEq;
        const auto& table = semantic.capabilities.at(size_t(capability));
        auto found = table.find(type);
        if (found == table.end() || !found->second) fail("missing runtime operation capability for source type " + to_string(type));
    }

    static const char* names[] = {"clone", "equal", "push", "remove"};
    auto name = "rx.rt." + string(names[size_t(operation)]) + "." + to_string(type);
    Signature signature;
    if (operation == RuntimeOp::Equal) signature = {I1, {Ptr, Ptr}};
    else if (operation == RuntimeOp::VecRemove) signature = {Void, {Ptr, Ptr, I32}};
    else signature = {Void, {Ptr, Ptr}};
    module.declare(name, signature);

    runtime_symbols.emplace(key, name);
    pending_runtime_ops.push_back(key);
    return name;
}

void Lowerer::emitCloneCall(SourceTypeId type, Operand destination, Operand source) {builder().call(ensureRuntimeFunction(RuntimeOp::Clone, type), {destination, source});}
Operand Lowerer::emitEqualityCall(SourceTypeId type, Operand left, Operand right) {return builder().call(ensureRuntimeFunction(RuntimeOp::Equal, type), {left, right});}

void Lowerer::emitPendingRuntimeDefinitions() {
    for (size_t i = 0; i < pending_runtime_ops.size(); i++) {
        const auto key = pending_runtime_ops[i];
        emitRuntimeDefinition(key.first, key.second);
    }
    return ;
}

void Lowerer::emitCloneBody(SourceTypeId type) {
    auto destination = builder().parameter(0);
    auto source = builder().parameter(1);
    const auto description = sourceType(type);
    Place to{type, destination};
    Place from{type, source};
    switch (description.kind) {
    case semantic::TypeKind::Unit: break;
    case semantic::TypeKind::Bool:
    case semantic::TypeKind::I32:
    case semantic::TypeKind::U32:
    case semantic::TypeKind::ISize:
    case semantic::TypeKind::USize:
    case semantic::TypeKind::Reference:
        storeValue(to, loadScalar(from));
        break;
    case semantic::TypeKind::Box: {
        auto pointer = builder().call("malloc", {constant(I32, storageLayout(description.element).size)});
        emitCloneCall(description.element, pointer, builder().load(Ptr, source));
        builder().store(pointer, destination);
        break;
    }
    case semantic::TypeKind::Struct: {
        const auto& fields = semantic.structs.at(description.declaration).fields;
        for (size_t i = 0; i < fields.size(); i++) {
            auto field_to = projectField(to, i);
            auto field_from = projectField(from, i);
            emitCloneCall(fields[i].type, field_to.address, field_from.address);
        }
        break;
    }
    case semantic::TypeKind::Array:
        emitIndexLoop(constant(I32, description.length), [&](Operand index) {
            auto element_to = projectElement(to, index);
            auto element_from = projectElement(from, index);
            emitCloneCall(description.element, element_to.address, element_from.address);
        });
        break;
    case semantic::TypeKind::Vec: {
        auto length = builder().load(I32, vecFieldAddress(from, VecField::Length));
        builder().store(length, vecFieldAddress(to, VecField::Length));
        builder().store(length, vecFieldAddress(to, VecField::Capacity));
        builder().store(constant(Ptr, 0), vecFieldAddress(to, VecField::Data));
        auto nonempty = builder().block();
        auto done = builder().block();
        builder().branch(builder().compare(Predicate::NE, length, constant(I32, 0)), nonempty, done);
        builder().setBlock(nonempty);
        auto bytes = builder().binary(Opcode::Mul, length, constant(I32, storageLayout(description.element).size));
        auto data = builder().call("malloc", {bytes});
        builder().store(data, vecFieldAddress(to, VecField::Data));
        emitIndexLoop(length, [&](Operand index) {
            auto element_to = projectElement(to, index);
            auto element_from = projectElement(from, index);
            emitCloneCall(description.element, element_to.address, element_from.address);
        });
        builder().jump(done);
        builder().setBlock(done);
        break;
    }
    default: fail("unsupported clone type");
    }
    builder().ret();
    return ;
}

void Lowerer::emitRuntimeDefinition(RuntimeOp operation, SourceTypeId type) {
    const auto& name = runtime_symbols.at({operation, type});
    beginFunction(module.functions.at(name), operation == RuntimeOp::Equal ? semantic::boolean : semantic::unit);
    switch (operation) {
    case RuntimeOp::Clone: emitCloneBody(type); break;
    case RuntimeOp::Equal: emitEqualityBody(type); break;
    case RuntimeOp::VecPush: emitVecPushBody(type); break;
    case RuntimeOp::VecRemove: emitVecRemoveBody(type); break;
    }
    endFunction();
    return ;
}


}