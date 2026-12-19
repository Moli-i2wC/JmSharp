#include "jdk/recur_opt.h"

#include <memory>
#include <string>

namespace jms {
namespace {

using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;

ExprPtr mkint(int64_t v, size_t line) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::IntLit;
    e->ival = v;
    e->line = line;
    return e;
}
ExprPtr mkvar(const std::string& n, size_t line) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Var;
    e->name = n;
    e->line = line;
    return e;
}
ExprPtr mkbinary(const std::string& op, ExprPtr a, ExprPtr b, size_t line) {
    auto e = std::make_unique<Expr>();
    e->kind = ExprKind::Binary;
    e->op = op;
    e->a = std::move(a);
    e->b = std::move(b);
    e->line = line;
    return e;
}
StmtPtr mkdecl(const std::string& n, ExprPtr init, size_t line) {
    auto s = std::make_unique<Stmt>();
    s->kind = StmtKind::VarDecl;
    s->name = n;
    s->declared = JType::Int;
    s->expr = std::move(init);
    s->line = line;
    return s;
}
StmtPtr mkassign(const std::string& n, ExprPtr v, size_t line) {
    auto s = std::make_unique<Stmt>();
    s->kind = StmtKind::Assign;
    s->name = n;
    s->expr = std::move(v);
    s->line = line;
    return s;
}
StmtPtr mkret(ExprPtr v, size_t line) {
    auto s = std::make_unique<Stmt>();
    s->kind = StmtKind::Return;
    s->expr = std::move(v);
    s->line = line;
    return s;
}
StmtPtr mkwhile(ExprPtr cond, std::vector<StmtPtr> body, size_t line) {
    auto s = std::make_unique<Stmt>();
    s->kind = StmtKind::While;
    s->expr = std::move(cond);
    s->body = std::move(body);
    s->line = line;
    return s;
}
StmtPtr mkif(ExprPtr cond, std::vector<StmtPtr> then_b,
             std::vector<StmtPtr> else_b, size_t line) {
    auto s = std::make_unique<Stmt>();
    s->kind = StmtKind::If;
    s->expr = std::move(cond);
    s->body = std::move(then_b);
    s->else_body = std::move(else_b);
    s->line = line;
    return s;
}

// Match `Binary("-", Var(n), IntLit(k))` for constant k.
bool is_n_minus(const Expr* e, const std::string& n, int64_t* k) {
    if (!e || e->kind != ExprKind::Binary || e->op != "-") return false;
    if (!e->a || e->a->kind != ExprKind::Var || e->a->name != n) return false;
    if (!e->b || e->b->kind != ExprKind::IntLit) return false;
    *k = e->b->ival;
    return true;
}

// Internal temporaries introduced by rewrite(). The pattern check rejects a
// parameter whose name collides with any of these, so the sliding-window
// locals can never shadow the argument.
static const char* kTemps[] = {"__jms_a", "__jms_b", "__jms_i", "__jms_t"};

bool is_self_call(const Expr* e, const std::string& fn,
                  const std::string& n, int64_t want_k) {
    if (!e || e->kind != ExprKind::Call || e->name != fn) return false;
    if (e->dispatch_seq >= 0) return false;     // f[tag](...) is a dispatch, not self-call
    if (e->args.size() != 1) return false;
    int64_t k = 0;
    return is_n_minus(e->args[0].get(), n, &k) && k == want_k;
}

// Strict pattern for the naive binary Fibonacci recurrence:
//   int f(int n) {
//     if (n < 2) { return n; }     (also n <= 1)
//     return f(n-1) + f(n-2);
//   }
bool is_fib_like(const JFunc& f) {
    // Only a plain, ordinary function is eligible. Every JFunc that participates
    // in a special mechanism is excluded: a rewrite would change dispatch,
    // hook, or contract-visible behaviour that is not in the AST body.
    if (f.ret != JType::Int) return false;
    if (f.change != JChangeKind::None) return false;
    if (f.contract.seq >= 0 || !f.contract.v2_root.empty() ||
        !f.contract.ret_type.empty()) return false;
    if (f.is_entry || f.is_logic || f.has_hook) return false;
    if (!f.owner.empty() || !f.ret_name.empty()) return false;  // template member
    if (f.params.size() != 1 || f.params[0].type != JType::Int) return false;
    if (f.body_ref) return false;              // never rewrite a shared lambda body
    if (!f.caps_from_env.empty()) return false;
    const auto& body = f.body;
    if (body.size() != 2) return false;
    const std::string& n = f.params[0].name;
    // The generated locals must not shadow the parameter.
    for (const char* t : kTemps) if (n == t) return false;

    // body[0]: if (n < 2 or n <= 1) return n;  with NO else branch.
    const Stmt& s0 = *body[0];
    if (s0.kind != StmtKind::If || s0.body.size() != 1) return false;
    if (!s0.else_body.empty()) return false;   // else would be silently dropped
    if (!s0.expr || s0.expr->kind != ExprKind::Binary) return false;
    const std::string& cop = s0.expr->op;
    if (cop != "<" && cop != "<=") return false;
    if (!s0.expr->a || s0.expr->a->kind != ExprKind::Var ||
        s0.expr->a->name != n) return false;
    if (!s0.expr->b || s0.expr->b->kind != ExprKind::IntLit) return false;
    const int64_t bound = s0.expr->b->ival;
    if ((cop == "<"  && bound != 2) ||
        (cop == "<=" && bound != 1)) return false;
    const Stmt& ret = *s0.body[0];
    if (ret.kind != StmtKind::Return || !ret.expr ||
        ret.expr->kind != ExprKind::Var || ret.expr->name != n) return false;

    // body[1]: return f(n-1) + f(n-2);  (operand order may swap)
    const Stmt& s1 = *body[1];
    if (s1.kind != StmtKind::Return || !s1.expr ||
        s1.expr->kind != ExprKind::Binary || s1.expr->op != "+") return false;
    Expr* p = s1.expr->a.get();
    Expr* q = s1.expr->b.get();
    bool ok = (is_self_call(p, f.name, n, 1) && is_self_call(q, f.name, n, 2)) ||
              (is_self_call(p, f.name, n, 2) && is_self_call(q, f.name, n, 1));
    if (!ok) return false;
    // No captures / change / contract: a plain recursive function.
    if (!f.caps_from_env.empty()) return false;
    return true;
}

// Build the sliding-window loop:
//   int a=0, b=1, i=2;
//   while (i <= n) { int t=a+b; a=b; b=t; i=i+1; }
//   if (n < 2) return n; else return b;
void rewrite(JFunc& f, size_t line) {
    const std::string& n = f.params[0].name;
    std::vector<StmtPtr> body;
    body.push_back(mkdecl("__jms_a", mkint(0, line), line));
    body.push_back(mkdecl("__jms_b", mkint(1, line), line));
    body.push_back(mkdecl("__jms_i", mkint(2, line), line));

    std::vector<StmtPtr> loop_body;
    loop_body.push_back(mkdecl("__jms_t",
        mkbinary("+", mkvar("__jms_a", line), mkvar("__jms_b", line), line), line));
    loop_body.push_back(mkassign("__jms_a", mkvar("__jms_b", line), line));
    loop_body.push_back(mkassign("__jms_b", mkvar("__jms_t", line), line));
    loop_body.push_back(mkassign("__jms_i",
        mkbinary("+", mkvar("__jms_i", line), mkint(1, line), line), line));
    ExprPtr cond = mkbinary("<=", mkvar("__jms_i", line), mkvar(n, line), line);
    body.push_back(mkwhile(std::move(cond), std::move(loop_body), line));

    ExprPtr base_cond = mkbinary("<", mkvar(n, line), mkint(2, line), line);
    std::vector<StmtPtr> then_b, else_b;
    then_b.push_back(mkret(mkvar(n, line), line));
    else_b.push_back(mkret(mkvar("__jms_b", line), line));
    body.push_back(mkif(std::move(base_cond), std::move(then_b),
                        std::move(else_b), line));

    // Replace `body` in place. Do NOT use body_ref: that field is reserved for
    // lambda bodies shared across source positions, and other passes may treat
    // body_ref != nullptr as "this is a lifted lambda". Keeping body_ref null
    // keeps the rewritten function an ordinary function for every consumer.
    f.body = std::move(body);
}

} // namespace

int rewrite_linear_recurrence(JModule& module) {
    if (std::getenv("JMS_NO_RECUR_OPT")) return 0;
    int count = 0;
    for (auto& f : module.funcs) {
        if (!is_fib_like(f)) continue;
        // is_fib_like guarantees body_ref is null and body has 2 statements.
        size_t line = !f.body.empty() ? f.body.front()->line : f.line;
        rewrite(f, line);
        ++count;
    }
    return count;
}

} // namespace jms
