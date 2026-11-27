#include "lower.hpp"

using std::function;

namespace rx::IR {
    
using namespace AST;

EvalResult Lowerer::visit(const IfExpr& node) {
    auto condition = lowerExpr(*node.condition);
    if (!condition.normal()) return condition;
    auto operand = snapshot(condition).directOperand();
    auto then_block = builder().block();
    auto else_block = builder().block();
    auto merge_block = builder().block();
    auto result_slot = createStorageSlot(exprInfo(node).type);
    builder().branch(operand, then_block, else_block);

    size_t incoming = 0;
    auto finish_branch = [&](const EvalResult& result) {
        if (!result.normal()) return;
        storeValue(result_slot, snapshot(result));
        builder().jump(merge_block);
        ++incoming;
    };
    builder().setBlock(then_block);
    finish_branch(lowerExpr(*node.then_branch));
    builder().setBlock(else_block);
    finish_branch(node.else_branch ? lowerExpr(*node.else_branch) : EvalResult{});

    builder().setBlock(merge_block);
    if (!incoming) {
        builder().unreachable();
        return EvalResult::terminated();
    }
    return valueFromResultSlot(result_slot);
}

EvalResult Lowerer::lowerShortCircuitExpr(const BinaryExpr& node) {
    auto left = lowerExpr(*node.left);
    if (!left.normal()) return left;
    auto condition = snapshot(left).directOperand();
    auto result_slot = createStorageSlot(semantic::boolean);
    auto rhs = builder().block();
    auto shortcut = builder().block();
    auto merge = builder().block();
    const bool is_and = node.op == BinaryOp::LogicalAnd;
    builder().branch(condition, is_and ? rhs : shortcut, is_and ? shortcut : rhs);

    builder().setBlock(shortcut);
    storeValue(result_slot, Value::direct(semantic::boolean, constant(I1, is_and ? 0 : 1)));
    builder().jump(merge);

    builder().setBlock(rhs);
    auto right = lowerExpr(*node.right);
    if (right.normal()) {
        storeValue(result_slot, snapshot(right));
        builder().jump(merge);
    }
    builder().setBlock(merge);
    return valueFromResultSlot(result_slot);
}

EvalResult Lowerer::lowerLoopExpr(const Exprnode& node) {
    if (node.kind == nodeKind::WhileExpr) {
        const auto& loop = static_cast<const WhileExpr&>(node);
        auto condition_block = builder().block();
        builder().jump(condition_block);
        builder().setBlock(condition_block);
        auto condition = lowerExpr(*loop.condition);
        if (!condition.normal()) return condition;
        auto operand = snapshot(condition).directOperand();
        auto body = builder().block();
        auto exit = builder().block();
        context().loops.emplace(node.id, LoopTarget{condition_block, exit, {}});
        builder().branch(operand, body, exit);

        builder().setBlock(body);
        auto result = lowerExpr(*loop.body);
        if (result.normal()) builder().jump(condition_block);
        context().loops.erase(node.id);
        builder().setBlock(exit);
        return Value{};
    }

    const auto& loop = static_cast<const LoopExpr&>(node);
    auto body = builder().block();
    auto exit = builder().block();
    auto result_slot = createStorageSlot(exprInfo(node).type);
    context().loops.emplace(node.id, LoopTarget{body, exit, result_slot});
    builder().jump(body);
    builder().setBlock(body);
    auto body_result = lowerExpr(*loop.body);
    if (body_result.normal()) builder().jump(body);

    auto incoming_breaks = context().loops.at(node.id).break_edge_count;
    context().loops.erase(node.id);
    builder().setBlock(exit);
    if (!incoming_breaks) {
        builder().unreachable();
        return EvalResult::terminated();
    }
    return valueFromResultSlot(result_slot);
}

EvalResult Lowerer::visit(const WhileExpr& node) {return lowerLoopExpr(node);}
EvalResult Lowerer::visit(const LoopExpr& node) {return lowerLoopExpr(node);}

EvalResult Lowerer::lowerJumpExpr(const Exprnode& node) {
    if (!exprInfo(node).jump_target) fail("jump has no semantic target");
    auto target = *exprInfo(node).jump_target;
    if (node.kind == nodeKind::ReturnExpr) {
        const auto& jump = static_cast<const ReturnExpr&>(node);
        auto result = jump.value ? lowerExpr(*jump.value) : EvalResult{};
        if (result.normal()) emitFunctionReturn(snapshot(result));
    }
    else if (node.kind == nodeKind::BreakExpr) {
        const auto& jump = static_cast<const BreakExpr&>(node);
        auto result = jump.value ? lowerExpr(*jump.value) : EvalResult{};
        if (result.normal()) {
            auto& loop = context().loops.at(target);
            storeValue(loop.result_slot, snapshot(result));
            builder().jump(loop.exit_block);
            loop.break_edge_count++;
        }
    }
    else builder().jump(context().loops.at(target).continue_block);
    return EvalResult::terminated();
}

EvalResult Lowerer::visit(const ReturnExpr& node) {return lowerJumpExpr(node);}
EvalResult Lowerer::visit(const ContinueExpr& node) {return lowerJumpExpr(node);}
EvalResult Lowerer::visit(const BreakExpr& node) {return lowerJumpExpr(node);}

// 回调（callback）
void Lowerer::emitIndexLoop(Operand length, const function<void(Operand)>& body) {
    auto counter = builder().slot(I32);
    builder().store(constant(I32, 0), counter);
    auto condition_block = builder().block();
    auto iteration = builder().block();
    auto exit = builder().block();
    builder().jump(condition_block);
    builder().setBlock(condition_block);
    auto index = builder().load(I32, counter);
    builder().branch(builder().compare(Predicate::ULT, index, length), iteration, exit);

    builder().setBlock(iteration);
    body(index);
    if (builder().live()) {
        auto next = builder().binary(Opcode::Add, index, constant(I32, 1));
        builder().store(next, counter);
        builder().jump(condition_block);
    }
    builder().setBlock(exit);
    return ;
}

}