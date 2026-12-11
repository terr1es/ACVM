//===--- SemaVariants.cpp - variant declarations and match ----------------===//
//
// A `variant` is a tagged union with the tag kept in step by the language rather than by
// the author:
//
//     variant Value { Int(int), Text(string), Nothing };
//
// What that declaration produces is an ordinary struct of two fields -- `tag` (an `int`)
// and `payload` (a union of the case payloads) -- plus a case table. Nothing downstream
// knows it is a variant: `sizeof`, copying, returning by value and aggregate `==` all work
// because it *is* a struct. The two things the case table buys are the parts a hand-written
// struct cannot have:
//
//   * construction writes the tag and the member together, so they cannot disagree;
//   * `match` is checked for exhaustive coverage, and a `case` binds the payload at the
//     type the case declared rather than the type of whichever member was written last.
//
// The tag values are the case indices, in declaration order. They are stable for a given
// declaration and are not part of the type's public contract -- nothing can read the tag
// except `match`.

#include "acvm/Common/Diagnostic.h"
#include "acvm/Sema/Sema.h"

#include <algorithm>
#include <set>

namespace acvm {

const VariantInfo* Sema::variantInfo(const Type* type) const {
    if (type == nullptr) {
        return nullptr;
    }
    const auto it = m_variants.find(type);
    return it == m_variants.end() ? nullptr : &it->second;
}

void Sema::declareVariant(Stmt& decl, Scope& global) {
    auto* type = const_cast<Type*>(decl.structType);
    if (type == nullptr) {
        return;
    }
    //  For a generic variant this is the instance, so the name is the mangled one
    //  (`Option<int32>`): the diagnostics below name the instantiation rather than
    //  the template the reader cannot see an error in, and the payload union built
    //  further down is named from it, which keeps two instantiations' unions apart
    //  in `TypeContext`.
    const std::string displayName = type->name.empty() ? decl.name : type->name;
    if (decl.variantCases.empty()) {
        m_diagnostics.error(decl.nameRange, "variant '" + displayName +
                                                "' has no cases; a variant needs at least one");
        return;
    }

    VariantInfo info;
    std::set<std::string> seen;
    std::uint32_t payloadSize = 0;
    std::uint32_t payloadAlign = 1;
    bool anyPayload = false;

    for (std::size_t i = 0; i < decl.variantCases.size(); ++i) {
        VariantCase& c = decl.variantCases[i];
        if (!seen.insert(c.name).second) {
            m_diagnostics.error(c.range, "duplicate case '" + c.name + "' in variant '" +
                                             displayName + "'");
            continue;
        }
        // The two field names belong to the representation. Letting a case take one of them
        // would make `v.payload` mean two things.
        if (c.name == "tag" || c.name == "payload") {
            m_diagnostics.error(c.range, "'" + c.name +
                                             "' cannot be a case name: it names part of a "
                                             "variant's representation");
            continue;
        }
        VariantCaseInfo resolved;
        resolved.name = c.name;
        resolved.tag = static_cast<std::int64_t>(i);
        if (c.type != nullptr) {
            const Type* payload = resolveTypeNode(*c.type, global);
            if (payload->isVoid()) {
                m_diagnostics.error(c.range, "case '" + c.name +
                                                 "' cannot carry 'void'; write the case without "
                                                 "parentheses for a case with no payload");
                payload = m_types.errorType();
            }
            resolved.payload = payload;
            c.resolvedType = payload;
            if (!payload->isError()) {
                ensureLayout(payload, c.range);
                payloadSize = std::max(payloadSize, payload->sizeBytes);
                payloadAlign = std::max(payloadAlign, payload->alignBytes);
                anyPayload = true;
            }
        }
        info.cases.push_back(std::move(resolved));
    }

    if (info.cases.empty()) {
        return;
    }

    // The payload is a union: every case starts at its offset 0, and the size is the largest.
    // With no payload at all it still needs a byte, because a zero-sized member would make
    // the variant's size depend on the tag field alone and `sizeof` would read as "no data".
    const std::string payloadName = displayName + ".payload";
    const Type* payloadType = m_types.createUnion(payloadName);
    auto* mutablePayload = const_cast<Type*>(payloadType);
    std::vector<FieldInfo> payloadFields;
    for (const VariantCaseInfo& c : info.cases) {
        if (c.payload != nullptr && !c.payload->isError()) {
            payloadFields.push_back(FieldInfo{c.name, c.payload, 0});
        }
    }
    mutablePayload->fields = std::move(payloadFields);
    mutablePayload->sizeBytes = anyPayload ? std::max<std::uint32_t>(payloadSize, 1) : 1;
    mutablePayload->alignBytes = anyPayload ? payloadAlign : 1;
    mutablePayload->layoutDone = true;
    mutablePayload->name = payloadName;
    info.payloadType = payloadType;

    // The variant itself: `int tag; payload p;`, laid out as any struct is.
    std::vector<FieldInfo> fields;
    fields.push_back(FieldInfo{"tag", m_types.intType(), 0});
    fields.push_back(FieldInfo{"payload", payloadType, 0});
    type->fields = std::move(fields);
    type->layoutDone = false;
    ensureLayout(type, decl.nameRange);
    info.tagOffset = type->fields[0].offset;
    info.payloadOffset = type->fields[1].offset;

    m_variants[type] = std::move(info);
}

/// Builds `Value.Int(3)` -- or reports why it cannot be built, or returns null when the name
/// is not a case at all (so the ordinary "no static method" message still applies).
const Type* Sema::checkVariantConstruction(Expr& expr, Expr& callee, const VariantInfo& variant,
                                           const Type* variantType,
                                           std::vector<ExprPtr>& args, Scope& scope, Flow& flow) {
    const auto it = std::find_if(variant.cases.begin(), variant.cases.end(),
                                 [&](const VariantCaseInfo& c) { return c.name == callee.text; });
    if (it == variant.cases.end()) {
        return nullptr;
    }
    const std::size_t index = static_cast<std::size_t>(it - variant.cases.begin());
    if (it->payload == nullptr) {
        if (args.size() != 1) {
            m_diagnostics.error(expr.range, "case '" + callee.text + "' of '" +
                                                variantType->describe() +
                                                "' carries no payload, so '" + callee.text +
                                                "()' takes no argument");
        }
        expr.kids.clear();
    } else {
        if (args.size() != 2) {
            m_diagnostics.error(expr.range, "case '" + callee.text + "' of '" +
                                                variantType->describe() +
                                                "' carries a payload, so it needs exactly one "
                                                "value: '" + callee.text + "(value)'");
            expr.type = m_types.errorType();
            return expr.type;
        }
        const Type* valueType = checkExpr(*args[1], scope, flow);
        if (!valueType->isError() && !it->payload->isError()) {
            const unsigned before = m_diagnostics.errorCount();
            adaptLiteral(*args[1], it->payload);
            const Type* effective = args[1]->type != nullptr ? args[1]->type : valueType;
            if (m_diagnostics.errorCount() == before && !effective->isError() &&
                !m_types.isAssignable(effective, it->payload)) {
                m_diagnostics.error(args[1]->range, "case '" + callee.text + "' carries '" +
                                                        it->payload->describe() + "', not '" +
                                                        effective->describe() + "'");
            }
        }
        ExprPtr payload = std::move(args[1]);
        expr.kids.clear();
        expr.kids.push_back(std::move(payload));
    }
    expr.kind = ExprKind::VariantCtor;
    expr.memberIndex = static_cast<int>(index);
    expr.isLValue = false;
    expr.type = variantType;
    return expr.type;
}

void Sema::checkMatch(Stmt& stmt, Scope& scope, Flow& flow) {
    const Type* subjectType = checkExpr(*stmt.cond, scope, flow);
    if (subjectType->isError()) {
        return;
    }
    const VariantInfo* info = variantInfo(subjectType);
    if (info == nullptr) {
        m_diagnostics.error(stmt.cond->range,
                            "'match' needs a variant, but this is '" + subjectType->describe() +
                                "'. Declare one with 'variant Name { Case(type), ... }', or use "
                                "'switch' for an ordinary value");
        return;
    }

    // A `match` reads the subject's tag, so the subject has to have been written.
    if (Symbol* root = lvalueRoot(*stmt.cond); root != nullptr) {
        checkValueReadable(*root, flow, stmt.cond->range);
    }

    std::vector<bool> covered(info->cases.size(), false);
    bool hasDefault = false;

    for (MatchArm& arm : stmt.matchArms) {
        Scope* armScope = &m_scopes.emplace_back(&scope);
        if (arm.isDefault) {
            hasDefault = true;
        } else {
            const auto it = std::find_if(info->cases.begin(), info->cases.end(),
                                         [&](const VariantCaseInfo& c) {
                                             return c.name == arm.caseName;
                                         });
            if (it == info->cases.end()) {
                m_diagnostics.error(arm.range, "'" + subjectType->describe() +
                                                   "' has no case named '" + arm.caseName + "'");
                arm.tagValue = -1;
            } else {
                const std::size_t index = static_cast<std::size_t>(it - info->cases.begin());
                if (covered[index]) {
                    m_diagnostics.error(arm.range,
                                        "case '" + arm.caseName + "' is already handled above");
                }
                covered[index] = true;
                arm.tagValue = it->tag;

                // The binding is the payload, at the type this case declared.
                if (!arm.binding.empty()) {
                    if (it->payload == nullptr) {
                        m_diagnostics.error(arm.bindingRange,
                                            "case '" + arm.caseName +
                                                "' carries no payload, so there is nothing to bind");
                    } else {
                        auto& symbol = m_symbols.emplace_back();
                        symbol.kind = Symbol::Kind::Local;
                        symbol.name = arm.binding;
                        symbol.type = it->payload;
                        symbol.isMutable = false;
                        symbol.loc = arm.bindingRange.begin;
                        arm.bindingSymbol = &symbol;
                        if (Symbol* existing = armScope->declare(&symbol)) {
                            m_diagnostics.error(arm.bindingRange,
                                                "redefinition of '" + arm.binding + "'");
                            m_diagnostics.note(existing->loc, "previous declaration is here");
                        }
                    }
                } else if (it->payload != nullptr) {
                    //  Legal but worth saying: the payload is reachable only through the
                    //  binding, so a case written without one is a case whose data cannot be
                    //  read at all.
                    m_diagnostics.warning(arm.range,
                                          "case '" + arm.caseName + "' carries a payload that "
                                          "this arm does not bind; write 'case " + arm.caseName +
                                              "(value):' to read it");
                }
            }
        }

        Flow armFlow = flow;
        if (arm.bindingSymbol != nullptr) {
            armFlow.assigned.insert(arm.bindingSymbol);
        }
        checkScopedList(arm.body, *armScope, armFlow);
    }

    if (!hasDefault) {
        for (std::size_t i = 0; i < covered.size(); ++i) {
            if (!covered[i]) {
                m_diagnostics.error(stmt.range,
                                    "this 'match' does not handle case '" + info->cases[i].name +
                                        "', and there is no 'default'; a match has to cover "
                                        "every case of '" + subjectType->describe() + "'");
                break;
            }
        }
    }
    if (stmt.matchArms.empty()) {
        m_diagnostics.error(stmt.range, "a 'match' needs at least one 'case'");
    }
}

} // namespace acvm
