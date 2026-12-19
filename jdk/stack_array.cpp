#include "jdk/stack_array.h"
#include "jdk/jms_lang.h"
#include "common/jms_core.h"

#include <set>

namespace jms {
namespace {

// Walk an expression; every occurrence of `name` must be in a legal position:
// the BASE of an Index read or the sole argument of free(). The subscript and
// all other subexpressions are walked normally, so `a[i+1]` still checks `i`.
bool expr_ok(const Expr& e, const std::string& name);

bool is_free_call(const Expr& e) {
    return e.kind == ExprKind::Call && e.dispatch_seq < 0 &&
           (e.name == "free" || e.name == "$Core::mpit::free");
}

bool expr_ok(const Expr& e, const std::string& name) {
    switch (e.kind) {
        case ExprKind::Var:
            return e.name != name; // a bare `a` (not indexed / not freed) escapes
        case ExprKind::Index:
            // Legal read: base == name. Still validate the subscript.
            if (!(e.a && e.a->kind == ExprKind::Var && e.a->name == name))
                return false;
            return e.b && expr_ok(*e.b, name);
        case ExprKind::Call:
            if (is_free_call(e)) {
                if (e.args.size() != 1) return false;
                if (!(e.args[0] && e.args[0]->kind == ExprKind::Var &&
                      e.args[0]->name == name)) return false;
                return true;
            }
            // Any OTHER call is an escape: check ALL arguments (skip none).
            // Using skip=0 here silently let `$Core::GC::track(a)` through and
            // miscompiled lang_gc (a was lowered to a stack array while the GC
            // still operated on the pool handle).
            for (const auto& arg : e.args)
                if (arg && !expr_ok(*arg, name)) return false;
            return e.a ? expr_ok(*e.a, name) : true;
        case ExprKind::Unary: case ExprKind::Binary:
            return (!e.a || expr_ok(*e.a, name)) &&
                   (!e.b || expr_ok(*e.b, name));
        case ExprKind::Member: case ExprKind::MethodCall:
            // If the object is exactly `a`, it escapes; otherwise walk it.
            if (e.a && e.a->kind == ExprKind::Var && e.a->name == name)
                return false;
            if (e.a && !expr_ok(*e.a, name)) return false;
            for (const auto& arg : e.args)
                if (arg && !expr_ok(*arg, name)) return false;
            return true;
        case ExprKind::New:
            for (const auto& arg : e.args)
                if (arg && !expr_ok(*arg, name)) return false;
            return true;
        case ExprKind::Lambda:
            // A lambda capturing `a` escapes it. The lowered body is a hidden
            // function and cannot see the stack area.
            for (const auto& c : e.caps) if (c == name) return false;
            return true; // body is a separate JFunc; analysed on its own
        case ExprKind::ArrayLit:
            for (const auto& el : e.args)
                if (el && !expr_ok(*el, name)) return false;
            return true;
        case ExprKind::StrLit: case ExprKind::StrInterp: case ExprKind::IntLit:
        case ExprKind::BoolLit: case ExprKind::F64Lit: case ExprKind::F32Lit:
        case ExprKind::FullLit:
            return true;
        default:
            return false;
    }
}

// Walk a statement tree; every use of `name` must be legal.
bool stmt_ok(const Stmt& s, const std::string& name);

bool stmts_ok(const std::vector<StmtPtr>& body, const std::string& name) {
    for (const auto& s : body) if (!stmt_ok(*s, name)) return false;
    return true;
}

bool stmt_ok(const Stmt& s, const std::string& name) {
    switch (s.kind) {
        case StmtKind::VarDecl:
            // A shadowing redeclaration of `name` is a different variable.
            if (s.name == name) return true;
            return s.expr ? expr_ok(*s.expr, name) : true;
        case StmtKind::Assign:
            if (s.name == name) return false; // reassigning the handle escapes
            return s.expr ? expr_ok(*s.expr, name) : true;
        case StmtKind::IndexAssign:
            // Legal write: base == name. Value must not reference `a`.
            if (s.name != name) return false;
            return s.expr ? expr_ok(*s.expr, name) : true;
        case StmtKind::Return:
            if (s.expr && !expr_ok(*s.expr, name)) return false;
            return true;
        case StmtKind::ExprStmt: case StmtKind::Cout: case StmtKind::Read:
            return s.expr ? expr_ok(*s.expr, name) : true;
        case StmtKind::If:
            return (s.expr ? expr_ok(*s.expr, name) : true) &&
                   stmts_ok(s.body, name) && stmts_ok(s.else_body, name);
        case StmtKind::While:
            return (s.expr ? expr_ok(*s.expr, name) : true) &&
                   stmts_ok(s.body, name);
        case StmtKind::For: case StmtKind::ForEach:
            return (s.init ? stmt_ok(*s.init, name) : true) &&
                   (s.expr ? expr_ok(*s.expr, name) : true) &&
                   (s.update ? stmt_ok(*s.update, name) : true) &&
                   stmts_ok(s.body, name);
        case StmtKind::Block: case StmtKind::Try:
            return stmts_ok(s.body, name);
        case StmtKind::Switch:
            return (s.expr ? expr_ok(*s.expr, name) : true) &&
                   stmts_ok(s.body, name);
        case StmtKind::Again: case StmtKind::Break: case StmtKind::Continue:
        case StmtKind::ChangeLoad: case StmtKind::MemberAssign:
            return true;
        default:
            return false;
    }
}

// A function participating in a side-effect mechanism must not be lowered.
bool eligible_function(const JFunc& f) {
    if (f.change != JChangeKind::None) return false;
    if (f.contract.seq >= 0 || !f.contract.v2_root.empty() ||
        !f.contract.ret_type.empty()) return false;
    if (f.is_logic || !f.owner.empty()) return false; // template member
    if (f.body_ref) return false;
    if (!f.caps_from_env.empty()) return false;
    if (f.has_hook) return false;
    // Scan for try/again/foreach/switch/lambda — mechanisms whose rollback or
    // hidden calls could observe the handle or move execution across frames.
    std::vector<const Stmt*> stack;
    for (const auto& s : f.body) stack.push_back(s.get());
    while (!stack.empty()) {
        const Stmt* s = stack.back(); stack.pop_back();
        switch (s->kind) {
            case StmtKind::Try: case StmtKind::Again: case StmtKind::ForEach:
            case StmtKind::Switch:
                return false;
            default: break;
        }
        for (const auto& c : s->body) stack.push_back(c.get());
        for (const auto& c : s->else_body) stack.push_back(c.get());
        if (s->init) stack.push_back(s->init.get());
        if (s->update) stack.push_back(s->update.get());
    }
    return true;
}

// Collect `valt name = alloc(<literal>)` candidates.
void collect(const Stmt& s, std::map<std::string, int64_t>& out) {
    if (s.kind == StmtKind::VarDecl && s.expr &&
        s.expr->kind == ExprKind::Call && s.expr->dispatch_seq < 0 &&
        (s.expr->name == "alloc" || s.expr->name == "$Core::mpit::alloc") &&
        s.expr->args.size() == 1 &&
        s.expr->args[0]->kind == ExprKind::IntLit &&
        s.expr->args[0]->ival > 0) {
        out[s.name] = s.expr->args[0]->ival * 8;
    }
    for (const auto& c : s.body) collect(*c, out);
    for (const auto& c : s.else_body) collect(*c, out);
    if (s.init) collect(*s.init, out);
}

// `v = something % N` (N>0) makes v provably in [0,N). The DEFINED variable
// is the Stmt's name (captured by the Stmt overload below), not the operand
// of the modulo expression.
bool is_mod_by(const Expr& e, int64_t N) {
    return e.kind == ExprKind::Binary && e.op == "%" && e.b &&
           e.b->kind == ExprKind::IntLit && e.b->ival == N;
}
// Recognise `while (i < N) { ...; i = i + 1; ... }` (or <=) as an induction
// variable provably in [0, N). Handles the array-init loop in sparse.
bool is_induction_bound(const Stmt& s, int64_t N, std::set<std::string>& out) {
    if (s.kind != StmtKind::While || !s.expr ||
        s.expr->kind != ExprKind::Binary) return false;
    const Expr& c = *s.expr;
    const std::string* var = nullptr;
    int64_t bound = 0;
    if ((c.op == "<" || c.op == "<=") && c.a && c.a->kind == ExprKind::Var &&
        c.b && c.b->kind == ExprKind::IntLit) {
        var = &c.a->name; bound = c.b->ival;
        if (c.op == "<=") bound += 1;
    }
    if (!var || bound != N) return false;
    // Body must contain `i = i + 1` (or `i = 1 + i`).
    bool incremented = false;
    for (const auto& b : s.body) {
        if (b->kind != StmtKind::Assign || b->name != *var || !b->expr) continue;
        const Expr& e = *b->expr;
        if (e.kind == ExprKind::Binary && e.op == "+" && e.a && e.b &&
            e.a->kind == ExprKind::Var && e.a->name == *var &&
            e.b->kind == ExprKind::IntLit && e.b->ival == 1)
            incremented = true;
    }
    if (incremented) out.insert(*var);
    return incremented;
}

void collect_bounded(const Stmt& s, int64_t N, std::set<std::string>& out) {
    if (s.kind == StmtKind::While) is_induction_bound(s, N, out);
    if ((s.kind == StmtKind::VarDecl || s.kind == StmtKind::Assign) &&
        s.expr && is_mod_by(*s.expr, N))
        out.insert(s.name);
    if (s.init) collect_bounded(*s.init, N, out);
    if (s.update) collect_bounded(*s.update, N, out);
    for (const auto& c : s.body) collect_bounded(*c, N, out);
    for (const auto& c : s.else_body) collect_bounded(*c, N, out);
}

// Verify every subscript of `name` is provably in range: a constant in [0,N)
// or a variable known to be `x = ... % N`. This is the "compile-time proof"
// that lets the fast path drop the per-access bounds check.
bool subscripts_bounded(const Expr& e, const std::string& name, int64_t N,
                        const std::set<std::string>& bounded);
bool stmts_bounded(const std::vector<StmtPtr>& body, const std::string& name,
                   int64_t N, const std::set<std::string>& bounded) {
    for (const auto& s : body) {
        if (s->kind == StmtKind::IndexAssign && s->name == name && s->index) {
            const Expr& ix = *s->index;
            if (ix.kind == ExprKind::IntLit) {
                if (ix.ival < 0 || ix.ival >= N) return false;
            } else if (ix.kind == ExprKind::Var) {
                if (!bounded.count(ix.name)) return false;
            } else return false;
        }
        if (s->expr && !subscripts_bounded(*s->expr, name, N, bounded)) return false;
        if (s->index && !subscripts_bounded(*s->index, name, N, bounded)) return false;
        if (s->init) {
            if (s->init->expr && !subscripts_bounded(*s->init->expr, name, N, bounded)) return false;
            if (s->init->index && !subscripts_bounded(*s->init->index, name, N, bounded)) return false;
        }
        if (s->update) {
            if (s->update->expr && !subscripts_bounded(*s->update->expr, name, N, bounded)) return false;
            if (s->update->index && !subscripts_bounded(*s->update->index, name, N, bounded)) return false;
        }
        if (!stmts_bounded(s->body, name, N, bounded)) return false;
        if (!stmts_bounded(s->else_body, name, N, bounded)) return false;
    }
    return true;
}
bool subscripts_bounded(const Expr& e, const std::string& name, int64_t N,
                        const std::set<std::string>& bounded) {
    if (e.kind == ExprKind::Index && e.a && e.a->kind == ExprKind::Var &&
        e.a->name == name && e.b) {
        const Expr& ix = *e.b;
        if (ix.kind == ExprKind::IntLit) {
            if (ix.ival < 0 || ix.ival >= N) return false;
        } else if (ix.kind == ExprKind::Var) {
            if (!bounded.count(ix.name)) return false;
        } else return false;
    }
    for (const auto& arg : e.args)
        if (arg && !subscripts_bounded(*arg, name, N, bounded)) return false;
    if (e.a && !subscripts_bounded(*e.a, name, N, bounded)) return false;
    if (e.b && !subscripts_bounded(*e.b, name, N, bounded)) return false;
    return true;
}

} // namespace

void find_stack_arrays(const JFunc& f, std::map<std::string, int64_t>& out) {
    out.clear();
    if (std::getenv("JMS_NO_STACK_ARRAY")) return;
    if (!eligible_function(f)) return;

    std::map<std::string, int64_t> cand;
    for (const auto& s : f.body) collect(*s, cand);
    for (const auto& kv : cand) {
        if (!stmts_ok(f.body, kv.first)) continue;
        const int64_t N = kv.second / 8;   // element count
        std::set<std::string> bounded;
        for (const auto& s : f.body) collect_bounded(*s, N, bounded);
        if (!stmts_bounded(f.body, kv.first, N, bounded)) continue;
        out[kv.first] = kv.second;
    }
}

} // namespace jms
