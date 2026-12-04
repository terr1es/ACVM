//===--- SemaMethods.cpp - Methods declared inside a struct body --------===//
//
// A method is not a new kind of function. It is an ordinary function whose first
// parameter is the receiver and whose name is mangled to `Point.length`, so
// everything after this file -- overload resolution, literal adaptation,
// generics, IRGen, the calling convention -- sees a plain function and needs to
// know nothing about methods. That is the whole trick, and it is why adding
// methods cost no changes to IRGen or the VM.
//
// ── the receiver is written as a bare type ────────────────────────────────
//
//   function length(self):int              // by value: read-only view
//   function scale(ptr self, int by):void  // by pointer: may write
//
// There is no useful name to give it (the body always says `self`), so it is
// written without one, and the missing name is exactly what distinguishes a
// receiver from an ordinary parameter. Only the first parameter of a method may
// omit its name, so no existing function can be reinterpreted as a method.
//
// `ptr self` versus `self` is the whole mutability story: the value receiver is
// marked const, so `self.x = 1` is an error rather than a write to a copy that
// the caller never sees. Axiom has no `const` methods or reference qualifiers
// because it does not need them -- the parameter type already says it.
//
// ── static methods ────────────────────────────────────────────────────────
//
// A method with no receiver parameter is static: `Point.origin()` rather than
// `p.origin()`. This exists because Axiom has no constructors, and a library
// needs a conventional way to say "make one of these".

#include "acvm/Common/Diagnostic.h"
#include "acvm/Sema/Sema.h"

namespace acvm {

namespace {

/// The receiver is `self` or `ptr self`, and nothing else. Recognising it by
/// spelling rather than by any new keyword keeps `self` an ordinary identifier
/// everywhere else -- including in existing code, where it is used as a word in
/// comments and strings but never as a variable.
bool isSelfTypeNode(const TypeNode& node) {
    if (node.kind == TypeNode::Kind::Named) {
        return node.name == "self";
    }
    if (node.kind == TypeNode::Kind::Ptr && node.inner != nullptr) {
        return isSelfTypeNode(*node.inner);
    }
    return false;
}

/// True when the receiver is taken by pointer, i.e. `ptr self`.
bool isPtrSelfTypeNode(const TypeNode& node) {
    return node.kind == TypeNode::Kind::Ptr && node.inner != nullptr &&
           isSelfTypeNode(*node.inner);
}

bool isComparisonOperator(BinOp op) {
    return op == BinOp::Eq || op == BinOp::Ne || op == BinOp::Lt || op == BinOp::Le ||
           op == BinOp::Gt || op == BinOp::Ge;
}

} // namespace

/// The method name that spells each overloadable operator, or null when the operator is
/// not overloadable.
///
/// The spelling is the lowercase operator word rather than an `operator+` form: it is a
/// legal identifier, so nothing in the parser or the lexer has to change, and at the
/// definition site `function add(self, P other):P` reads as the sentence it is. `&&`, `||`
/// and `,` are absent on purpose -- the first two short-circuit, which a call cannot
/// reproduce, and the sequence operator is not defined by this language at all.
const char* operatorMethodName(BinOp op) {
    switch (op) {
    case BinOp::Add: return "add";
    case BinOp::Sub: return "sub";
    case BinOp::Mul: return "mul";
    case BinOp::Div: return "div";
    case BinOp::Mod: return "mod";
    case BinOp::BitAnd: return "band";
    case BinOp::BitOr: return "bor";
    case BinOp::BitXor: return "bxor";
    case BinOp::Shl: return "shl";
    case BinOp::Shr: return "shr";
    case BinOp::Eq: return "eq";
    case BinOp::Ne: return "ne";
    case BinOp::Lt: return "lt";
    case BinOp::Le: return "le";
    case BinOp::Gt: return "gt";
    case BinOp::Ge: return "ge";
    default: return nullptr;
    }
}

void Sema::declareMethods(Stmt& structDecl, Scope& scope) {
    const Type* owner = structDecl.structType;
    if (owner == nullptr) {
        return;
    }

    for (StmtPtr& methodPtr : structDecl.methods) {
        Stmt& decl = *methodPtr;
        const std::string sourceName = decl.name;

        if (decl.isForward) {
            m_diagnostics.error(decl.nameRange,
                                "method '" + sourceName +
                                    "' has no body; a method is compiled like any other function, "
                                    "so its body has to be available. If the type belongs to a "
                                    "native library, declare the struct in the matching .ax file "
                                    "(methods included) and let the .axd refer to 'ptr " +
                                    owner->describe() + "'");
            continue;
        }
        if (!decl.externalLibrary.empty()) {
            // The VM looks a native function up by its name, and the mangled name
            // contains a '.', which is not a valid C identifier. Rather than let
            // the link fail at run time with a symbol that could never exist, say
            // what to do instead.
            m_diagnostics.error(decl.nameRange,
                                "method '" + sourceName + "' cannot be implemented in library '" +
                                    decl.externalLibrary +
                                    "'; its symbol would have to be named '" + owner->describe() +
                                    "." + sourceName +
                                    "', which is not a valid C identifier. Write a free function "
                                    "declared in the library and call it from an Axiom method");
            continue;
        }
        if (decl.funcKind == FuncKind::Global) {
            m_diagnostics.error(decl.nameRange, "a method cannot be 'global'");
            continue;
        }
        if (decl.funcKind == FuncKind::Event || decl.funcKind == FuncKind::Process) {
            m_diagnostics.error(decl.nameRange,
                                "a method cannot be '" +
                                    std::string(decl.funcKind == FuncKind::Event ? "event"
                                                                                : "process") +
                                    "'; the scheduler resolves those by name before types exist");
            continue;
        }
        if (decl.typeParams.size() > 0) {
            // Generic methods would work -- the template is keyed by the mangled
            // name like any other generic -- but nothing exercises that yet, and
            // claiming support without a test is how a feature rots. Refuse
            // explicitly so it is obvious this is a gap, not a bug.
            m_diagnostics.error(decl.nameRange,
                                "a method cannot be generic yet; declare 'function " + sourceName +
                                    "<T>(...)' at file scope and take the receiver as a 'ptr " +
                                    owner->describe() + "' parameter");
            continue;
        }

        // Receiver validation. `isReceiver` is set by the parser when the first
        // parameter was written without a name.
        bool hasReceiver = false;
        bool receiverByPtr = false;
        if (!decl.params.empty() && decl.params[0].isReceiver) {
            TypeNode& receiverNode = *decl.params[0].type;
            if (!isSelfTypeNode(receiverNode)) {
                m_diagnostics.error(receiverNode.range,
                                    "the receiver of a method must be written as 'self' or "
                                    "'ptr self', found '" +
                                        receiverNode.spelling + "'");
                continue;
            }
            hasReceiver = true;
            receiverByPtr = isPtrSelfTypeNode(receiverNode);
        }
        // A parameter *named* `self` but written with a name is almost certainly
        // a receiver the author expected to be implicit.
        //
        // The signature is still declared afterwards, on purpose: suppressing the
        // function entirely would turn one mistake into "undefined method" at every
        // call site (spec §7.2 asks for no cascades), and the message above already
        // says what is wrong.
        for (std::size_t i = 0; i < decl.params.size(); ++i) {
            if (!decl.params[i].isReceiver && decl.params[i].name == "self") {
                m_diagnostics.error(decl.params[i].range,
                                    "the receiver is written as just 'self', without a name; write "
                                    "'function " + sourceName + "(self)' or 'function " +
                                        sourceName + "(ptr self)'");
                break;
            }
        }

        // Mangling: `Point.length`. A '.' cannot appear in an Axiom identifier, so
        // this can never collide with a name the user writes, and it reads well in
        // a diagnostic. `nameRange` is untouched, so error carets still land on
        // the method name in the source.
        decl.name = owner->describe() + "." + sourceName;

        // `self` resolves to the owner type while the signature is read. Only set
        // for the duration, so `self` stays undefined in free functions.
        const Type* savedReceiver = m_receiverType;
        m_receiverType = owner;
        const int index = declareFunctionSignature(decl, scope, /*topLevel=*/false);
        m_receiverType = savedReceiver;
        if (index < 0) {
            continue;
        }

        FuncInfo& info = m_functions[static_cast<std::size_t>(index)];
        info.ownerType = owner;
        info.hasReceiver = hasReceiver;
        info.receiverByPointer = receiverByPtr;

        if (hasReceiver) {
            // A value receiver is always const: a write through it would edit a
            // copy the caller never sees, which is the kind of bug that reads as
            // correct code. A pointer receiver keeps whatever the author wrote, so
            // `const ptr self` stays read-only instead of being silently loosened.
            if (!receiverByPtr) {
                decl.params[0].isConst = true;
                info.paramIsConst[0] = true;
            }
        }

        Symbol* symbol = scope.lookupLocal(decl.name);
        if (symbol == nullptr) {
            // declareFunctionSignature registers the symbol itself, so this only
            // happens if it bailed out after pushing the FuncInfo.
            continue;
        }
        m_methods[owner][sourceName] = symbol;
    }
}

/// Resolves `object.name(args)` and rewrites the expression into a plain call.
///
/// `objectIsType` selects the static form `Point.origin()`, where `objectType` is
/// the struct type named on the left. Otherwise `objectType` is the type of the
/// value (for `p.name()`) or of the pointee (for `p->name()`).
const Type* Sema::checkMethodCall(Expr& expr, Expr& callee, Scope& scope, Flow& flow,
                                  bool objectIsType, const Type* objectType) {
    const std::string& methodName = callee.text;

    const auto ownerIt = m_methods.find(objectType);
    if (ownerIt == m_methods.end()) {
        return nullptr;   // not a struct with methods
    }
    const auto symbolIt = ownerIt->second.find(methodName);
    if (symbolIt == ownerIt->second.end()) {
        return nullptr;   // struct has methods, but not this one
    }
    Symbol* symbol = symbolIt->second;

    // Every overload of one name must agree on the receiver kind, because the
    // receiver is built before an overload is chosen. Allowing `p.x()` to mean
    // "value receiver" for one overload and "pointer receiver" for another would
    // make the call depend on overload resolution that itself needs the receiver.
    bool wantReceiver = false;
    bool wantPtrReceiver = false;
    bool sawAny = false;
    for (const int index : symbol->overloads) {
        const FuncInfo& info = m_functions[static_cast<std::size_t>(index)];
        if (!sawAny) {
            wantReceiver = info.hasReceiver;
            wantPtrReceiver = info.receiverByPointer;
            sawAny = true;
            continue;
        }
        // The receiver is built before an overload is chosen, so every overload of
        // one name has to agree on its shape. Otherwise whether a call compiles
        // depends on which overload wins, which in turn depends on the receiver.
        if (info.hasReceiver != wantReceiver || info.receiverByPointer != wantPtrReceiver) {
            m_diagnostics.error(callee.range,
                                "the overloads of '" + methodName +
                                    "' disagree about their receiver; every overload of one name "
                                    "must be all methods with the same receiver form ('self' or "
                                    "'ptr self'), or all static functions");
            expr.type = m_types.errorType();
            return expr.type;
        }
    }

    if (objectIsType) {
        if (wantReceiver) {
            m_diagnostics.error(callee.range,
                                "'" + methodName + "' is a method of '" + objectType->describe() +
                                    "', so it needs an object: write 'object." + methodName +
                                    "(...)'; only a static method can be called on the type name");
            expr.type = m_types.errorType();
            return expr.type;
        }
        // `Point.origin(...)`: no receiver.
        auto calleeName = std::make_unique<Expr>(ExprKind::Name, callee.range);
        calleeName->text = symbol->name;
        calleeName->sym = symbol;
        expr.kids[0] = std::move(calleeName);
        const int chosen = resolveOverload(*symbol, expr.kids, scope, flow, expr.range);
        expr.funcIndex = chosen;
        // The call is what makes the body need to be legal for this instance.
        ensureDeferredBody(chosen);
        expr.type = chosen >= 0 ? m_functions[static_cast<std::size_t>(chosen)].ret
                                : m_types.errorType();
        return expr.type;
    }

    if (!wantReceiver) {
        m_diagnostics.error(callee.range,
                            "'" + methodName + "' is a static method of '" +
                                objectType->describe() + "'; call it on the type: '" +
                                objectType->describe() + "." + methodName + "(...)'");
        expr.type = m_types.errorType();
        return expr.type;
    }

    // Build the receiver argument. `callee.kind` says how the object was
    // written, which decides whether the object is already a pointer.
    const bool objectIsPointer = callee.kind == ExprKind::Arrow;
    ExprPtr receiver;
    if (objectIsPointer == wantPtrReceiver) {
        // `ptr self` with `p->m()`, or `self` with `v.m()`: pass the object as-is.
        receiver = std::move(callee.kids[0]);
    } else if (wantPtrReceiver) {
        // `ptr self` with `v.m()`: take the address, which needs a variable.
        Expr& object = *callee.kids[0];
        if (!object.isLValue) {
            m_diagnostics.error(callee.range,
                                "'" + methodName + "' takes 'ptr self', so it needs a variable it "
                                "can modify, but this is a temporary value");
            expr.type = m_types.errorType();
            return expr.type;
        }
        auto addr = std::make_unique<Expr>(ExprKind::Unary, object.range);
        addr->unop = UnOp::AddrOf;
        addr->kids.push_back(std::move(callee.kids[0]));
        addr->type = m_types.getPtr(objectType);
        receiver = std::move(addr);
    } else {
        // `self` with `p->m()`: dereference to get a value receiver.
        auto deref = std::make_unique<Expr>(ExprKind::Unary, callee.kids[0]->range);
        deref->unop = UnOp::Deref;
        deref->kids.push_back(std::move(callee.kids[0]));
        deref->type = objectType;
        receiver = std::move(deref);
    }

    // Rewrite `obj.m(args)` as `Point.m(obj, args)`. The receiver's type is
    // supplied so the overload set can be resolved without checking the receiver
    // expression a second time.
    const Type* receiverType = receiver->type;
    auto calleeName = std::make_unique<Expr>(ExprKind::Name, callee.range);
    calleeName->text = symbol->name;
    calleeName->sym = symbol;
    expr.kids[0] = std::move(calleeName);
    expr.kids.insert(expr.kids.begin() + 1, std::move(receiver));

    std::vector<const Type*> known(expr.kids.size(), nullptr);
    known[1] = receiverType;

    const int chosen = resolveOverload(*symbol, expr.kids, scope, flow, expr.range, &known);
    expr.funcIndex = chosen;
    // See the static path: the body becomes checkable only now that a call has
    // picked concrete type arguments.
    ensureDeferredBody(chosen);
    expr.type =
        chosen >= 0 ? m_functions[static_cast<std::size_t>(chosen)].ret : m_types.errorType();
    return expr.type;
}

const Type* Sema::checkOperatorOverload(Expr& expr, const Type* lhsType, const Type* rhsType,
                                        Scope& scope, Flow& flow) {
    // The method name, if this operator has one.
    const char* methodName = operatorMethodName(expr.binop);
    if (methodName == nullptr || lhsType == nullptr || rhsType == nullptr) {
        return nullptr;
    }
    // Only a named type can own a method. A pointer, an array, a scalar and a string have
    // no method table, and the built-in rules are the right answer for all of them.
    if (lhsType->kind != TypeKind::Struct && lhsType->kind != TypeKind::Union) {
        return nullptr;
    }
    const auto ownerIt = m_methods.find(lhsType);
    if (ownerIt == m_methods.end()) {
        return nullptr;
    }
    const auto symbolIt = ownerIt->second.find(methodName);
    if (symbolIt == ownerIt->second.end()) {
        return nullptr;
    }
    Symbol* symbol = symbolIt->second;
    if (symbol == nullptr) {
        return nullptr;
    }

    // Pick the overload: receiver plus exactly one argument the right operand can be
    // assigned to. A method of another arity is not this operator, so it is left alone
    // rather than reported -- `P.mul(int by)` and `P.mul(int, int)` can coexist.
    int chosen = -1;
    for (const int index : symbol->overloads) {
        const FuncInfo& info = m_functions[static_cast<std::size_t>(index)];
        if (!info.hasReceiver || info.params.size() != 2) {
            continue;
        }
        if (!m_types.isAssignable(rhsType, info.params[1])) {
            //  A literal on the right adopts the parameter's type, the same rule the
            //  built-in operators follow: `p * 2` should not require `2 as int8` just
            //  because `mul` says `int8`.
            if (!isLiteralExpr(*expr.kids[1]) || info.params[1] == nullptr ||
                !info.params[1]->isNumeric()) {
                continue;
            }
            if (!adaptLiteral(*expr.kids[1], info.params[1])) {
                continue;
            }
        }
        if (chosen >= 0) {
            m_diagnostics.error(expr.range,
                                "operator '" + std::string(binOpName(expr.binop)) +
                                    "' is ambiguous for '" + lhsType->describe() +
                                    "': more than one overload of '" + methodName +
                                    "' accepts the right operand");
            expr.type = m_types.errorType();
            return expr.type;
        }
        chosen = index;
    }
    if (chosen < 0) {
        // No overload fits. Fall through: the built-in diagnostics name the real problem
        // ("cannot compare 'P' with 'int'") and are better than anything this can say
        // without knowing what the author meant.
        return nullptr;
    }

    const FuncInfo& info = m_functions[static_cast<std::size_t>(chosen)];
    // A comparison has to yield a bool, because that is what the operator means: `if (a < b)`
    // requires it, and `a < b` stored in a bool would silently narrow otherwise. Arithmetic
    // is free to return anything the author wants.
    if (isComparisonOperator(expr.binop) &&
        (info.ret == nullptr || info.ret->kind != TypeKind::Bool)) {
        m_diagnostics.error(expr.range,
                            "'" + std::string(methodName) + "' overloads operator '" +
                                std::string(binOpName(expr.binop)) +
                                "', so it must return 'bool', but it returns '" +
                                (info.ret != nullptr ? info.ret->describe() : std::string("void")) +
                                "'");
        expr.type = m_types.errorType();
        return expr.type;
    }

    // Build the receiver, the same way `obj.m(...)` does: a pointer receiver needs an
    // addressable object, a value receiver takes a copy.
    ExprPtr receiver;
    if (info.receiverByPointer) {
        if (!expr.kids[0]->isLValue) {
            m_diagnostics.error(expr.range,
                                "'" + std::string(methodName) + "' takes 'ptr self', so the left "
                                "operand must be a variable, not a temporary value");
            expr.type = m_types.errorType();
            return expr.type;
        }
        auto address = std::make_unique<Expr>(ExprKind::Unary, expr.kids[0]->range);
        address->unop = UnOp::AddrOf;
        address->kids.push_back(std::move(expr.kids[0]));
        address->type = m_types.getPtr(lhsType);
        address->isLValue = false;
        receiver = std::move(address);
    } else {
        receiver = std::move(expr.kids[0]);
    }

    // Rewrite `a op b` as `T.op(a, b)`, which is exactly the shape `obj.op(b)` produces.
    ExprPtr argument = std::move(expr.kids[1]);
    auto calleeName = std::make_unique<Expr>(ExprKind::Name, expr.range);
    calleeName->text = symbol->name;
    calleeName->sym = symbol;
    expr.kids.clear();
    expr.kids.push_back(std::move(calleeName));
    expr.kids.push_back(std::move(receiver));
    expr.kids.push_back(std::move(argument));
    expr.kind = ExprKind::Call;
    expr.funcIndex = chosen;
    expr.type = info.ret;
    // A call is never an lvalue, and the reinterpretation matters: `a + b` was an rvalue
    // before this rewrite and has to stay one.
    expr.isLValue = false;
    ensureDeferredBody(chosen);
    //  The arguments were already checked as part of this expression; nothing is re-read,
    //  so `flow` is untouched except by the receiver's address-of, which cannot fail.
    (void)scope;
    (void)flow;
    return expr.type;
}

} // namespace acvm
