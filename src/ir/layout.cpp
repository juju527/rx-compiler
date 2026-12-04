#include "lower.hpp"

#include <utility>

using std::to_string;

namespace rx::IR {

semantic::Type Lowerer::sourceType(SourceTypeId type) const {return semantic.types[type];}

bool Lowerer::isAggregate(SourceTypeId type) const {
    auto kind = sourceType(type).kind;
    return kind == semantic::TypeKind::Array || kind == semantic::TypeKind::Struct || kind == semantic::TypeKind::Vec;
}

StorageLayout Lowerer::storageLayout(SourceTypeId id) {
    auto found = layouts.find(id);
    if (found != layouts.end()) return found->second;
    const auto type = sourceType(id);

    TypeId storage = Void;

    switch (type.kind) {
    case semantic::TypeKind::Bool: storage = I8; break;
    case semantic::TypeKind::I32:
    case semantic::TypeKind::U32:
    case semantic::TypeKind::ISize:
    case semantic::TypeKind::USize: storage = I32; break;
    case semantic::TypeKind::Reference:
    case semantic::TypeKind::Box: storage = Ptr; break;
    case semantic::TypeKind::Unit: storage = module.array(I8, 0); break;
    case semantic::TypeKind::Vec: {
        // Vec 分成 data, length, capacity 三个字段。在 IR 中 Vec<T> 都可以视作同一类型。
        for (size_t i = 0; i < module.types.size(); i++) if (module.types[i].name == "rx.vec") storage = i;
        if (storage == Void) storage = module.structure("rx.vec", {Ptr, I32, I32});
        break;
    }
    case semantic::TypeKind::Array: {
        auto element = storageLayout(type.element);
        storage = module.array(element.storage, type.length);
        break;
    }
    case semantic::TypeKind::Struct: {
        vector<TypeId> fields;
        for (const auto& field : semantic.structs.at(type.declaration).fields) {
            auto member = storageLayout(field.type);
            fields.push_back(member.storage);
        }
        storage = module.structure("rx.struct." + to_string(type.declaration), std::move(fields));
        break;
    }
    default: fail("unknown/never has no runtime layout");
    }
    const auto& ir_type = module.types.at(storage);
    StorageLayout result{storage, ir_type.size, ir_type.align};
    layouts.emplace(id, result);
    return result;
}

TypeId Lowerer::valueReprType(SourceTypeId type) {
    if (type == semantic::unit || type == semantic::never) return Void;
    if (type == semantic::boolean) return I1;
    return isAggregate(type) ? Ptr : storageLayout(type).storage;
}


}