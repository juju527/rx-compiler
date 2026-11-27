#include "lower.hpp"

namespace rx::IR {

using namespace AST;

// 内置函数的 Runtime。
Value Lowerer::emitBuiltinCall(const semantic::CallableInfo& target, const vector<Value>& arguments) {
    switch (target.builtin) {
    case semantic::Builtin::PrintI32:
        builder().call("rx.rt.print", {arguments.at(0).directOperand()});
        return Value{};
    case semantic::Builtin::PrintlnI32:
        builder().call("rx.rt.println", {arguments.at(0).directOperand()});
        return Value{};
    case semantic::Builtin::GetI32:
        return Value::direct(semantic::i32, builder().call("rx.rt.get", {}));
    case semantic::Builtin::ArrayLen:
        return Value::direct(semantic::usize, constant(I32, sourceType(target.self).length));
    case semantic::Builtin::BoxNew: {
        auto element_type = sourceType(target.result).element;
        auto pointer = builder().call("malloc", {constant(I32, storageLayout(element_type).size)});
        storeValue(Place{element_type, pointer}, arguments.at(0));
        return Value::direct(target.result, pointer);
    }
    case semantic::Builtin::VecNew: {
        auto result = createStorageSlot(target.result);
        auto vector = result.place();
        builder().store(constant(Ptr, 0), vecFieldAddress(vector, VecField::Data));
        builder().store(constant(I32, 0), vecFieldAddress(vector, VecField::Length));
        builder().store(constant(I32, 0), vecFieldAddress(vector, VecField::Capacity));
        return valueFromResultSlot(result);
    }
    case semantic::Builtin::VecLen:
    case semantic::Builtin::VecIsEmpty: {
        Place vector{target.self, arguments.at(0).directOperand()};
        auto length = builder().load(I32, vecFieldAddress(vector, VecField::Length));
        if (target.builtin == semantic::Builtin::VecIsEmpty) length = builder().compare(Predicate::EQ, length, constant(I32, 0));
        return Value::direct(target.result, length);
    }
    case semantic::Builtin::VecPush: {
        auto value = materialize(arguments.at(1));
        builder().call(ensureRuntimeFunction(RuntimeOp::VecPush, target.self), {arguments.at(0).directOperand(), value.address});
        return Value{};
    }
    case semantic::Builtin::VecRemove: {
        auto output = createStorageSlot(target.result);
        builder().call(ensureRuntimeFunction(RuntimeOp::VecRemove, target.self), {output.place().address, arguments.at(0).directOperand(), arguments.at(1).directOperand()});
        return valueFromResultSlot(output);
    }
    case semantic::Builtin::Clone: {
        if (target.result == semantic::unit) return Value{};
        auto output = createStorageSlot(target.result);
        emitCloneCall(target.result, output.place().address, arguments.at(0).directOperand());
        return valueFromResultSlot(output);
    }
    default: fail("unsupported builtin");
    }
}

}