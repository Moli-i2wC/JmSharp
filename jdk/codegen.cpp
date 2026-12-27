#include "jdk/superalloc.h"
#include "jdk/recur_opt.h"
#include "jdk/stack_array.h"
#include "jdk/range_opt.h"
#include "jdk/jms_lang.h"

#include "jdk/diag.h"
#include "common/classfile.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstdlib>

#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <cstring>
#include <cctype>
#include <map>
#include <utility>

namespace jms {
namespace {

// Whitepaper 2.7: C = 8 is the public register budget (the lower bound of
// usable GPRs across all backends). The compiler keeps at most C values
// resident in slots 0..7 and inserts EXPLICIT IR_SPILL / IR_RELOAD for
// everything else. r0..r7 carry call arguments only while a CALL is being
// marshalled; on function entry they are parked in frame slots and then
// become the expression window. No implicit spill machinery, and nothing is
// deferred to load time: the loader only maps slots through phys_of_slot.
constexpr int TEMP_BASE  = 0;
// The variable holder lives at the TOP of the register file. On x86-64 ten
// slots have a GPR (0..9), so 9 is the last one; a descriptor with fewer
// resident slots spills these to the frame area -- same IR, same semantics,
// slower code.
// The variable holder is slots [kHolderBase, kHolderTop): above the C = 8
// call/expression window, so a CALL (args in r0..r(n-1)) can never overwrite a
// variable, and a variable can never overwrite a temporary.
constexpr uint32_t kHolderBase = PUBLIC_REG_BUDGET;   // 8
constexpr uint32_t kHolderTop  = 10;                  // slots 8 and 9
constexpr int MAX_PARAMS = PUBLIC_REG_BUDGET;
constexpr int REG_BUDGET = PUBLIC_REG_BUDGET;

// Compile-time peephole pass (defined further below): folds `MOV_IMM` +
// `MOV_REG` into a single constant load. Declared here because the function
// body is emitted before the pass's definition.
void peephole_moves(std::vector<IRInst>& code);

struct Val {
    int reg = 0;
    JType type = JType::Error;
    std::string cls;      // record class, when type is an object handle
    // Two-arg form covers the pervasive `return {reg, type}` sites; without
    // it each one trips -Wmissing-field-initializers for `cls`.
    Val() = default;
    Val(int r, JType t) : reg(r), type(t) {}
    Val(int r, JType t, std::string c) : reg(r), type(t), cls(std::move(c)) {}
};
// A local lives either in a REGISTER SLOT (the variable holder: slots handed
// out from the top of the register file) or, when that window is exhausted, in
// a frame slot (the 2.7 fallback). `frame` says which.
struct VarInfo {
    JType    type = JType::Int;
    std::string cls;          // record class when type == Obj
    uint32_t slot = 0;
    bool     frame = false;
    size_t   array_len = 0;   // `int[3] a` -- 0 for a scalar
    // `type[]` / `type ts[2]`: descriptors, no storage. The list lives here and
    // in the specialisation key, never in a register or a pool block.
    bool     is_typelist = false;
    bool     is_const_ref = false;   // `const T&`: read-only alias in this body
    bool     addressed = false;      // `&x` taken: lives in the stack area
    int64_t  addr_disp = 0;          // byte displacement in stack_area_
    bool     ref_captured = false;   // `&x` lambda capture: read/write via pointer
    uint32_t ref_slot = 0;           // frame slot holding the stack pointer
    std::vector<std::string> tlist;
};
struct FuncSig {
    uint32_t index = 0;
    JType ret = JType::Void;
    std::vector<JType> params;
    // Indices of `type[]` parameters. They are compile-time only, so a call
    // site specialises the callee and the runtime signature drops them.
    std::vector<uint8_t> tlist_params;
    bool is_extern = false;        // #extern: lowers to IR_FFI_CALL (10.1)
    // E4: parameter list exceeds the 7-word direct window; extra words are
    // passed in a pool block whose handle arrives in r7.
    bool packed_params = false;
    bool is_import = false;        // $import: defined in another module
    uint32_t ffi_sym_index = 0;
};
struct Label { int target = -1; };
struct Fixup { uint32_t inst_index = 0; size_t label = 0; };

uint8_t R(int i) { return reg_code(REG_ARITH, static_cast<uint8_t>(i)); }
// E5: single convention for IR_STORE's two operand layouts -- static offset
// keeps the value in src2, dynamic offset (imm=-1) moves it to dst. Always
// build STORE through these helpers so the two encodings cannot be confused.
IRInst store_imm(int handle, int value, int64_t off) {
    return make_inst(IR_STORE, 0, R(handle), R(value), off);
}
IRInst store_dyn(int handle, int value, int offreg) {
    return make_inst(IR_STORE, R(value), R(handle), R(offreg), -1);
}

class Codegen {
public:
    explicit Codegen(const JModule& m, bool wide = false)
        : m_(m), wide_(wide) {}

    static bool expr_uses_env(const Expr& e) {
        if (e.kind == ExprKind::Call && e.name.rfind("$Core::env::", 0) == 0)
            return true;
        if (e.a && expr_uses_env(*e.a)) return true;
        if (e.b && expr_uses_env(*e.b)) return true;
        for (const auto& a : e.args) if (a && expr_uses_env(*a)) return true;
        return false;
    }
    static bool stmts_uses_env(const std::vector<StmtPtr>& ss) {
        for (const auto& s : ss) {
            if (!s) continue;
            if (s->expr && expr_uses_env(*s->expr)) return true;
            if (s->index && expr_uses_env(*s->index)) return true;
            if (s->update && s->update->expr && expr_uses_env(*s->update->expr)) return true;
            if (s->init && s->init->expr && expr_uses_env(*s->init->expr)) return true;
            for (const auto& a : s->array_init) if (a && expr_uses_env(*a)) return true;
            if (stmts_uses_env(s->body) || stmts_uses_env(s->else_body)) return true;
        }
        return false;
    }

    Program run() {
        collect_functions();
        apply_decls();
        // Validate the entry environment's converter (creates the runtime
        // environment object) and decide whether startup needs ENV_INIT.
        int converter_index = -1;
        if (!m_.env.converter.empty()) {
            auto it = sigs_.find(m_.env.converter);
            if (it == sigs_.end())
                err(1, ec::kUndecl,
                    "entry environment converter '" + m_.env.converter +
                    "' is not a function in this module");
            if (!it->second.params.empty() || it->second.ret != JType::Valt)
                err(1, ec::kType,
                    "entry environment converter '" + m_.env.converter +
                    "' must be 'valt name()'");
            converter_index = static_cast<int>(it->second.index);
            env_converter_index_ = converter_index;
            need_env_init_ = true;
        }
        for (const auto& f : m_.funcs)
            if (stmts_uses_env(f.body_ref ? *f.body_ref : f.body))
                need_env_init_ = true;
        out_.env_utf8 = m_.env.explicit_spec && m_.env.encoding == "UTF-8";
        // By index, with a copy per function: a template instantiation appends
        // to extra_ while this loop is running, and the copy keeps the
        // reference valid across a reallocation.
        for (size_t i = 0; i < m_.funcs.size(); ++i) {
            const JFunc& f = m_.funcs[i];   // the module never grows
            // A function with a `type[]` parameter has no single body: it is
            // generated once per call-site list. It still needs a slot, so the
            // function indices of everything after it stay correct -- the stub
            // is dead code that no call can reach.
            if (has_typelist_param(f)) { emit_typelist_stub(f); continue; }
            gen_func(f);
        }
        // `@instantiate(...)`: bindings a library ships even without a call
        // site. This is what lets a .mdll carry usable generic code.
        for (const auto& jt : m_.templates) {
            const size_t np = jt.params.size();
            if (np == 0 || jt.pre_types.size() % np != 0)
                err(1, ec::kType,
                    "@instantiate on '" + jt.name + "' lists " +
                    std::to_string(jt.pre_types.size()) +
                    " type name(s), which is not a multiple of its " +
                    std::to_string(np) + " parameter(s)");
            for (size_t at = 0; at < jt.pre_types.size(); at += np) {
                std::map<std::string, JType> bind;
                for (size_t k = 0; k < np; ++k)
                    bind[jt.params[k]] =
                        type_from_name(jt.pre_types[at + k], jt.name);
                for (const auto& tf : jt.funcs) instantiate(jt, tf, bind, nullptr);
            }
        }
        for (size_t i = 0; i < extra_.size(); ++i) {
            const Extra e = extra_[i];      // the vector may still grow
            if (e.is_direct) {
                out_.functions.push_back(e.direct);
                continue;
            }
            cur_class_ = class_of(e.cls);
            gen_func(*e.body, e.name);
            cur_class_ = nullptr;
        }
        out_.entry_index = entry_;
        // The image records what it NEEDS, not what was available: a program
        // that never touches GC must stay loadable on a GC-less runtime.
        out_.module.features = m_.features_used | used_features_;
        build_class_descs();
        fold_identical_functions();
        build_sig_table();
        return std::move(out_);
    }

private:
    const JModule& m_;
    Program        out_;
    std::unordered_map<std::string, FuncSig> sigs_;
    // `@templete` classes and the monomorphised instances they produced.
    std::unordered_map<std::string, const JTemplate*> templates_;
    // Either an AST body to generate, or a ready-made IR function (change v2
    // thunks / the "no implementation" fallback are emitted directly).
    struct Extra {
        const JFunc* body = nullptr;
        std::string  name;
        std::string  cls;
        Function     direct;
        bool         is_direct = false;
    };
    std::vector<Extra> extra_;
    std::vector<std::unique_ptr<JFunc>> lam_store_;   // owns lifted lambdas
    std::vector<std::unique_ptr<JClass>> synth_classes_;  // template records
    std::unordered_map<std::string, std::map<std::string, JType>> subst_;
    // `type[]` bindings per specialisation: instance -> parameter -> list.
    std::map<std::string, std::map<std::string, std::vector<std::string>>>
        typelist_subst_;
    std::string fn_name_;             // function being generated
    std::unordered_map<std::string, const JClass*> classes_;
    std::string entry_name_;              // name of the chosen entry, if any
    const JClass* cur_class_ = nullptr;   // non-null while generating a method
    // `this` is a hidden variable, so it lands in a holder slot (or a frame
    // slot) exactly like a parameter would. Keeping it in r0 would put it in
    // the temporary window, which the body is free to overwrite.
    VarInfo       this_vi_;
    bool          has_this_ = false;
    bool          need_env_init_ = false;
    int           env_converter_index_ = -1;

    // Compile-time stack arrays (v2 super-binding). name -> {array_id, disp}.
    std::map<std::string, std::pair<int, int64_t>> stack_vars_;
    int64_t       stack_total_ = 0;
    // Variables defined as `x = y % N` (N>0): provably in [0,N). Used by
    // TABLE_ADD to skip the index clamp when the switch index is in range.
    std::map<std::string, int64_t> mod_bound_;
    bool is_stack_var(const std::string& n) const { return stack_vars_.count(n) != 0; }
    int stack_id(const std::string& n) const { return stack_vars_.at(n).first; }
    int64_t stack_disp(const std::string& n) const { return stack_vars_.at(n).second; }

    // A string constant from a compile-time std::string (data section).
    Val emit_str(const std::string& s, size_t line) {
        while (out_.data.size() % 8 != 0) out_.data.push_back(0);
        const uint32_t off = static_cast<uint32_t>(out_.data.size());
        out_.data.insert(out_.data.end(), s.begin(), s.end());
        out_.data.push_back(0);
        const int d = temp(line);
        emit(make_inst(IR_STR_LIT, R(d), 0, 0, static_cast<int64_t>(off)));
        next_temp_ = d + 1;
        return {d, JType::Str};
    }

    // Evaluate with an expected result type, so a generic method whose `T`
    // appears only in its return type can be bound (`x = v.get(0)`).
    Val eval_want(const ExprPtr& e, JType want, int base, int forced = 0) {
        const JType save = expected_;
        expected_ = want;
        Val v = forced ? eval(*e, base, forced) : eval(*e, base);
        expected_ = save;
        return v;
    }

    Val this_val(size_t line) {
        if (!this_vi_.frame) return {static_cast<int>(this_vi_.slot),
                                     JType::Valt, cur_class_ ? cur_class_->name
                                                            : std::string()};
        const int d = temp(line);
        emit(make_inst(IR_RELOAD, R(d), 0, 0,
                       static_cast<int64_t>(this_vi_.slot)));
        next_temp_ = d + 1;
        return {d, JType::Valt, cur_class_ ? cur_class_->name : std::string()};
    }

    const JClass* class_of(const std::string& n) const {
        auto it = classes_.find(n);
        return it == classes_.end() ? nullptr : it->second;
    }
    static int field_index(const JClass* c, const std::string& f) {
        if (!c) return -1;
        for (size_t i = 0; i < c->fields.size(); ++i)
            if (c->fields[i].name == f) return static_cast<int>(i);
        return -1;
    }

    // Inside a monomorphised instance `T` means the bound type.
    JType resolve_param(JType t, const std::string& pname,
                        const std::string& owner, size_t line) const {
        if (t != JType::Param) return t;
        auto f = subst_.find(owner);
        if (f != subst_.end()) {
            auto b = f->second.find(pname);
            if (b != f->second.end()) return b->second;
        }
        err({line, 1}, ec::kType,
            "template parameter '" + pname + "' is not bound in this context");
    }

    std::string mangle(const std::string& base,
                       const std::vector<std::string>& order,
                       const std::map<std::string, JType>& bind) const {
        std::string s = base + "$";
        for (size_t i = 0; i < order.size(); ++i) {
            if (i) s += "_";
            auto it = bind.find(order[i]);
            s += (it == bind.end()) ? "?" : jtype_name(it->second);
        }
        return s;
    }

    // Monomorphise a METHOD: the instance's parameter list starts with the
    // hidden `this`, exactly like a record method, so gen_func binds it.
    std::string instantiate_method(const JTemplate& jt, const JFunc& tf,
                                   const std::map<std::string, JType>& bind) {
        // A method whose signature mentions no `T` needs exactly ONE instance:
        // it only touches concrete state, so binding would be noise.
        const bool parametric =
            tf.ret == JType::Param ||
            std::any_of(tf.params.begin(), tf.params.end(),
                        [](const JParam& p) { return p.type == JType::Param; });
        const std::string name = parametric
            ? mangle(jt.name + "$" + tf.name, jt.params, bind)
            : jt.name + "$" + tf.name;
        if (sigs_.count(name)) return name;
        FuncSig sig;
        sig.ret = (tf.ret == JType::Param) ? bind.at(tf.ret_name) : tf.ret;
        sig.params.push_back(JType::Valt);              // this
        for (const auto& p : tf.params) {
            if (p.type == JType::Param) sig.params.push_back(bind.at(p.type_name));
            else                        sig.params.push_back(p.type);
        }
        sig.index = static_cast<uint32_t>(m_.funcs.size() + extra_.size());
        sigs_[name] = sig;
        subst_[name] = bind;
        extra_.push_back(Extra{&tf, name, jt.name, {}, false});
        return name;
    }

    // Mangle a descriptor so an instance name stays a stable identifier.
    static std::string sanitize_type_name(const std::string& n) {
        std::string o;
        for (char c : n) o += (std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
        return o;
    }

    // The list bound to `param` inside instance `inst` (empty if unknown).
    std::vector<std::string> typelist_binding(const std::string& inst,
                                              const std::string& param) const {
        auto it = typelist_subst_.find(inst);
        if (it == typelist_subst_.end()) return {};
        auto p = it->second.find(param);
        return p == it->second.end() ? std::vector<std::string>{} : p->second;
    }

    // Specialise a callee for the concrete `type[]` arguments at this call
    // site. The descriptors are compile-time only, so the instance signature
    // keeps just the real parameters and the body reads the list from
    // `typelist_subst_` (see gen_func).
    FuncSig instantiate_typelist_call(const Expr& e, const FuncSig& base) {
        if (base.is_extern || base.is_import)
            err({e.line, e.col}, ec::kType,
                "'" + e.name + "' is external; a type[] parameter has no ABI form");
        if (base.index >= m_.funcs.size())
            err({e.line, e.col}, ec::kInternal,
                "type[] specialisation of '" + e.name + "' has no source body");
        const JFunc& f = m_.funcs[base.index];
        std::vector<std::vector<std::string>> lists;
        std::string key = e.name + "$tl";
        for (uint8_t pi : base.tlist_params) {
            if (pi >= e.args.size())
                err({e.line, e.col}, ec::kArgs,
                    "missing type list for parameter " + std::to_string(pi + 1) +
                    " of '" + e.name + "'");
            const Expr& a = *e.args[pi];
            if (a.kind != ExprKind::Var)
                err({a.line, a.col}, ec::kType,
                    "a type[] argument must be a type list variable, not an expression");
            auto it = vars_.find(a.name);
            if (it == vars_.end() || !it->second.is_typelist)
                err({a.line, a.col}, ec::kType,
                    "'" + a.name + "' is not a type[] list");
            lists.push_back(it->second.tlist);
            key += "$";
            for (size_t j = 0; j < it->second.tlist.size(); ++j) {
                if (j) key += "_";
                key += sanitize_type_name(it->second.tlist[j]);
            }
        }
        auto found = sigs_.find(key);
        if (found != sigs_.end()) return found->second;

        FuncSig sig;
        sig.ret = f.ret;
        sig.index = static_cast<uint32_t>(m_.funcs.size() + extra_.size());
        size_t k = 0;
        for (const auto& p : f.params) {
            if (p.is_typelist) {
                typelist_subst_[key][p.name] = lists[k++];
                continue;
            }
            sig.params.push_back(p.type);
        }
        sigs_[key] = sig;
        extra_.push_back(Extra{&f, key, std::string(), Function{}, false});
        return sig;
    }

    // Call a method of a template record: bind `T` from the argument types
    // (or, failing that, from the expected result type), monomorphise it with a
    // hidden `this`, then marshal `this` + arguments like a written call.
    Val call_template_method(const JClass* c, const std::string& mname,
                             int this_reg, const std::vector<ExprPtr>& args,
                             size_t line, int base) {
        auto tpl = templates_.find(c->name);
        if (tpl == templates_.end())
            err({line, 1}, ec::kCall,
                "class '" + c->name + "' has no method '" + mname + "'");
        const JTemplate& jt = *tpl->second;
        const JFunc* tf = nullptr;
        for (const auto& m : jt.funcs)
            if (m.name == mname) tf = &m;
        if (!tf)
            err({line, 1}, ec::kCall,
                "template '" + c->name + "' has no method '" + mname + "'");
        if (args.size() != tf->params.size())
            err({line, 1}, ec::kArgs,
                "method expects " + std::to_string(tf->params.size()) +
                " arguments, got " + std::to_string(args.size()));
        const uint32_t this_park = spill_value(this_reg);
        std::vector<uint32_t> parked;
        std::map<std::string, JType> bind;
        for (size_t i = 0; i < args.size(); ++i) {
            Val v = eval(*args[i], temp_base_);
            parked.push_back(spill_value(v.reg));
            if (tf->params[i].type == JType::Param)
                bind[tf->params[i].type_name] = v.type;
        }
        const bool parametric =
            tf->ret == JType::Param ||
            std::any_of(tf->params.begin(), tf->params.end(),
                        [](const JParam& p) { return p.type == JType::Param; });
        if (parametric) {
            const JType want = expected_;
            for (const auto& p : jt.params) {
                if (bind.count(p)) continue;
                if (want != JType::Error && want != JType::Void)
                    bind[p] = want;
                else
                    err({line, 1}, ec::kType,
                        "cannot infer template parameter '" + p + "' for '" +
                        c->name + "." + mname +
                        "': it is not in the arguments, and the context gives "
                        "no expected type");
            }
            expected_ = JType::Error;        // consume the hint once
        }
        const std::string iname = instantiate_method(jt, *tf, bind);
        next_temp_ = 0;
        reload_value(this_park, line);
        for (const uint32_t pk : parked) reload_value(pk, line);
        const int d0 = base;
        emit(make_inst(IR_CALL, R(d0), 0, 0,
                       static_cast<int64_t>(sigs_.at(iname).index)));
        next_temp_ = d0 + 1;
        return {d0, sigs_.at(iname).ret};
    }

    // Compile one instance on demand; returns its function index and ret type.
    uint32_t instantiate(const JTemplate& jt, const JFunc& tf,
                         const std::map<std::string, JType>& bind,
                         JType* ret_out) {
        const std::string name = mangle(tf.name, jt.params, bind);
        auto it = sigs_.find(name);
        if (it != sigs_.end()) {
            if (ret_out) *ret_out = it->second.ret;
            return it->second.index;
        }
        // The body is shared: substitution happens at generation time through
        // subst_, keyed by the mangled name. JFunc owns unique_ptr statements,
        // so copying it is not an option anyway.
        FuncSig sig;
        // Resolved from `bind` directly: subst_ is keyed by the mangled name,
        // which is only registered after this point.
        sig.ret = (tf.ret == JType::Param) ? bind.at(tf.ret_name) : tf.ret;
        for (const auto& p : tf.params) {
            if (p.type == JType::Param) sig.params.push_back(bind.at(p.type_name));
            else                        sig.params.push_back(p.type);
        }
        const uint32_t idx =
            static_cast<uint32_t>(m_.funcs.size() + extra_.size());
        sig.index = idx;
        sigs_[name] = sig;          // visible to a recursive instantiation
        subst_[name] = bind;
        extra_.push_back(Extra{&tf, name, std::string(), {}, false});
        // Remember the binding: a linker receiving this module can skip this
        // instance and only monomorphise the bindings it has not seen.
        TemplateInstance rec;
        rec.name = name;
        rec.tmpl = jt.name;
        rec.method = tf.name;
        for (size_t i = 0; i < jt.params.size(); ++i) {
            if (i) rec.binding += ",";
            rec.binding += jt.params[i] + "=" +
                           jtype_name(bind.at(jt.params[i]));
        }
        out_.template_instances.push_back(std::move(rec));
        if (ret_out) *ret_out = sig.ret;
        return idx;
    }

    uint32_t       entry_ = 0;

    // Per-function state
    Function*      fn_ = nullptr;
    std::unordered_map<std::string, VarInfo> vars_;
    std::vector<std::vector<std::string>> scope_stack_;  // nested block shadows
    // v0.1.0 change 篇: @root is the owner; @change/@Lchange are dispatch
    // implementations keyed by their contract's tag(seq).
    std::unordered_map<std::string, uint32_t> root_by_name_;
    // @change is a COMPILE-TIME binding: fold f[seq] into a direct IR_CALL
    // (O(0), no table lookup). Only @Lchange keeps IR_DISPATCH so a runtime
    // extension can replace the slot. Both are still registered in 4.6's
    // table for reflection / load-time rebinding.
    struct ChangeImpl { int64_t seq; uint32_t index; JChangeKind kind; };
    std::unordered_map<std::string, std::vector<ChangeImpl>> change_impls_;
    // change v2: implementations attached to a root object instead of to a
    // same-named base function.
    struct V2Impl { std::string tag; uint32_t func_index; bool lchange;
                    std::vector<std::pair<std::string, std::string>> binds; };
    std::unordered_map<std::string, std::vector<V2Impl>> v2_impls_;
    std::unordered_map<std::string, std::string> change_default_;   // root -> fallback
    uint32_t       next_slot_ = 0;
    int            next_temp_ = TEMP_BASE;
    // Variable holder: locals are allocated DOWNWARD from LOCAL_TOP, so the
    // parameter/home slots (0..n-1) and the expression window (temp_base_ ..
    // local_floor_-1) can never be handed to a variable. The watermark is
    // saved and restored by Scope, which is the stack that makes nested
    // scopes and shadowing free at run time.
    // `x = x <op> ...`: the result can be written straight into x's slot, which
    // removes the copy that would otherwise follow the statement. Set for the
    // duration of one Assign and consumed by the first dest_of() that matches.
    int            self_target_ = -1;
    // `@logic` bindings: operator -> implementing function, for `str`.
    std::unordered_map<std::string, std::string> logic_;
    // Same bindings for class operands: class name -> operator -> function.
    // `logic_` stays for `str`, which has no class to key on.
    std::unordered_map<std::string, std::unordered_map<std::string, std::string>>
        class_logic_;
    int            temp_base_ = TEMP_BASE;
    uint32_t       next_var_ = kHolderTop;   // holder allocates DOWNWARD
    // Lower bound of the variable holder. Default kHolderBase (8): the upper
    // two GPRs, with temps free to use r0..r7. For a function with NO CALL,
    // nothing overwrites r0..r7, so the holder can grow down to 4 and hold six
    // variables in GPRs -- this is what kills the RELOAD/ADD/SPILL per arm in
    // a dense-dispatch loop (branch: acc and r were both forced to frame).
    uint32_t       holder_base_ = kHolderBase;
    const bool     wide_;
    std::vector<Label>  labels_;
    std::vector<std::pair<size_t, size_t>> loops_;  // (continue, break) labels
    struct SwitchCtx { size_t done; size_t loop_depth; };
    std::vector<SwitchCtx> switches_;
    std::map<std::string, int64_t> addr_disp_;  // variables whose address is taken
    // Active try blocks: exit label + the loop depth they were opened at, so
    // `break` inside a catch exits the try instead of an outer loop.
    // Does this statement (or anything nested) contain `again(wundo)`? A try
    // that does must turn on write-logging from TRY_BEGIN, so the runtime can
    // undo field/element writes on that retry.
    static bool contains_wundo(const std::vector<StmtPtr>& body) {
        for (const auto& st : body) {
            if (!st) continue;
            if (st->kind == StmtKind::Again && st->wundo) return true;
            if (!st->body.empty() && contains_wundo(st->body)) return true;
            if (!st->else_body.empty() && contains_wundo(st->else_body)) return true;
        }
        return false;
    }

    // Find scalar locals whose address is taken (`&x`) so they are placed in
    // the contiguous stack area and IR_ADDR_OF can hand out a real address.
    static void scan_addr_expr(const Expr& e, std::unordered_set<std::string>& out) {
        if (e.kind == ExprKind::Unary && e.op == "&" && e.a &&
            e.a->kind == ExprKind::Var)
            out.insert(e.a->name);
        if (e.kind == ExprKind::Lambda)
            for (const auto& c : e.caps)
                if (!c.empty() && c[0] == '&') out.insert(c.substr(1));
        if (e.a) scan_addr_expr(*e.a, out);
        if (e.b) scan_addr_expr(*e.b, out);
        for (const auto& x : e.args) if (x) scan_addr_expr(*x, out);
    }
    static void scan_addr_stmt(const Stmt& s, std::unordered_set<std::string>& out) {
        if (s.expr) scan_addr_expr(*s.expr, out);
        if (s.index) scan_addr_expr(*s.index, out);
        for (const auto& x : s.array_init) if (x) scan_addr_expr(*x, out);
        if (s.init) scan_addr_stmt(*s.init, out);
        if (s.update) scan_addr_stmt(*s.update, out);
        for (const auto& x : s.body) if (x) scan_addr_stmt(*x, out);
        for (const auto& x : s.else_body) if (x) scan_addr_stmt(*x, out);
    }
    static void collect_addressed(const std::vector<StmtPtr>& body,
                                  std::unordered_set<std::string>& out) {
        for (const auto& s : body) if (s) scan_addr_stmt(*s, out);
    }

    struct TryCtx { size_t exit_label; size_t loop_depth; };
    std::vector<TryCtx> tries_;
    // Variables whose value is a LITERAL at their declaration (`int i = 0`).
    // Only used by the bounded-loop proof below; any assignment or rebinding
    // erases the entry, so a stale value can never justify dropping a guard.
    std::map<std::string, int64_t> const_int_;
    // Origin table (`out_.origins`) + the id currently being emitted.
    uint16_t cur_origin_ = 0;
    uint16_t add_origin(const std::string& name, size_t line) {
        // Ids start at 1; 0 means "no origin". Deduplicate identical pairs so
        // a `$Core::mpit::alloc` in a loop contributes one table entry.
        for (size_t i = 0; i < out_.origins.size(); ++i)
            if (out_.origins[i].line == line && out_.origins[i].name == name)
                return static_cast<uint16_t>(i + 1);
        if (out_.origins.size() >= 0xFFFE) return 0;
        out_.origins.push_back(Origin{name, static_cast<uint32_t>(line)});
        return static_cast<uint16_t>(out_.origins.size());
    }
    // RAII: set the origin for a region, restore the previous one on exit.
    struct OriginScope {
        Codegen* g;
        uint16_t prev;
        OriginScope(Codegen* gen, uint16_t id) : g(gen), prev(gen->cur_origin_) {
            g->cur_origin_ = id;
        }
        ~OriginScope() { g->cur_origin_ = prev; }
    };
    std::vector<Fixup>  fixups_;
    JType          ret_type_ = JType::Void;
    // The type the surrounding context EXPECTS a value to have. A generic
    // method whose `T` appears only in its return type (`T get(int i)`) is
    // bound from this, because no argument carries it (ROADMAP G3).
    JType          expected_ = JType::Error;
    uint32_t       used_features_ = 0;   // features this codegen actually used

    // Diagnostics carry a source position and a stable code (see jdk/diag.h
    // and docs/ERRORS.md). Expression/statement sites pass the node's own
    // column; function-level facts fall back to column 1.
    [[noreturn]] static void err(DiagPos p, const char* code,
                                 const std::string& msg) {
        diag_throw(p, code, msg);
    }
    [[noreturn]] static void err(size_t line, const char* code,
                                 const std::string& msg) {
        diag_throw(DiagPos{line, 1}, code, msg);
    }
    // A construct that needs a subsystem: mark it used, or refuse it when this
    // build switched that subsystem off.
    void use_feature(uint32_t bit, const std::string& what, DiagPos p) {
        if (m_.features_allowed & bit) { used_features_ |= bit; return; }
        err(p, ec::kFeature,
            what + " needs the '" + feature_name(bit) +
            "' feature, which is disabled in this build (--features=...)");
    }
    // A `str` and a `valt` are DIFFERENT handle kinds (2026-12-12). The
    // handle carries a type tag now, so `len(str)` and `alen(array)` can be
    // told apart at compile time instead of both silently accepting the other.
    static bool same_kind(JType a, JType b) {
        return a == b;
    }
    static void require_type(JType got, JType want, DiagPos p,
                             const std::string& where) {
        if (!same_kind(got, want))
            err(p, ec::kType, where + " expects " + jtype_name(want) +
                      ", got " + jtype_name(got));
    }

    // Identical code folding: two monomorphisations can produce byte-identical
    // IR (e.g. `twice(4)` and `twice(true)` both add). Keeping both wastes
    // space, so the later one is dropped and every reference is relocated --
    // the same remap a linker needs, done on one image.
    void fold_identical_functions() {
        if (out_.functions.size() < 2) return;
        std::unordered_map<std::string, uint32_t> seen;
        std::vector<int32_t> remap(out_.functions.size(), -1);
        std::vector<Function> kept;
        for (size_t i = 0; i < out_.functions.size(); ++i) {
            const Function& f = out_.functions[i];
            std::string key = std::to_string(f.spill_count) + "|" +
                              std::to_string(f.reg_count) + "|";
            for (const auto& in : f.insts) {
                key += std::to_string(in.opcode) + "," +
                       std::to_string(in.dst) + "," +
                       std::to_string(in.src1) + "," +
                       std::to_string(in.src2) + "," +
                       std::to_string(in.imm) + "," +
                       std::to_string(in.flags) + ";";
            }
            // The entry function is never folded away: its index is the image
            // entry point, and it must keep its own identity.
            if (!f.scopes.empty() || static_cast<uint32_t>(i) == entry_) {
                remap[i] = static_cast<int32_t>(kept.size());
                kept.push_back(f);
                continue;
            }
            auto it = seen.find(key);
            if (it == seen.end()) {
                seen[key] = static_cast<uint32_t>(kept.size());
                remap[i] = static_cast<int32_t>(kept.size());
                kept.push_back(f);
            } else {
                remap[i] = static_cast<int32_t>(it->second);
            }
        }
        if (kept.size() == out_.functions.size()) return;

        // Relocate every function reference: CALL's immediate and the owner
        // of a DISPATCH both carry a function index.
        for (auto& f : kept) {
            for (auto& in : f.insts) {
                if (in.opcode == IR_CALL && in.imm >= 0 &&
                    static_cast<size_t>(in.imm) < remap.size())
                    in.imm = remap[static_cast<size_t>(in.imm)];
                else if (in.opcode == IR_DISPATCH && in.imm >= 0 &&
                         static_cast<size_t>(in.imm) < remap.size())
                    in.imm = remap[static_cast<size_t>(in.imm)];
            }
        }
        for (auto& c : out_.changes) {
            if (c.owner_func < remap.size()) c.owner_func = static_cast<uint32_t>(remap[c.owner_func]);
            if (c.impl_func < remap.size())  c.impl_func  = static_cast<uint32_t>(remap[c.impl_func]);
        }
        entry_ = static_cast<uint32_t>(remap[entry_]);
        out_.entry_index = entry_;
        // Names now point at the surviving index.
        for (auto& kv : sigs_) {
            if (kv.second.index < remap.size())
                kv.second.index = static_cast<uint32_t>(remap[kv.second.index]);
        }
        out_.functions = std::move(kept);
    }

    // v4: every callable symbol carries a signature, so a linker never has to
    // guess. Template methods appear with `kHoles` and NO body: the image says
    // "this name exists, its types are symbolic, instantiate it".
    static uint8_t code_of(JType t) { return static_cast<uint8_t>(t); }

    // The builtin type names a descriptor list may hold (`type[] ts =
    // {int, Point};`). Classes are resolved through `class_of` instead.
    static bool is_builtin_type_name(const std::string& n) {
        return n == "int" || n == "bool" || n == "str" || n == "f64" ||
               n == "double" || n == "f32" || n == "float" || n == "full" ||
               n == "valt" || n == "mpit";
    }

    JType type_from_name(const std::string& n, const std::string& tmpl) const {
        if (n == "int")   return JType::Int;
        if (n == "bool")  return JType::Bool;
        if (n == "str")   return JType::Str;
        if (n == "f64" || n == "double") return JType::Float;
        if (n == "f32" || n == "float")  return JType::Float32;
        if (n == "full")  return JType::Full;
        if (n == "valt" || n == "mpit")  return JType::Valt;
        err(1, ec::kType,
            "@instantiate names an unknown type '" + n + "' (template '" +
            tmpl + "')");
        return JType::Error;
    }

    void build_sig_table() {
        // Driven by the name table, not by the function vector: folding can
        // leave two names pointing at one body, and both must stay exported.
        for (const auto& kv : sigs_) {
            const FuncSig& s = kv.second;
            if (s.is_extern) continue;         // externs have no body here
            if (s.is_import) continue;         // provided by another module
            if (m_.library_mode && kv.first == entry_name_) continue;
            SigDecl g;
            g.name  = kv.first;
            g.index = s.index;
            g.ret   = code_of(s.ret);
            for (JType t : s.params) g.params.push_back(code_of(t));
            g.flags = SigDecl::kExported;
            if (s.index == entry_ && !m_.library_mode) g.flags |= SigDecl::kEntry;
            out_.sigs.push_back(std::move(g));
        }
        for (const auto& jt : m_.templates) {
            for (const auto& tf : jt.funcs) {
                SigDecl g;
                g.name = "@tmpl:" + jt.name + "::" + tf.name;
                g.ret  = code_of(tf.ret);
                for (const auto& p : tf.params) {
                    g.params.push_back(code_of(p.type));
                    g.param_names.push_back(p.type == JType::Param ? p.type_name
                                                                   : std::string());
                }
                if (tf.ret == JType::Param) g.param_names.push_back(tf.ret_name);
                g.flags = SigDecl::kHoles;
                out_.sigs.push_back(std::move(g));
            }
        }
        for (const auto& kv : logic_)
            out_.logic.push_back(LogicDecl{kv.first,
                                           code_of(JType::Str), kv.second, ""});
    }

    void collect_functions() {
        // `$import`ed symbols are callable but not defined here: the CALL keeps
        // the virtual index and a linker replaces it with the real one.
        for (const auto& im : m_.imports) {
            FuncSig s2;
            s2.ret = static_cast<JType>(im.ret);
            for (uint8_t t : im.params) s2.params.push_back(static_cast<JType>(t));
            s2.index = im.virtual_index;
            s2.is_import = true;
            sigs_[im.name] = s2;
        }
        for (const auto& f : m_.funcs) {
            // A `@logic` binding names the function that implements `<op>` for
            // the given type; `a > b` on two str values becomes a direct CALL.
            if (f.is_logic && !f.logic_op.empty()) {
                if (f.logic_type == JType::Str) logic_[f.logic_op] = f.name;
                else if (f.logic_type == JType::Obj && !f.logic_type_name.empty())
                    class_logic_[f.logic_type_name][f.logic_op] = f.name;
            }
        }
        for (uint32_t i = 0; i < m_.funcs.size(); ++i) {
            const JFunc& f = m_.funcs[i];
            if (f.change == JChangeKind::Change || f.change == JChangeKind::LChange) {
                if (f.contract.v2_root.empty()) {
                    change_impls_[f.name].push_back(
                        {f.contract.seq, i, f.change});
                    continue;                 // v0.1 overloads are not callable
                }
                // A v2 implementation is a normal function that a root object
                // dispatches to; it stays callable and is registered below.
                v2_impls_[f.contract.v2_root].push_back(
                    {f.contract.v2_tag, i,
                     f.change == JChangeKind::LChange, f.contract.v2_binds});
            }
            if (sigs_.count(f.name))
                err({f.line, 1}, ec::kDecl, "duplicate function '" + f.name + "'");
            if (f.params.size() > 64)
                err({f.line, 1}, ec::kDecl, "function '" + f.name + "' has more than 64 parameters");
            FuncSig s;
            s.index = i; s.ret = f.ret;
            s.packed_params = (f.params.size() > 8 && !s.is_extern);
            for (size_t pi = 0; pi < f.params.size(); ++pi) {
                s.params.push_back(f.params[pi].type);
                if (f.params[pi].is_typelist)
                    s.tlist_params.push_back(static_cast<uint8_t>(pi));
            }
            sigs_[f.name] = std::move(s);
            if (f.change == JChangeKind::Root) root_by_name_[f.name] = i;
        }
        // An `@change` group needs its `@root` owner to build the main table.
        for (const auto& kv : change_impls_)
            if (!root_by_name_.count(kv.first) && !sigs_.count(kv.first))
                err({m_.funcs[kv.second.front().index].line, 1}, ec::kDispatch,
                    "change implementations of '" + kv.first +
                    "' have no @root or base function");
        // `@edit` / `@add` hooks. The compiler owns the platform object's
        // member table: a hook may only name a member that exists, and @edit
        // must match its signature (it shadows, it does not overload).
        for (const auto& hk : m_.hooks) {
            // D7: hooks are no longer tied to one hardcoded platform object.
            // Any `$Core::<Object>` or declared class may be patched; the host
            // decides which members exist. Only the known built-in platform
            // object still gets its member table checked here.
            const bool known_obj = (hk.object == "$Core::SystemMainWindow");
            const bool declared = [&] {
                for (const auto& c : m_.classes) if (c.name == hk.object) return true;
                return false;
            }();
            if (!known_obj && hk.object.rfind("$Core::", 0) != 0 &&
                !declared)
                err({hk.line, 1}, ec::kDecl,
                    "unknown hook object '" + hk.object +
                    "' (use $Core::<Object> or a declared class)");
            if (hk.is_edit && hk.member.empty())
                err({hk.line, 1}, ec::kDecl,
                    "@edit must name the member it shadows "
                    "(e.g. $Core::SystemMainWindow::init_program)");
            // @edit shadows, it does not overload: the signature must match the
            // platform member exactly (init_program is `void(void)`).
            if (hk.is_edit) {
                const JFunc* tf = nullptr;
                for (const auto& f : m_.funcs)
                    if (f.has_hook && f.hook.is_edit && f.hook.member == hk.member)
                        tf = &f;
                if (tf && (tf->ret != JType::Void || !tf->params.empty()))
                    err({hk.line, 1}, ec::kType,
                        "@edit of '" + hk.member +
                        "' must be 'void name()' to match the platform member");
            }
            if (known_obj && hk.is_edit && hk.member != "init_program")
                err({hk.line, 1}, ec::kDecl,
                    "$Core::SystemMainWindow has no member '" + hk.member +
                    "' (known: init_program)");
            HookDecl d;
            d.is_edit = hk.is_edit ? 1 : 0;
            d.object = hk.object;
            d.member = hk.member;
            for (size_t i = 0; i < hk.conds.size(); ++i) {
                const JCond& c = hk.conds[i];
                if (i) d.cond += ",";
                d.cond += (c.kind == JCond::Kind::Defined)
                              ? "ifdef:" + c.sym
                              : "if:" + c.sym + c.op + std::to_string(c.value);
            }
            out_.hooks.push_back(std::move(d));
        }
        for (const auto& jt : m_.templates) templates_[jt.name] = &jt;
        // A template with fields is usable as a container: register a synthetic
        // class so `new C(...)`, `c.field` and `c.method()` resolve. Its methods
        // are monomorphised lazily (see instantiate_method).
        for (const auto& jt : m_.templates) {
            if (jt.fields.empty()) continue;
            auto jc = std::make_unique<JClass>();
            jc->name = jt.name;
            for (const auto& fl : jt.fields) {
                if (fl.type == JType::Param)
                    err(fl.line, ec::kType,
                        "template '" + jt.name + "' cannot have a field of type '" +
                        "T': give the field a concrete type (container state is " +
                        "valt/int; the element type only appears in methods)");
                jc->fields.push_back(fl);
            }
            classes_[jt.name] = jc.get();
            synth_classes_.push_back(std::move(jc));
        }
        // A record class compiles its methods once, as `Class$method`, with
        // the object handle as the implicit first argument.
        for (const auto& c : m_.classes) {
            classes_[c.name] = &c;
            for (const auto& meth : c.methods) {
                FuncSig sig;
                sig.ret = meth.ret;
                sig.params.push_back(JType::Valt);      // this
                for (const auto& p : meth.params) sig.params.push_back(p.type);
                sig.index = static_cast<uint32_t>(m_.funcs.size() + extra_.size());
                sigs_[c.name + "$" + meth.name] = sig;
                extra_.push_back(Extra{&meth, c.name + "$" + meth.name, c.name, {}, false});
            }
        }
        build_change_functions();
        build_meta_init();
        // `@entry` marks entry methods and `@main(priority = N)` orders them
        // (symbol reference 3.2). The highest priority wins the image header;
        // the others stay callable through `--entry=<name>`.
        int best = -1, best_prio = INT32_MIN;
        for (const auto& f : m_.funcs) {
            if (!f.is_entry) continue;
            auto s = sigs_.find(f.name);
            if (s == sigs_.end()) continue;
            if (f.priority > best_prio ||
                (f.priority == best_prio && best < 0)) {
                best_prio = f.priority;
                best = static_cast<int>(s->second.index);
            }
        }
        const int annotated_entry = best;      // -1 when nothing was marked
        if (best < 0 && m_.library_mode) {
            // A library is not a program: it exports functions and nothing
            // else. `best` still feeds the generic `entry_ =` line below, so it
            // has to be a valid index rather than -1.
            best = 0;
        } else if (best < 0) {
            auto it = sigs_.find("main");
            if (it == sigs_.end())
                err(1, ec::kEntry, "no @entry or 'main' function defined");
            if (it->second.ret != JType::Int || !it->second.params.empty())
                err({m_.funcs[it->second.index].line, 1}, ec::kEntry,
                    "entry point must be 'int main()'");
            best = static_cast<int>(it->second.index);
        } else {
            const JFunc& ef = m_.funcs[static_cast<size_t>(best)];
            if (ef.ret != JType::Int || !ef.params.empty())
                err({ef.line, 1}, ec::kEntry, "@entry must be 'int name()'");
        }
        entry_ = static_cast<uint32_t>(best);
        // Only a genuinely declared entry is "the entry": in library mode
        // `best` is a placeholder index and must not hide a real symbol.
        if (annotated_entry >= 0 && static_cast<size_t>(best) < m_.funcs.size())
            entry_name_ = m_.funcs[static_cast<size_t>(best)].name;


        // 10.1: #extern names are callable from .jms source but lower to the
        // forward ABI bridge rather than a JMS IR_CALL.
        for (const auto& e : m_.decls.externs) {
            if (sigs_.count(e.name))
                err(1, ec::kDecl, "duplicate function/extern '" + e.name + "'");
            FuncSig s;
            s.is_extern = true;
            s.ffi_sym_index = sym_index_of(e.name);
            const std::string sig = e.signature;
            const size_t lp = sig.find('('), rp = sig.rfind(')');
            if (lp == std::string::npos || rp == std::string::npos || rp < lp)
                err(1, ec::kDir, "#extern '" + e.name + "' has a malformed signature");
            std::string rets = sig.substr(0, lp);
            while (!rets.empty() && rets.back() == ' ') rets.pop_back();
            s.ret = (rets == "f64") ? JType::Float
                  : (rets == "f32") ? JType::Float32
                  : (rets == "void") ? JType::Void : JType::Int;
            const std::string args = sig.substr(lp + 1, rp - lp - 1);
            size_t n = args.empty() ? 0 : 1;
            for (char c : args) if (c == ',') ++n;
            if (n > 8) err(1, ec::kDir, "#extern '" + e.name + "' has more than 8 parameters");
            size_t start = 0;
            for (size_t i = 0; i < n; ++i) {
                const size_t comma = args.find(',', start);
                std::string tok = args.substr(start, comma == std::string::npos
                                              ? std::string::npos : comma - start);
                while (!tok.empty() && tok.front() == ' ') tok.erase(tok.begin());
                JType ty = JType::Int;
                if (tok == "f64") ty = JType::Float;
                else if (tok == "f32") ty = JType::Float32;
                s.params.push_back(ty);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            sigs_[e.name] = std::move(s);
        }
    }

    uint32_t sym_index_of(const std::string& name) const {
        for (uint32_t i = 0; i < m_.decls.syms.size(); ++i)
            if (m_.decls.syms[i].name == name) return i;
        err(1, ec::kDir, "#extern '" + name + "' has no matching #ffi declaration");
    }

    // 10.1: write the declaration tables into the read-only image. Symbol
    // ADDRESSES remain a load-time concern (10.2 / INV-2).
    void apply_decls() {
        const JDecls& d = m_.decls;
        for (const auto& a : d.abis)
            out_.abis.push_back({a.abi, a.lib});
        for (const auto& s : d.syms)
            out_.ffi_syms.push_back({s.abi_index, s.name, s.signature});
        for (const auto& f : d.fields)
            out_.ffi_fields.push_back({f.abi_index, f.name, f.offset, f.width, f.type});
        for (const auto& s : d.structs) {
            FfiStructDecl sd;
            sd.abi_index = s.abi_index; sd.name = s.name;
            sd.size = s.size; sd.align = s.align;
            for (const auto& f : s.fields)
                sd.fields.push_back({f.name, f.offset, f.type});
            out_.ffi_structs.push_back(std::move(sd));
        }
        for (const auto& c : d.callbacks) {
            auto it = sigs_.find(c.target);
            if (it == sigs_.end() || it->second.is_extern)
                err(1, ec::kDir, "#callback target '" + c.target + "' is not a JMS function");
            // 10.4: the target travels in the callback table, so the thunk is
            // prepared ONCE at load time instead of on first IR_FFI_CLOSURE.
            out_.ffi_callbacks.push_back({c.abi_index, c.name, c.signature,
                                          static_cast<int32_t>(it->second.index)});
        }
        // 4.6: the contract's tag(seq) becomes a permanent dispatch slot.
        // The @root function is registered at slot 0 so an unmatched tag
        // falls back to the base implementation.
        for (const auto& kv : change_impls_) {
            const uint32_t owner = root_by_name_.count(kv.first)
                ? root_by_name_[kv.first] : sigs_[kv.first].index;
            out_.changes.push_back({owner, 0, owner});
            for (const auto& impl : kv.second) {
                if (impl.seq < 0 || impl.seq > 255)
                    err({m_.funcs[impl.index].line, 1}, ec::kDispatch,
                        "tag(seq) must be in 0..255 for '" + kv.first + "'");
                out_.changes.push_back({owner,
                                        static_cast<uint32_t>(impl.seq),
                                        impl.index});
            }
        }
    }

    // ---- emission helpers ----
    // Every instruction carries the package entry it came from (0 = none),
    // packed into IRInst::reserved[0..1]. That is the "IR + package name"
    // contract: the image stays a flat instruction stream, and a runtime fault
    // can still say which `$Core::*` entry it happened in.
    void emit(IRInst i) {
        i.reserved[0] = static_cast<uint8_t>(cur_origin_ & 0xFF);
        i.reserved[1] = static_cast<uint8_t>((cur_origin_ >> 8) & 0xFF);
        fn_->insts.push_back(i);
    }
    uint32_t here() const { return static_cast<uint32_t>(fn_->insts.size()); }

    size_t new_label() { labels_.push_back(Label{}); return labels_.size() - 1; }
    void   mark(size_t id) { labels_[id].target = static_cast<int>(here()); }

    void emit_jump(uint8_t op, uint8_t cond, size_t label, uint8_t flags = 0) {
        IRInst j = make_inst(op, 0, cond, 0, 0);
        j.flags = flags;
        emit(j);
        fixups_.push_back({here() - 1, label});
    }

    // ---- bounded-loop proof (docs/FIXPLAN.md P10.3) ----------------------
    // A `while (i < N) { ...; i = i + k }` whose counter starts at a known
    // literal, is written EXACTLY ONCE (that increment), never escapes, and
    // cannot overflow, has a trip count decided at compile time. Its back edge
    // needs no step accounting: the JER's "possible infinite loop" guard exists
    // to stop runaway programs, and this one provably terminates.
    //
    // Every condition is conservative on purpose. A wrong "bounded" answer
    // means a genuinely infinite loop runs forever -- worse than a slow loop.
    struct LoopScan {
        int     writes  = 0;
        int64_t step    = 0;
        bool    jumps   = false;   // break / continue / return
        bool    opaque  = false;   // anything we cannot reason about
    };
    static bool mentions(const Expr& e, const std::string& v) {
        if (e.kind == ExprKind::Var && e.name == v) return true;
        for (const auto& c : e.args) if (mentions(*c, v)) return true;
        if (e.a && mentions(*e.a, v)) return true;
        if (e.b && mentions(*e.b, v)) return true;
        return false;
    }
    static void scan_expr(const Expr& e, const std::string& v, LoopScan& s) {
        // READING the counter is fine (`acc = acc + i*3`), but passing it to a
        // call could let the callee write it through an alias, so a call with
        // the counter as an argument makes the loop opaque. (The first version
        // treated every mention as opaque and the proof never fired.)
        if (e.kind == ExprKind::Call) {
            for (const auto& c : e.args)
                if (mentions(*c, v)) { s.opaque = true; return; }
        }
        for (const auto& c : e.args) scan_expr(*c, v, s);
        if (e.a) scan_expr(*e.a, v, s);
        if (e.b) scan_expr(*e.b, v, s);
        if (e.lbody) {
            for (const auto& st : *e.lbody) scan_stmt(*st, v, s);
        }
    }
    static void scan_stmt(const Stmt& st, const std::string& v, LoopScan& s) {
        switch (st.kind) {
            case StmtKind::Break:
            case StmtKind::Continue:
            case StmtKind::Return:
                s.jumps = true;
                return;
            case StmtKind::Assign:
                if (st.name == v) {
                    // Only `v = v + k` counts; anything else (including
                    // `v = v * 2`, a call result, a shadowing declaration)
                    // makes the counter opaque.
                    ++s.writes;
                    if (st.expr && st.expr->kind == ExprKind::Binary &&
                        (st.expr->op == "+") && st.expr->a &&
                        st.expr->a->kind == ExprKind::Var &&
                        st.expr->a->name == v && st.expr->b &&
                        st.expr->b->kind == ExprKind::IntLit) {
                        s.step = st.expr->b->ival;
                    } else {
                        s.opaque = true;
                    }
                    if (st.expr) scan_expr(*st.expr, "(none)", s);  // no-op
                    return;
                }
                if (st.expr) scan_expr(*st.expr, v, s);
                return;
            case StmtKind::VarDecl:
                if (st.name == v) { s.opaque = true; return; }  // shadowing
                if (st.expr) scan_expr(*st.expr, v, s);
                return;
            case StmtKind::If:
            case StmtKind::While:
            case StmtKind::For:
            case StmtKind::Switch:
            case StmtKind::Try:
                // Control flow inside the body can change how many times the
                // increment runs, so a counter touched in ANY nested statement
                // is not provable by this (deliberately trivial) analysis.
                if (st.expr) scan_expr(*st.expr, v, s);
                for (const auto& c : st.body) scan_stmt(*c, v, s);
                for (const auto& c : st.else_body) scan_stmt(*c, v, s);
                if (st.update) scan_stmt(*st.update, v, s);
                if (s.writes > 1 || s.step != 0) s.opaque = true;
                return;
            default:
                if (st.expr) scan_expr(*st.expr, v, s);
                if (st.index) scan_expr(*st.index, v, s);
                for (const auto& c : st.body) scan_stmt(*c, v, s);
                return;
        }
    }
    // True when the loop provably terminates.
    bool bounded_loop(const Expr& cond, const std::vector<StmtPtr>& body) {
        if (cond.kind != ExprKind::Binary) return false;
        if (cond.op != "<" && cond.op != "<=") return false;
        if (!cond.a || cond.a->kind != ExprKind::Var) return false;
        if (!cond.b || cond.b->kind != ExprKind::IntLit) return false;
        const std::string& v = cond.a->name;
        auto ci = const_int_.find(v);
        if (ci == const_int_.end()) return false;      // start not a literal
        LoopScan sc;
        for (const auto& st : body) scan_stmt(*st, v, sc);
        if (sc.jumps || sc.opaque || sc.writes != 1 || sc.step <= 0) return false;
        // Overflow: the last executed increment is i+step at most, so requiring
        // limit + step + 1 <= INT64_MAX keeps the counter monotonically
        // increasing and the comparison honest.
        // Portable overflow check for limit + step + 1 (both operands > 0).
        if (cond.b->ival > INT64_MAX - sc.step - 1) return false;
        if (ci->second > cond.b->ival) return true;    // never enters: also bounded
        return true;
    }

    // ---- call-free function detection ------------------------------------
    // A CALL lowers its arguments into r0..r(n-1) and may clobber the whole
    // public window; a variable parked there would be corrupted. If there is
    // no CALL anywhere in the body, the window is just scratch between
    // statements, so variables may live in it. The scan is deliberately
    // conservative: any construct we cannot inspect counts as a call.
    static bool expr_has_call(const Expr& e) {
        if (e.kind == ExprKind::Call) return true;
        for (const auto& a : e.args) if (expr_has_call(*a)) return true;
        if (e.a && expr_has_call(*e.a)) return true;
        if (e.b && expr_has_call(*e.b)) return true;
        if (e.lbody)
            for (const auto& st : *e.lbody) if (stmt_has_call(*st)) return true;
        return false;
    }
    static bool stmt_has_call(const Stmt& st) {
        if (st.expr && expr_has_call(*st.expr)) return true;
        if (st.index && expr_has_call(*st.index)) return true;
        if (st.update && stmt_has_call(*st.update)) return true;
        if (st.init && stmt_has_call(*st.init)) return true;
        for (const auto& c : st.body)      if (stmt_has_call(*c)) return true;
        for (const auto& c : st.else_body) if (stmt_has_call(*c)) return true;
        for (const auto& c : st.array_init) if (expr_has_call(*c)) return true;
        // FFI / dispatch / CIT / closures all go through the call ABI.
        switch (st.kind) {
            case StmtKind::ExprStmt:
            case StmtKind::ChangeLoad:
            case StmtKind::MemberAssign:
            case StmtKind::Try:
            case StmtKind::ForEach:   // range-for expands to hidden begin/next/deref CALLs
            case StmtKind::IndexAssign:
                return true;     // conservative: may hide a call
            default:
                return false;
        }
    }

    // ---- dense integer dispatch (IR_TABLE_JUMP) --------------------------
    // `if (r == 0) A else if (r == 1) B ... else Z` tests the same value
    // against a dense run of constants; the obvious code is one ICMP + one JCC
    // per arm. A jump table turns it into `sub` + one bounds check + one
    // indirect jump, which is what C's switch lowering does.
    void append_u32(std::vector<uint8_t>& d, uint32_t v) {
        for (int i = 0; i < 4; ++i) d.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
    }
    void patch_u32(std::vector<uint8_t>& d, uint32_t off, uint32_t v) {
        for (int i = 0; i < 4; ++i) d[off + static_cast<size_t>(i)] =
            static_cast<uint8_t>((v >> (8 * i)) & 0xFF);
    }
    // AST scan: record `x = y % N` (N>0) so a dense switch keyed on x can
    // skip its index clamp (x is provably in [0,N)).
    void scan_mod_bounds_stmt(const Stmt& s) {
        if ((s.kind == StmtKind::VarDecl || s.kind == StmtKind::Assign) &&
            s.expr && s.expr->kind == ExprKind::Binary &&
            s.expr->op == "%" && s.expr->b &&
            s.expr->b->kind == ExprKind::IntLit && s.expr->b->ival > 0)
            mod_bound_[s.name] = s.expr->b->ival;
        scan_mod_bounds(s.body);
        scan_mod_bounds(s.else_body);
        if (s.init) scan_mod_bounds_stmt(*s.init);
        if (s.update) scan_mod_bounds_stmt(*s.update);
    }
    void scan_mod_bounds(const std::vector<StmtPtr>& body) {
        for (const auto& sp : body) scan_mod_bounds_stmt(*sp);
    }

    // Returns true when the chain was emitted as a table.
    bool try_table_dispatch(const Stmt& first) {
        struct Arm { int64_t v; const std::vector<StmtPtr>* body; };
        std::vector<Arm> arms;
        std::string var;
        const Stmt* cur = &first;
        while (cur && cur->kind == StmtKind::If && cur->expr &&
               cur->expr->kind == ExprKind::Binary && cur->expr->op == "==" &&
               cur->expr->a && cur->expr->a->kind == ExprKind::Var &&
               cur->expr->b && cur->expr->b->kind == ExprKind::IntLit) {
            if (var.empty()) var = cur->expr->a->name;
            else if (var != cur->expr->a->name) break;     // different subject
            arms.push_back({cur->expr->b->ival, &cur->body});
            if (cur->else_body.size() == 1 &&
                cur->else_body[0]->kind == StmtKind::If)
                cur = cur->else_body[0].get();
            else
                break;
        }
        if (arms.size() < 4) return false;                 // too few to pay off
        auto vit = vars_.find(var);
        if (vit == vars_.end() || vit->second.type != JType::Int) return false;
        // `else` (if any) is the default arm (declared early for the
        // branchless-form detection below).
        const std::vector<StmtPtr>* deflt = nullptr;
        if (cur && cur->kind == StmtKind::If && !cur->else_body.empty())
            deflt = &cur->else_body;

        // ---- branchless form: every arm is `acc = acc +/- const` ----------
        // A hot 8-way switch on a random index suffers ~87% indirect-branch
        // mispredictions. When each arm merely adjusts the SAME accumulator by
        // a constant, fold the whole chain into `acc += table[idx]` (one
        // indexed load, no branch). Detect strictly: exactly one Assign per
        // arm of the shape `acc = acc + k` or `acc = acc - k`.
        struct ArmDelta { std::string acc; int64_t delta; };
        auto as_delta = [&](const std::vector<StmtPtr>& body, ArmDelta& out) -> bool {
            if (body.size() != 1) return false;
            const Stmt& s = *body[0];
            if (s.kind != StmtKind::Assign || !s.expr ||
                s.expr->kind != ExprKind::Binary) return false;
            const Expr& e = *s.expr;
            if ((e.op != "+" && e.op != "-") || !e.a || !e.b) return false;
            if (e.a->kind != ExprKind::Var || e.b->kind != ExprKind::IntLit) return false;
            out.acc = e.a->name;
            out.delta = (e.op == "+") ? e.b->ival : -e.b->ival;
            return true;
        };
        ArmDelta ref{};
        bool all_delta = !std::getenv("JMS_NO_TABLE_ADD");
        for (const auto& a : arms) {
            if (!all_delta) break;
            ArmDelta d{};
            if (!as_delta(*a.body, d)) { all_delta = false; break; }
            if (ref.acc.empty()) ref = d;
            else if (ref.acc != d.acc) { all_delta = false; break; }
        }
        // The subject variable must not be the accumulator (would change idx).
        if (all_delta && ref.acc == var) all_delta = false;
        // Default arm must follow the same shape (it is the `else` body).
        ArmDelta def_delta{};
        if (all_delta && deflt) {
            if (!as_delta(*deflt, def_delta) || def_delta.acc != ref.acc)
                all_delta = false;
        }
        if (all_delta) {
            // Dense and duplicate-free over [minV, minV + n).
            int64_t mn = arms[0].v;
            for (const auto& a : arms) mn = std::min(mn, a.v);
            std::vector<int> ord(arms.size(), -1);
            bool dense = true;
            for (size_t i = 0; i < arms.size(); ++i) {
                const int64_t dd = arms[i].v - mn;
                if (dd < 0 || dd >= static_cast<int64_t>(arms.size()) ||
                    ord[static_cast<size_t>(dd)] != -1) { dense = false; break; }
                ord[static_cast<size_t>(dd)] = static_cast<int>(i);
            }
            if (dense) {
                auto ait = vars_.find(ref.acc);
                if (ait != vars_.end() && ait->second.type == JType::Int) {
                    // idx = var - mn (same as the jump-table form).
                    Expr ve{}; ve.kind = ExprKind::Var; ve.name = var; ve.line = first.line;
                    Val v = eval(ve, temp_base_);
                    const int di = temp(first.line);
                    IRInst sub = make_inst(IR_SUB, R(di), R(v.reg), 0, mn);
                    sub.flags = 1; emit(sub);
                    next_temp_ = di + 1;
                    // Emit int64 table: [u32 count][u32 pad][count x i64 delta].
                    const uint64_t toff = out_.data.size();
                    append_u32(out_.data, static_cast<uint32_t>(arms.size()));
                    append_u32(out_.data, 0); // pad so deltas start 8-byte aligned
                    for (size_t k = 0; k < arms.size(); ++k) {
                        ArmDelta d{};
                        as_delta(*arms[static_cast<size_t>(ord[k])].body, d);
                        for (int b = 0; b < 8; ++b)
                            out_.data.push_back(static_cast<uint8_t>(
                                (static_cast<uint64_t>(d.delta) >> (8 * b)) & 0xFF));
                    }
                    // One extra delta for the default/else arm, used for any
                    // index outside [0,count). Keeps the lookup branchless.
                    {
                        const int64_t dd = def_delta.delta;
                        for (int b = 0; b < 8; ++b)
                            out_.data.push_back(static_cast<uint8_t>(
                                (static_cast<uint64_t>(dd) >> (8 * b)) & 0xFF));
                    }
                    // Read the accumulator's current value through the normal
                    // variable path (register slot or frame slot).
                    Expr ae{}; ae.kind = ExprKind::Var; ae.name = ref.acc; ae.line = first.line;
                    Val av = eval(ae, temp_base_);
                    IRInst ta = make_inst(IR_TABLE_ADD, R(av.reg), R(di), 0,
                                          static_cast<int64_t>(toff));
                    // If the switch key is provably `x = y % N` with N <=
                    // (minV + count + 1), then idx = key - minV is in [0,count]
                    // and the backend can skip its clamp branch entirely.
                    auto mb = mod_bound_.find(var);
                    if (mb != mod_bound_.end() &&
                        mb->second <= mn + static_cast<int64_t>(arms.size()) + 1 &&
                        mb->second >= mn)
                        ta.flags = 0x80;
                    emit(ta);
                    (void)def_delta;
                    return true;
                }
            }
        }
        // Dense and duplicate-free over [minV, minV + n).
        int64_t minV = arms[0].v;
        for (const auto& a : arms) minV = std::min(minV, a.v);
        std::vector<int> order(arms.size(), -1);
        for (size_t i = 0; i < arms.size(); ++i) {
            const int64_t d = arms[i].v - minV;
            if (d < 0 || d >= static_cast<int64_t>(arms.size())) return false;
            if (order[static_cast<size_t>(d)] != -1) return false;
            order[static_cast<size_t>(d)] = static_cast<int>(i);
        }
        // idx = v - minV
        Expr ve;
        ve.kind = ExprKind::Var; ve.name = var; ve.line = first.line;
        Val v = eval(ve, temp_base_);
        require_type(v.type, JType::Int, {first.line, first.col}, "dispatch value");
        const int d = temp(first.line);
        IRInst sub = make_inst(IR_SUB, R(d), R(v.reg), 0, minV);
        sub.flags = 1;                    // immediate operand
        emit(sub);
        next_temp_ = d + 1;

        const uint32_t n    = static_cast<uint32_t>(arms.size());
        const uint32_t off  = static_cast<uint32_t>(out_.data.size());
        append_u32(out_.data, n);
        append_u32(out_.data, 0);                      // default, patched below
        for (uint32_t i = 0; i < n; ++i) append_u32(out_.data, 0);

        IRInst tj = make_inst(IR_TABLE_JUMP, 0, R(d), 0, off);
        emit(tj);

        size_t l_done = new_label();
        for (uint32_t k = 0; k < n; ++k) {
            const Arm& a = arms[static_cast<size_t>(order[k])];
            size_t lbl = new_label();
            mark(lbl);
            patch_u32(out_.data, off + 8 + k * 4,
                      static_cast<uint32_t>(labels_[lbl].target));
            gen_scoped(*a.body);
            emit_jump(IR_JUMP, 0, l_done);
        }
        size_t l_def = new_label();
        mark(l_def);
        patch_u32(out_.data, off + 4, static_cast<uint32_t>(labels_[l_def].target));
        if (deflt) gen_scoped(*deflt);
        mark(l_done);
        return true;
    }

    int temp(size_t line) {
        const int limit = (holder_base_ < kHolderBase) ? 5 : REG_BUDGET;
        if (next_temp_ >= limit)
            err(line, ec::kBudget, "expression too complex: register budget " +
                      std::to_string(limit) +
                      " is exhausted; split the expression");
        return next_temp_++;
    }
    // A `full` value occupies a register PAIR; align the start to an even
    // slot so (reg, reg+1) never crosses a pair boundary.
    int full_temp(size_t line) {
        if (next_temp_ & 1) ++next_temp_;
        int d = temp(line);
        if (d + 1 >= REG_BUDGET)
            err(line, ec::kBudget, "expression too complex: full values need a register pair");
        (void)temp(line);          // reserve the fractional register
        return d;
    }
    // 2.7 linear-scan spill: park a live value in a frame slot and free its
    // register. The caller reloads it before use with IR_RELOAD. This is a
    // compile-time decision, deterministic and platform independent.
    uint32_t spill_value(int reg) {
        uint32_t s = slots(1);
        emit(make_inst(IR_SPILL, 0, R(reg), 0, static_cast<int64_t>(s)));
        return s;
    }
    int reload_value(uint32_t s, size_t line) {
        int d = temp(line);
        emit(make_inst(IR_RELOAD, R(d), 0, 0, static_cast<int64_t>(s)));
        return d;
    }
    // A slot is a variable (must not be written by an expression) when it is a
    // parameter slot or a register-slot local.
    bool is_var_slot(int r) const {
        return r >= static_cast<int>(holder_base_);
    }
    // Destination for an operation that would otherwise write in place: a
    // variable slot must never be clobbered, so such operations land in a
    // fresh temporary and the caller stores the result afterwards.
    // Copy a value OUT of its variable slot so it can be written in place.
    // Only used by conversions/unary paths that have no natural destination.
    Val own(Val v, size_t line) {
        if (!is_var_slot(v.reg)) return v;
        int d = (v.type == JType::Full) ? full_temp(line) : temp(line);
        emit(make_inst(IR_MOV_REG, R(d), R(v.reg), 0, 0));
        if (v.type == JType::Full)
            emit(make_inst(IR_MOV_REG, R(d + 1), R(v.reg + 1), 0, 0));
        next_temp_ = d + (v.type == JType::Full ? 2 : 1);
        return {d, v.type};
    }
    int dest_of(Val v, size_t line) {
        if (self_target_ >= 0 && v.reg == self_target_) {
            const int t = self_target_;
            self_target_ = -1;            // only the outermost operation
            return t;
        }
        return is_var_slot(v.reg) ? temp(line) : v.reg;
    }
    VarInfo alloc_var(JType type, size_t line) {
        const uint32_t need = (type == JType::Full) ? 2u : 1u;
        VarInfo vi;
        vi.type = type;
        if (next_var_ >= holder_base_ + need) {
            next_var_ -= need;
            vi.slot  = next_var_;
            vi.frame = false;
        } else {
            vi.slot  = slots(need);      // window exhausted: 2.7 frame fallback
            vi.frame = true;
        }
        (void)line;
        return vi;
    }
    // Assign to a local: a register slot takes a MOV; a frame slot a SPILL.
    // Which opcodes "just produced" their destination, i.e. the instruction is
    // the definition of v.reg and can be re-targeted at the variable slot. A
    // call, a LOAD or anything with side effects is excluded: re-targeting it
    // would move the side effect's destination, not a copy.
    static bool retargetable(uint8_t op) {
        switch (op) {
            case IR_MOV_IMM: case IR_MOV_IMM64:
            case IR_ADD: case IR_SUB: case IR_MUL: case IR_DIV: case IR_MOD:
            case IR_NEG: case IR_AND: case IR_OR: case IR_XOR: case IR_NOT:
            case IR_SHL: case IR_SHR: case IR_CMP: case IR_ICMP:
            case IR_RELOAD: case IR_MOV_REG:
                return true;
            default:
                return false;
        }
    }
    void require_mutable(const std::string& name, DiagPos p) const {
        auto it = vars_.find(name);
        if (it != vars_.end() && it->second.is_const_ref)
            err(p, ec::kType,
                "assignment to read-only const reference '" + name + "'");
    }
    void store_var(const VarInfo& vi, Val v, size_t line) {
        if (vi.ref_captured) {
            const int ptr = temp(line);
            emit(make_inst(IR_RELOAD, R(ptr), 0, 0, vi.ref_slot));
            emit(make_inst(IR_ADDR_STORE, R(v.reg), R(ptr), 0, 0));
            next_temp_ = ptr + 1;
            return;
        }
        if (vi.addressed) {
            auto st = make_inst(IR_STACK_STORE, R(v.reg), 0, 0, vi.addr_disp);
            st.flags = 1;                 // static byte displacement
            emit(st);
            return;
        }
        if (vi.frame) {
            emit(make_inst(IR_SPILL, 0, R(v.reg), 0, vi.slot));
            if (vi.type == JType::Full)
                emit(make_inst(IR_SPILL, 0, R(v.reg + 1), 0, vi.slot + 1));
            return;
        }
        if (v.reg != static_cast<int>(vi.slot)) {
            // `int i = 0` used to emit MOV_IMM r0,0 then MOV_REG r14,r0. When
            // the value was just computed into a temporary, pointing that
            // instruction at the variable slot removes the copy -- and because
            // no label has been marked yet, nothing has to be relocated.
            if (!fn_->insts.empty() && vi.type != JType::Full) {
                IRInst& last = fn_->insts.back();
                if (last.dst == static_cast<uint8_t>(R(v.reg)) &&
                    reg_index(last.dst) == reg_index(R(v.reg)) &&
                    retargetable(last.opcode)) {
                    last.dst = static_cast<uint8_t>(R(vi.slot));
                    return;
                }
            }
            emit(make_inst(IR_MOV_REG, R(vi.slot), R(v.reg), 0, 0));
        }
        if (vi.type == JType::Full && v.reg + 1 != static_cast<int>(vi.slot + 1))
            emit(make_inst(IR_MOV_REG, R(vi.slot + 1), R(v.reg + 1), 0, 0));
        (void)line;
    }
    uint32_t slots(uint32_t n) {
        uint32_t s = next_slot_;
        next_slot_ += n;
        return s;
    }
    void emit_mov_imm(int d, int64_t v, bool wide) {
        emit(make_inst(wide ? IR_MOV_IMM64 : IR_MOV_IMM, R(d), 0, 0, v));
    }

    // Implicit conversions INSIDE the floating family (C-like usual
    // conversions): f32 <-> f64, and f32 -> full. int <-> float stays a
    // compile error so a silent precision change never happens by accident.
    Val coerce(Val v, JType want, DiagPos line, const std::string& where) {
        if (same_kind(v.type, want)) {
            // Keep the declared type: `str s = \`hi\`` must be a str, not an
            // valt that merely looks like one.
            return {v.reg, want};
        }
        // A widening/narrowing conversion writes in place, so a variable read
        // (holder slot) must be copied out first -- otherwise `float y = x`
        // would rewrite `x` itself.
        v = own(v, line.line);
        if (v.type == JType::Float32 && want == JType::Float) {
            emit(make_inst(IR_F32_TO_F64, R(v.reg), R(v.reg), 0, 0));
            return {v.reg, JType::Float};
        }
        if (v.type == JType::Float && want == JType::Float32) {
            emit(make_inst(IR_F32_FROM_F64, R(v.reg), R(v.reg), 0, 0));
            return {v.reg, JType::Float32};
        }
        if (v.type == JType::Float32 && want == JType::Full) {
            emit(make_inst(IR_F32_TO_F64, R(v.reg), R(v.reg), 0, 0));
            int d = full_temp(line.line);
            emit(make_inst(IR_FULL_FROM_F64, R(d), R(v.reg), 0, 0));
            next_temp_ = d + 2;
            return {d, JType::Full};
        }
        err(line, ec::kType, where + " expects " + jtype_name(want) +
                  ", got " + jtype_name(v.type));
    }

    // ---- expression generation -----------------------------------------
    // Result always ends up in slot `ret`, with next_temp_ == ret + 1.
    // `base` is the first register this subexpression may use; everything
    // below it stays alive (whitepaper 2.7 explicit spill discipline).
    // Comparison flag encoding shared by FCMP / F32_CMP / FULL_CMP.
    static uint8_t cmp_flag(const std::string& rop) {
        if (rop == "!=")  return 1;
        if (rop == "<")   return 2;
        if (rop == "<=")  return 3;
        if (rop == ">")   return 4;
        if (rop == ">=")  return 5;
        if (rop == "<=>") return 6;
        return 0;                                   // "=="
    }
    static bool is_float_type(JType t) {
        return t == JType::Float || t == JType::Float32 || t == JType::Full;
    }
    // Static type probe: decide whether a subtree is in the float family
    // WITHOUT evaluating it, so side-effecting children are never emitted twice.
    bool looks_float(const Expr& x) const {
        if (x.kind == ExprKind::F64Lit || x.kind == ExprKind::F32Lit ||
            x.kind == ExprKind::FullLit) return true;
        if (x.kind == ExprKind::Var) {
            auto it = vars_.find(x.name);
            return it != vars_.end() && is_float_type(it->second.type);
        }
        if (x.kind == ExprKind::Call) {
            auto it = sigs_.find(x.name);
            return it != sigs_.end() && is_float_type(it->second.ret);
        }
        if (x.kind == ExprKind::Binary)
            return looks_float(*x.a) || looks_float(*x.b);
        if (x.kind == ExprKind::Unary) return looks_float(*x.a);
        if (x.kind == ExprKind::Index) return looks_float(*x.a);
        return false;
    }

    Val eval_string_op(const Expr& e, int base) {
        next_temp_ = base;
        Val a = eval(*e.a, base);
        Val b = eval(*e.b, a.reg + 1);
        // A `full` value is a register pair; keep the fractional half alive
        // until the service instruction runs, then put the result above it.
        if (b.type == JType::Full) next_temp_ = b.reg + 2;
        int d = temp(e.line);
        // A string value is appended as-is; formatting is only for scalars.
        // Without this branch a str went through the int formatter and printed
        // its handle value.
        const bool append = e.op == "$cat" || b.type == JType::Str;
        auto inst = make_inst(append ? IR_STR_APPEND : IR_STR_FMT,
                              R(d), R(a.reg), R(b.reg), 0);
        if (e.op == "$fmt" && !append) {
            if (b.type == JType::Valt)
                err({e.line, e.col}, ec::kType,
                    "valt has no text form: a pool handle is not a value "
                    "(index it, or convert the entry with to_int)");
            // flags select the scalar formatter (see IR_STR_FMT).
            inst.flags = b.type == JType::Float   ? 1
                       : b.type == JType::Float32 ? 2
                       : b.type == JType::Full    ? 3
                       : b.type == JType::Bool    ? 4 : 0;
        }
        emit(inst);
        next_temp_ = d + 1;
        return {d, JType::Str};       // concatenation / formatting yields a str
    }

    Val eval(const Expr& e, int base, int forced = -1) {
        next_temp_ = base;
        switch (e.kind) {
            case ExprKind::IntLit: {
                int d = temp(e.line);
                emit_mov_imm(d, e.ival, true);
                return {d, JType::Int};
            }
            case ExprKind::BoolLit: {
                int d = temp(e.line);
                emit_mov_imm(d, e.bval ? 1 : 0, false);
                return {d, JType::Bool};
            }
            case ExprKind::F64Lit: {
                int d = temp(e.line);
                emit_mov_imm(d, e.ival, true);   // bit pattern, integer-only VM
                next_temp_ = d + 1;
                return {d, JType::Float};
            }
            case ExprKind::F32Lit: {
                int d = temp(e.line);
                emit_mov_imm(d, e.ival, true);   // binary32 bits, zero-extended
                next_temp_ = d + 1;
                return {d, JType::Float32};
            }
            case ExprKind::FullLit: {
                // Exact decimal -> Q64.64 was done in the lexer: hi in ival,
                // fraction bits in ival2. Emitting both halves avoids the f64
                // round-trip (0.1full used to become 0.10000000000000001full).
                int d = full_temp(e.line);
                emit_mov_imm(d, e.ival, true);
                emit_mov_imm(d + 1, e.ival2, true);
                next_temp_ = d + 2;
                return {d, JType::Full};
            }
            case ExprKind::StrLit: {
                // 符号篇 5: a backquoted string is a pool-backed byte block.
                // Its value is a handle to that block (`valt`), so it
                // can be indexed but not added to an integer.
                // The bytes go to the read-only DATA section once; the code
                // carries an offset. A 20-byte literal used to cost 3 MOV_IMM64
                // + 3 STORE, now it costs one instruction and 20 bytes of data.
                const std::string& s = e.name;
                while (out_.data.size() % 8 != 0) out_.data.push_back(0);
                const uint32_t off = static_cast<uint32_t>(out_.data.size());
                out_.data.insert(out_.data.end(), s.begin(), s.end());
                out_.data.push_back(0);
                int d = temp(e.line);
                // imm = offset; the length is the run up to the NUL, which the
                // data section always contains.
                emit(make_inst(IR_STR_LIT, R(d), 0, 0,
                               static_cast<int64_t>(off)));
                next_temp_ = d + 1;
                // A string literal is a `str`: that is what lets operators on
                // it be resolved through the @logic table.
                return {d, JType::Str};
            }
            case ExprKind::ArrayLit: {
                // `{1, 2, 3}` as an argument: an int64 slot array, allocated
                // fresh and filled element by element. Its type is `valt` and
                // its length is the number of elements (alen reads it back).
                // Element type is int64 (the only array element kind today).
                const int h = temp(e.line);
                emit(make_inst(IR_POOL_ALLOC, R(h), alloc_src1(4, HT_INT), 0,
                               static_cast<int64_t>(e.args.size()) * 8));
                next_temp_ = h + 1;
                const uint32_t hs = spill_value(h);
                for (size_t i = 0; i < e.args.size(); ++i) {
                    Val v = eval(*e.args[i], temp_base_);
                    v = coerce(v, JType::Int, {e.args[i]->line, e.args[i]->col},
                               "array element " + std::to_string(i + 1));
                    const int rh = reload_value(hs, e.line);
                    emit(make_inst(IR_STORE, 0, R(rh), R(v.reg),
                                   static_cast<int64_t>(i) * 8));
                }
                const int rd = reload_value(hs, e.line);
                return {rd, JType::Valt};
            }
            case ExprKind::New: {
                // `new ts[2](...)`: descriptor 2 of the type list `ts`. The
                // index is a compile-time constant, so this resolves to a plain
                // `new Class(...)` and needs no descriptor table.
                std::string cls_name = e.name;
                if (e.new_indexed) {
                    use_feature(FEAT_CIT, "new on a type list", {e.line, e.col});
                    auto tv = vars_.find(e.name);
                    if (tv == vars_.end() || !tv->second.is_typelist)
                        err({e.line, e.col}, ec::kType,
                            "'new " + e.name + "[...]' needs a type[] list");
                    const auto& list = tv->second.tlist;
                    if (e.ival < 0 || static_cast<size_t>(e.ival) >= list.size())
                        err({e.line, e.col}, ec::kType,
                            "descriptor index " + std::to_string(e.ival) +
                            " is out of range for '" + e.name + "' (" +
                            std::to_string(list.size()) + " entries)");
                    cls_name = list[static_cast<size_t>(e.ival)];
                }
                // `new t(...)` where `t` is a `type` value: resolve the class
                // name the descriptor holds (statically, for now).
                if (!class_of(cls_name) && e.dispatch_seq < 0) {
                    auto tv = vars_.find(e.name);
                    if (tv != vars_.end() && tv->second.type == JType::Type) {
                        use_feature(FEAT_CIT, "new on a type value", {e.line, e.col});
                        if (class_of(tv->second.cls))
                            cls_name = tv->second.cls;
                        else
                            err({e.line, e.col}, ec::kType,
                                "'" + tv->second.cls + "' is not a class: cit "
                                "descriptors of builtin types cannot build objects");
                    }
                }
                const JClass* c = class_of(cls_name);
                if (!c) err({e.line, e.col}, ec::kUndecl,
                            "unknown class '" + cls_name + "'");
                if (e.args.size() > c->fields.size())
                    err({e.line, e.col}, ec::kArgs,
                        "class '" + cls_name + "' has " +
                        std::to_string(c->fields.size()) + " fields");
                // Arguments are evaluated and parked BEFORE the block exists:
                // `eval` reuses the temporary window, so an argument evaluated
                // after the allocation would land on the handle itself.
                std::vector<uint32_t> parked;
                for (size_t i = 0; i < e.args.size(); ++i) {
                    Val v = eval(*e.args[i], temp_base_);
                    v = coerce(v, c->fields[i].type, {e.line, e.col},
                               "field '" + c->fields[i].name + "'");
                    parked.push_back(spill_value(v.reg));
                }
                const int d = temp(e.line);
                // One pool block of 8 bytes per field; the allocator hands out
                // zeroed bytes, so an unset field reads as 0. src1 is the
                // allocation FORM: 4 = frag (default), 0 = `~> [nofrag]`.
                // Even a field-less @valt container needs a real handle to act
                // as its `this` valt body, so allocate at least one 8-byte slot.
                emit(make_inst(IR_POOL_ALLOC, R(d),
                               alloc_src1(e.new_frag ? 4 : 0, HT_OBJ), 0,
                               static_cast<int64_t>(c->fields.size() > 0
                                                        ? c->fields.size() * 8
                                                        : 8)));
                next_temp_ = d + 1;
                for (size_t i = 0; i < parked.size(); ++i) {
                    const int vr = reload_value(parked[i], e.line);
                    emit(make_inst(IR_STORE, 0, R(d), R(vr),
                                   static_cast<int64_t>(i) * 8));
                }
                return {d, JType::Obj, c->name};
            }
            case ExprKind::Member: {
                Val b = eval(*e.a, base);
                const JClass* c = class_of(b.cls);
                if (!c) err({e.line, e.col}, ec::kType,
                            "field access needs an object");
                const int fi = field_index(c, e.name);
                if (fi < 0) err({e.line, e.col}, ec::kUndecl,
                                "class '" + b.cls + "' has no field '" + e.name + "'");
                const int d = temp(e.line);
                emit(make_inst(IR_LOAD, R(d), R(b.reg), 0, fi * 8));
                next_temp_ = d + 1;
                return {d, c->fields[fi].type};
            }
            case ExprKind::MethodCall: {
                Val b = eval(*e.a, base);
                const JClass* c = class_of(b.cls);
                if (!c) err({e.line, e.col}, ec::kType,
                            "method call needs an object");
                const std::string fn = c->name + "$" + e.name;
                if (!sigs_.count(fn)) {
                    return call_template_method(c, e.name, b.reg, e.args,
                                                e.line, base);
                }
                return call_with_this(fn, b.reg, e.args, e.line, base);
            }
            case ExprKind::Index: {
                // `ts[1]` where `ts` is a type list: the result is a descriptor,
                // not a value, so it folds at compile time and never touches a
                // register. Only a constant index can name a type.
                if (e.a && e.a->kind == ExprKind::Var) {
                    auto tl = vars_.find(e.a->name);
                    if (tl != vars_.end() && tl->second.is_typelist) {
                        if (e.b->kind != ExprKind::IntLit)
                            err({e.b->line, e.b->col}, ec::kType,
                                "a type list needs a constant index (there is no "
                                "runtime descriptor table)");
                        const auto& list = tl->second.tlist;
                        if (e.b->ival < 0 || static_cast<size_t>(e.b->ival) >= list.size())
                            err({e.line, e.col}, ec::kType,
                                "descriptor index " + std::to_string(e.b->ival) +
                                " is out of range for '" + e.a->name + "' (" +
                                std::to_string(list.size()) + " entries)");
                        Val t;
                        t.type = JType::Type;
                        t.cls = list[static_cast<size_t>(e.b->ival)];
                        return t;
                    }
                }
                // v2 stack array: a proven frame-local valt subscript read
                // binds to the contiguous stack area (one indexed load) instead
                // of the handle->Block->data chain.
                const bool stack_read =
                    e.a && e.a->kind == ExprKind::Var && is_stack_var(e.a->name);
                Val a = eval(*e.a, base);
                // `valt p[i]` indexes an 8-byte slot; `str s[i]` indexes a
                // BYTE (returns the unsigned char, 0..255). The handle type is
                // passed through the LOAD flags so the runtime can reject a
                // mistyped handle instead of reading it through the wrong lens.
                const bool is_str = (a.type == JType::Str);
                if (a.type != JType::Valt && a.type != JType::Str)
                    err({e.line, e.col}, ec::kType,
                        std::string("index base expects valt or str, got ") +
                            jtype_name(a.type));
                int d = temp(e.line);
                if (e.b->kind == ExprKind::IntLit && e.b->ival >= 0) {
                    if (stack_read && !is_str) {
                        // Static subscript folds into the base disp; flags&1
                        // signals "no index register" to the emitter.
                        auto ld = make_inst(IR_STACK_LOAD, R(d),
                                            static_cast<uint8_t>(stack_id(e.a->name)),
                                            0, stack_disp(e.a->name) + e.b->ival * 8);
                        ld.flags = 1;
                        emit(ld);
                    } else if (is_str) {
                        auto lb = make_inst(IR_LOAD_BYTE, R(d), R(a.reg), 0,
                                            e.b->ival);
                        lb.flags = HT_STR;
                        emit(lb);
                    } else {
                        auto ld = make_inst(IR_LOAD, R(d), R(a.reg), 0,
                                            e.b->ival * 8);
                        ld.flags = HT_INT;
                        emit(ld);
                    }
                } else {
                    // Dynamic subscript: imm = -1 selects src2 as the offset.
                    uint32_t sa = spill_value(a.reg);
                    Val idx = eval(*e.b, base);
                    require_type(idx.type, JType::Int, {e.line, e.col}, "subscript");
                    int rh = reload_value(sa, e.line);
                    int off = temp(e.line);
                    if (!is_str) {
                        // Compile-time constant shift: emit SHL with an
                        // immediate operand instead of materialising a
                        // register holding 3. This is exactly the "let the
                        // compiler do more at build time" principle: the
                        // runtime translator can then inline the shift
                        // without needing CL (rcx), and one IR is saved.
                        auto sh = make_inst(IR_SHL, R(off), R(idx.reg), 0, 3);
                        sh.flags = 1;                   // shift amount is `imm`
                        emit(sh);
                    } else {
                        emit(make_inst(IR_MOV_REG, R(off), R(idx.reg), 0, 0));
                    }
                    if (stack_read && !is_str) {
                        // Stack array: src1 = array id, src2 = byte-offset reg,
                        // imm = base disp. One indexed load from the RAM area.
                        auto ld = make_inst(IR_STACK_LOAD, R(d),
                                            static_cast<uint8_t>(stack_id(e.a->name)),
                                            R(off), stack_disp(e.a->name));
                        emit(ld);
                    } else if (is_str) {
                        auto lb = make_inst(IR_LOAD_BYTE, R(d), R(rh), R(off), -1);
                        lb.flags = HT_STR;
                        emit(lb);
                    } else {
                        auto ld = make_inst(IR_LOAD, R(d), R(rh), R(off), -1);
                        ld.flags = HT_INT;
                        emit(ld);
                    }
                }
                next_temp_ = d + 1;
                return {d, JType::Int};
            }
            case ExprKind::Var: {
                auto fit = vars_.find(e.name);
                if (fit == vars_.end() && cur_class_ && has_this_) {
                    // A bare field name inside a method reads through `this`.
                    const int fi = field_index(cur_class_, e.name);
                    if (fi >= 0) {
                        Val th = this_val(e.line);
                        const int d = temp(e.line);
                        emit(make_inst(IR_LOAD, R(d), R(th.reg), 0, fi * 8));
                        next_temp_ = d + 1;
                        return {d, cur_class_->fields[fi].type};
                    }
                }
                auto it = vars_.find(e.name);
                if (it == vars_.end())
                    err({e.line, e.col}, ec::kUndecl, "undeclared variable '" + e.name + "'");
                if (it->second.ref_captured) {
                    const int ptr = temp(e.line);
                    emit(make_inst(IR_RELOAD, R(ptr), 0, 0,
                                   it->second.ref_slot));
                    const int d = temp(e.line);
                    emit(make_inst(IR_ADDR_LOAD, R(d), R(ptr), 0, 0));
                    next_temp_ = d + 1;
                    return {d, it->second.type};
                }
                if (it->second.addressed) {
                    int d = temp(e.line);
                    auto ld = make_inst(IR_STACK_LOAD, R(d), 0, 0,
                                        it->second.addr_disp);
                    ld.flags = 1;
                    emit(ld);
                    next_temp_ = d + 1;
                    return {d, it->second.type, it->second.cls};
                }
                if (!it->second.frame) {
                    // Register slot: a read emits NOTHING and consumes NO
                    // temporary. Consumers that need to write allocate a fresh
                    // temporary (dest_of), so the variable is never clobbered.
                    return {static_cast<int>(it->second.slot), it->second.type,
                            it->second.cls};
                }
                if (it->second.type == JType::Full) {
                    int d = full_temp(e.line);
                    emit(make_inst(IR_RELOAD, R(d), 0, 0,
                                   static_cast<int64_t>(it->second.slot)));
                    emit(make_inst(IR_RELOAD, R(d + 1), 0, 0,
                                   static_cast<int64_t>(it->second.slot + 1)));
                    next_temp_ = d + 2;
                    return {d, JType::Full};
                }
                int d = temp(e.line);
                emit(make_inst(IR_RELOAD, R(d), 0, 0,
                               static_cast<int64_t>(it->second.slot)));
                // The class name has to survive the spill: without it a field
                // access or method call on a frame-resident object cannot be
                // resolved (`method call needs an object`).
                return {d, it->second.type, it->second.cls};
            }
            case ExprKind::Unary: {
                // Logic-function operators (`&x`, `*p`, `++x`, `x++`): resolved
                // at compile time into direct CALLs, inline arithmetic, or
                // typed-address IR. No runtime dispatch.
                if (e.op == "&") {
                    if (e.a->kind == ExprKind::Var) {
                        auto it = vars_.find(e.a->name);
                        if (it == vars_.end() || !it->second.addressed ||
                            it->second.type == JType::Full)
                            err({e.line, e.col}, ec::kOper,
                                "address-of needs a stack-addressed scalar variable");
                        int d = temp(e.line);
                        emit(make_inst(IR_ADDR_OF, R(d), 0, 0,
                                       it->second.addr_disp));
                        next_temp_ = d + 1;
                        return {d, JType::Ptr, jtype_name(it->second.type)};
                    }
                    if (e.a->kind == ExprKind::Index) {
                        Val b = eval(*e.a->a, base);
                        require_type(b.type, JType::Valt, {e.line, e.col},
                                     "address-of pool element");
                        Val ix = eval(*e.a->b, base);
                        require_type(ix.type, JType::Int, {e.line, e.col},
                                     "address-of pool element");
                        int d = temp(e.line);
                        emit(make_inst(IR_POOL_ADDR, R(d), R(b.reg), R(ix.reg), -1));
                        next_temp_ = d + 1;
                        return {d, JType::Ptr, "valt"};
                    }
                    err({e.line, e.col}, ec::kOper,
                        "address-of needs a variable or a valt subscript");
                }
                Val a = eval(*e.a, base);
                if (e.op == "*") {
                    if (a.type == JType::Ptr || a.type == JType::TabValtPtr) {
                        int d = temp(e.line);
                        if (a.type == JType::TabValtPtr) {
                            // `tab_valt*` holds a pool handle directly; '*'
                            // reads the first slot (read-only pool info).
                            auto ld = make_inst(IR_LOAD, R(d), R(a.reg), 0, 0);
                            ld.flags = HT_INT;
                            emit(ld);
                            next_temp_ = d + 1;
                            return {d, JType::Int};
                        }
                        auto ld = make_inst(IR_ADDR_LOAD, R(d), R(a.reg), 0, 0);
                        JType vt = JType::Int;
                        if (a.cls == "str") { ld.flags = HT_STR; vt = JType::Str; }
                        else if (a.cls == "valt") { ld.flags = HT_INT; vt = JType::Valt; }
                        emit(ld);
                        next_temp_ = d + 1;
                        return {d, vt, a.cls};
                    }
                    if (a.type == JType::Obj) {
                        const std::string* fn = nullptr;
                        auto ct = class_logic_.find(a.cls);
                        if (ct != class_logic_.end()) {
                            auto ot = ct->second.find(e.op);
                            if (ot != ct->second.end()) fn = &ot->second;
                        }
                        if (!fn)
                            err({e.line, e.col}, ec::kOper,
                                "operator '*' is not defined for class '" +
                                a.cls + "' (no @logic binding)");
                        return emit_logic_call1(*fn, a, e.line);
                    }
                    err({e.line, e.col}, ec::kOper,
                        "unary '*' expects a pointer or an object with @logic binding");
                }
                if (e.op == "++" || e.op == "post++") {
                    if (a.type == JType::Obj) {
                        const std::string* fn = nullptr;
                        auto ct = class_logic_.find(a.cls);
                        if (ct != class_logic_.end()) {
                            auto ot = ct->second.find(e.op);
                            if (ot != ct->second.end()) fn = &ot->second;
                        }
                        if (!fn)
                            err({e.line, e.col}, ec::kOper,
                                "operator '" + e.op + "' is not defined for class '" +
                                a.cls + "' (no @logic binding)");
                        return emit_logic_call1(*fn, a, e.line);
                    }
                    if (a.type == JType::Int) {
                        // Built-in implicit @logic for int, folded at compile
                        // time: prefix returns the new value, "post++" returns
                        // the old one.
                        if (e.a->kind != ExprKind::Var)
                            err({e.line, e.col}, ec::kOper,
                                "unary '" + e.op + "' needs a variable");
                        require_mutable(e.a->name, {e.line, e.col});
                        auto it = vars_.find(e.a->name);
                        if (it == vars_.end())
                            err({e.line, e.col}, ec::kUndecl,
                                "unary '" + e.op + "' on undeclared '" +
                                e.a->name + "'");
                        int old = -1;
                        if (e.op == "post++") {
                            old = temp(e.line);
                            emit(make_inst(IR_MOV_REG, R(old), R(a.reg), 0, 0));
                        }
                        const int d = dest_of(a, e.line);
                        auto inc = make_inst(IR_ADD, R(d), R(a.reg), 0, 1);
                        inc.flags = 1;                 // immediate RHS = 1
                        emit(inc);
                        store_var(it->second, {d, JType::Int}, e.line);
                        next_temp_ = d + 1;
                        return e.op == "post++" ? Val(old, JType::Int)
                                                : Val(d, JType::Int);
                    }
                    err({e.line, e.col}, ec::kOper,
                        "unary '" + e.op + "' has no @logic binding for " +
                        std::string(jtype_name(a.type)));
                }
                if (e.op == "-") {
                    // The source must be captured BEFORE choosing the
                    // destination: dest_of() may hand out a temporary whose
                    // number would otherwise overwrite a.reg and turn this
                    // into a no-op on the wrong slot.
                    const int src = a.reg;
                    if (a.type == JType::Int) {
                        a.reg = forced >= 0 ? forced : dest_of(a, e.line);
                        emit(make_inst(IR_NEG, R(a.reg), R(src), 0, 0));
                    } else if (a.type == JType::Float ||
                               a.type == JType::Float32) {
                        // IEEE-754 negation is an exact sign-bit flip.
                        a.reg = dest_of(a, e.line);
                        auto ni = make_inst(IR_FNEG, R(a.reg), R(src), 0, 0);
                        ni.flags = (a.type == JType::Float32) ? 1 : 0;
                        emit(ni);
                    } else if (a.type == JType::Full) {
                        a.reg = dest_of(a, e.line);
                        emit(make_inst(IR_FULL_NEG, R(a.reg), R(src), 0, 0));
                    } else {
                        err({e.line, e.col}, ec::kType, "unary '-' expects int, f32, f64 or full");
                    }
                } else {
                    require_type(a.type, JType::Bool, {e.line, e.col}, "unary '!'");
                    const int src = a.reg;
                    a.reg = dest_of(a, e.line);
                    int one = temp(e.line);
                    emit_mov_imm(one, 1, false);
                    emit(make_inst(IR_XOR, R(a.reg), R(src), R(one), 0));
                }
                next_temp_ = a.reg + (a.type == JType::Full ? 2 : 1);
                return a;
            }
            case ExprKind::Call: return eval_call(e, base);
            case ExprKind::Lambda: {
                // A lambda used as a VALUE: a one-element closure block holding
                // the function index. Static STORE keeps the value in src2
                // (docs: see IR_STORE in runtime.cpp), not in dst.
                const std::string fn = add_lambda(e);
                const size_t ncap = e.caps.size();
                const int d = temp(e.line);
                emit(make_inst(IR_POOL_ALLOC, R(d), alloc_src1(4, HT_ENV), 0,
                               static_cast<int64_t>((ncap + 1) * 8)));
                const int idx = temp(e.line);
                emit_mov_imm(idx, sigs_.at(fn).index, false);
                emit(make_inst(IR_STORE, 0, R(d), R(idx), 0));
                for (size_t ci = 0; ci < ncap; ++ci) {
                    const bool by_ref = !e.caps[ci].empty() && e.caps[ci][0] == '&';
                    const std::string bare = by_ref ? e.caps[ci].substr(1) : e.caps[ci];
                    auto cv = vars_.find(bare);
                    if (cv == vars_.end())
                        err({e.line, e.col}, ec::kType,
                            "captured name '" + bare + "' is not in scope");
                    int vr = 0;
                    if (by_ref) {
                        vr = temp(e.line);
                        emit(make_inst(IR_ADDR_OF, R(vr), 0, 0,
                                       cv->second.addr_disp));
                        next_temp_ = vr + 1;
                    } else {
                        vr = cv->second.frame
                                 ? reload_value(cv->second.slot, e.line)
                                 : static_cast<int>(cv->second.slot);
                    }
                    emit(make_inst(IR_STORE, 0, R(d), R(vr),
                                   static_cast<int64_t>((ci + 1) * 8)));
                }
                next_temp_ = d + 1;
                return {d, JType::Valt};
            }
            case ExprKind::StrInterp:
                err({e.line, e.col}, ec::kInternal, "unexpanded string interpolation");
            case ExprKind::Binary: {
                if (e.op == "$cat" || e.op == "$fmt")
                    return eval_string_op(e, base);
                if (e.op == "&&" || e.op == "||") return eval_short_circuit(e, base);
                // f64 / full arithmetic uses dedicated opcodes. Both operands
                // are materialised in fresh temporaries (no 2.7 spill of a
                // register PAIR), then consumed by one deterministic opcode.
                // Shifts are integer-only; don't let a float operand pull the
                // expression into the float path and produce a worse message.
                const bool int_only_op = (e.op == "<<" || e.op == ">>");
                if (!int_only_op && (looks_float(*e.a) || looks_float(*e.b))) {
                    next_temp_ = base;
                    Val pa = eval(*e.a, base);
                    if (is_float_type(pa.type)) {
                        // 2.7: park the LHS in frame slots BEFORE evaluating
                        // the RHS. A CALL inside the RHS reloads its arguments
                        // into r0.. and would otherwise overwrite the still
                        // live operand (a `full` operand is a whole pair).
                        const bool pair = (pa.type == JType::Full);
                        const uint32_t sa = spill_value(pa.reg);
                        uint32_t sb_slot = 0;
                        if (pair) sb_slot = spill_value(pa.reg + 1);
                        const int rhs_base = base + (pair ? 2 : 1);
                        Val pb = eval(*e.b, rhs_base);
                        next_temp_ = base;
                        const int ra = reload_value(sa, e.line);
                        if (pair) (void)reload_value(sb_slot, e.line);
                        pa = {ra, pa.type};
                        // C-like usual conversions inside the float family:
                        // f32 meets f64 -> both f64; everything else must match.
                        if (pa.type == JType::Float32 && pb.type == JType::Float)
                            pa = coerce(pa, JType::Float, {e.line, e.col}, "operator " + e.op);
                        else if (pa.type == JType::Float && pb.type == JType::Float32)
                            pb = coerce(pb, JType::Float, {e.line, e.col}, "operator " + e.op);
                        if (pb.type != pa.type)
                            err({e.line, e.col}, ec::kType, "operator " + e.op +
                                        " requires operands of the same type");
                        const uint8_t fop = e.op == "+" ? IR_FADD :
                                            e.op == "-" ? IR_FSUB :
                                            e.op == "*" ? IR_FMUL :
                                            e.op == "/" ? IR_FDIV : 0;
                        const uint8_t sop = e.op == "+" ? IR_F32_ADD :
                                            e.op == "-" ? IR_F32_SUB :
                                            e.op == "*" ? IR_F32_MUL :
                                            e.op == "/" ? IR_F32_DIV : 0;
                        const uint8_t hop = e.op == "+" ? IR_FULL_ADD :
                                            e.op == "-" ? IR_FULL_SUB :
                                            e.op == "*" ? IR_FULL_MUL :
                                            e.op == "/" ? IR_FULL_DIV :
                                            e.op == "==" || e.op == "!=" ||
                                            e.op == "<"  || e.op == ">"  ||
                                            e.op == "<=" || e.op == ">=" ||
                                            e.op == "<=>" ? IR_FULL_CMP : 0;
                        // Every float/full opcode reads BOTH source operands
                        // into locals before writing the result, so dst may
                        // alias the LHS. That is what keeps a full comparison
                        // (two pairs) inside the C=8 budget.
                        if (fop && pa.type == JType::Float) {
                            const int d = dest_of(pa, e.line);
                            emit(make_inst(fop, R(d), R(pa.reg), R(pb.reg), 0));
                            next_temp_ = d + 1;
                            return {d, JType::Float};
                        }
                        if (sop && pa.type == JType::Float32) {
                            const int d = dest_of(pa, e.line);
                            emit(make_inst(sop, R(d), R(pa.reg), R(pb.reg), 0));
                            next_temp_ = d + 1;
                            return {d, JType::Float32};
                        }
                        if (hop && pa.type == JType::Full) {
                            const bool is_cmp = (hop == IR_FULL_CMP);
                            const int d = dest_of(pa, e.line);
                            auto fi = make_inst(hop, R(d), R(pa.reg), R(pb.reg), 0);
                            if (is_cmp) fi.flags = cmp_flag(e.op);
                            emit(fi);
                            next_temp_ = d + (is_cmp ? 1 : 2);
                            // Comparisons produce bool, like the int paths.
                            return is_cmp ? Val{d, JType::Bool} : Val{d, JType::Full};
                        }
                        if (pa.type == JType::Float || pa.type == JType::Float32) {
                            const std::string& rop = e.op;
                            if (rop != "==" && rop != "!=" && rop != "<" &&
                                rop != "<=" && rop != ">" && rop != ">=")
                                err({e.line, e.col}, ec::kOper, "unsupported operator '" + e.op +
                                            "' for " + jtype_name(pa.type));
                            const int d = pa.reg;
                            auto ci = make_inst(
                                pa.type == JType::Float32 ? IR_F32_CMP : IR_FCMP,
                                R(d), R(pa.reg), R(pb.reg), 0);
                            ci.flags = cmp_flag(rop);
                            emit(ci);
                            next_temp_ = d + 1;
                            return Val{d, JType::Bool};
                        }
                        err({e.line, e.col}, ec::kOper, "unsupported operator '" + e.op +
                                    "' for " + jtype_name(pa.type));
                    }
                }
                Val a = eval(*e.a, base);

                // Fold an integer literal into the operation: `x + 3` becomes
                // one LEA, `x * 3` one IMUL, `x < 3` one CMP -- instead of
                // materialising 3 into a register first. INT32_MIN is excluded
                // because its negation does not fit the disp32/imm32 slot.
                const bool div_by_const = (e.op == "/" || e.op == "%") &&
                                          e.b->kind == ExprKind::IntLit &&
                                          e.b->ival != 0;
                if (e.b->kind == ExprKind::IntLit &&
                    a.type == JType::Int &&
                    e.b->ival > INT32_MIN && e.b->ival <= INT32_MAX &&
                    (e.op == "+" || e.op == "-" || e.op == "*" ||
                     div_by_const ||
                     e.op == "==" || e.op == "!=" || e.op == "<" ||
                     e.op == "<=" || e.op == ">" || e.op == ">=")) {
                    const int d = forced >= 0 ? forced : dest_of(a, e.line);
                    // `x / 2^k` is a shift plus a sign bias: three inline
                    // instructions instead of a ~40-cycle IDIV. The bias makes
                    // it truncate toward zero like C, not floor like `sar`.
                    if (e.op == "/" && e.b->ival > 0 &&
                        (e.b->ival & (e.b->ival - 1)) == 0) {
                        const int64_t c = e.b->ival;
                        int k = 0;
                        while ((int64_t(1) << k) < c) ++k;
                        // The sequence rewrites `d` several times, so it must
                        // not alias the dividend: `dest_of` would hand back the
                        // operand's own register and lose `x` on the first step.
                        // `forced` may be the dividend's own slot (`x = x / 4`
                        // from `x /= 4`), which would clobber `a.reg` on the
                        // first step; pick a disjoint temp in that case.
                        const int d = (forced >= 0 && forced != a.reg)
                                          ? forced : temp(e.line);
                        auto s1 = make_inst(IR_SHR, R(d), R(a.reg), 0, 63);
                        s1.flags = 1;                  // shift amount is `imm`
                        emit(s1);
                        auto m = make_inst(IR_AND, R(d), R(d), 0, c - 1);
                        m.flags = 1;                   // right operand is `imm`
                        emit(m);
                        emit(make_inst(IR_ADD, R(d), R(a.reg), R(d), 0));
                        auto s2 = make_inst(IR_SHR, R(d), R(d), 0, k);
                        s2.flags = 1;
                        emit(s2);
                        next_temp_ = d + 1;
                        return {d, JType::Int};
                    }
                    if (e.op == "+" || e.op == "-" || e.op == "*" ||
                        div_by_const) {
                        const uint8_t op = e.op == "+" ? IR_ADD
                                         : e.op == "-" ? IR_SUB
                                         : e.op == "*" ? IR_MUL
                                         : e.op == "/" ? IR_DIV : IR_MOD;
                        auto in = make_inst(op, R(d), R(a.reg), 0, e.b->ival);
                        in.flags = 1;               // right operand is `imm`
                        emit(in);
                        next_temp_ = d + 1;
                        return {d, JType::Int};
                    }
                    auto in = make_inst(IR_ICMP, R(d), R(a.reg), 0, e.b->ival);
                    in.flags = static_cast<uint8_t>(0x08 | cmp_flag(e.op));
                    emit(in);
                    next_temp_ = d + 1;
                    return {d, JType::Bool};
                }

                Val b = eval_binary_rhs(*e.b, a, base, e.line);

                // Two strings: `==` / `!=` are CONTENT comparison through the
                // str_cmp primitive (no library needed); other operators come
                // from the imported library's `@logic` binding, resolved here
                // into a direct CALL.
                if (a.type == JType::Str && b.type == JType::Str) {
                    if (e.op == "==" || e.op == "!=") {
                        // str_cmp yields -1/0/+1; `==` is cmp==0, `!=` is cmp!=0.
                        const int d = forced >= 0 ? forced : temp(e.line);
                        emit(make_inst(IR_STR_CMP, R(d), R(a.reg), R(b.reg), 0));
                        const int zero = temp(e.line);
                        emit_mov_imm(zero, 0, false);
                        auto m = make_inst(IR_ICMP, R(d), R(d), R(zero), 0);
                        m.flags = cmp_flag(e.op);   // 0 == "==", 1 == "!="
                        emit(m);
                        next_temp_ = d + 1;
                        return {d, JType::Bool};
                    }
                    // Built-in implicit @logic for str: `+` is content
                    // concatenation, `< <= > >=` are content comparisons;
                    // an explicit library @logic binding takes precedence.
                    auto lg = logic_.find(e.op);
                    if (lg != logic_.end())
                        return emit_logic_call(lg->second, a, b, e.line);
                    if (e.op == "+") {
                        const int d = forced >= 0 ? forced : temp(e.line);
                        emit(make_inst(IR_STR_CONCAT, R(d), R(a.reg), R(b.reg), 0));
                        next_temp_ = d + 1;
                        return {d, JType::Str};
                    }
                    if (e.op == "<" || e.op == "<=" || e.op == ">" || e.op == ">=") {
                        const int d = forced >= 0 ? forced : temp(e.line);
                        emit(make_inst(IR_STR_CMP, R(d), R(a.reg), R(b.reg), 0));
                        const int z = temp(e.line);
                        emit_mov_imm(z, 0, false);
                        auto m = make_inst(IR_ICMP, R(d), R(d), R(z), 0);
                        m.flags = cmp_flag(e.op);
                        emit(m);
                        next_temp_ = d + 1;
                        return {d, JType::Bool};
                    }
                    err({e.line, e.col}, ec::kOper,
                        "operator " + e.op + " is not defined for str "
                        "(no @logic binding)");
                }

                // Two objects: the operator comes from a class `@logic`
                // binding, keyed by the class name. This is what lets an
                // iterator class define `!=`, `++`, `*` for a range-for.
                if (a.type == JType::Obj && b.type == JType::Obj) {
                    const std::string* fn = nullptr;
                    auto ct = class_logic_.find(a.cls);
                    if (ct != class_logic_.end()) {
                        auto ot = ct->second.find(e.op);
                        if (ot != ct->second.end()) fn = &ot->second;
                    }
                    if (!fn)
                        err({e.line, e.col}, ec::kOper,
                            "operator " + e.op + " is not defined for class '" +
                            a.cls + "' (no @logic binding)");
                    return emit_logic_call(*fn, a, b, e.line);
                }

                // A pool entry address is an ADDRESS, not a number: only
                // identity comparison is defined. Everything else must go
                // through p[i] to read the entry it points at.
                if (a.type == JType::Valt || b.type == JType::Valt) {
                    if (a.type != b.type)
                        err({e.line, e.col}, ec::kType,
                            std::string("cannot combine valt with ") +
                            jtype_name(a.type == JType::Valt ? b.type : a.type));
                    if (e.op != "==" && e.op != "!=")
                        err({e.line, e.col}, ec::kOper,
                            "operator " + e.op + " is not defined for valt; "
                            "a pool entry address has no arithmetic "
                            "(use p[i] to read or write entries)");
                    return eval_compare(e.op, a.reg, b.reg, e.line, base);
                }

                if (e.op == "<<" || e.op == ">>") {   // IR_SHL / IR_SHR
                    require_type(a.type, JType::Int, {e.line, e.col}, "operator " + e.op);
                    require_type(b.type, JType::Int, {e.line, e.col}, "operator " + e.op);
                    const int d = forced >= 0 ? forced : dest_of(a, e.line);
                    emit(make_inst(e.op == "<<" ? IR_SHL : IR_SHR,
                                   R(d), R(a.reg), R(b.reg), 0));
                    next_temp_ = d + 1;
                    return {d, JType::Int};
                }
                const bool arith = (e.op == "+" || e.op == "-" || e.op == "*" ||
                                    e.op == "/" || e.op == "%");
                if (arith) {
                    require_type(a.type, JType::Int, {e.line, e.col}, "operator " + e.op);
                    require_type(b.type, JType::Int, {e.line, e.col}, "operator " + e.op);
                    uint8_t op = e.op == "+" ? IR_ADD : e.op == "-" ? IR_SUB :
                                 e.op == "*" ? IR_MUL : e.op == "/" ? IR_DIV : IR_MOD;
                    const int d = forced >= 0 ? forced : dest_of(a, e.line);
                    emit(make_inst(op, R(d), R(a.reg), R(b.reg), 0));
                    next_temp_ = d + 1;
                    return {d, JType::Int};
                }
                if (a.type != b.type || a.type == JType::Void)
                    err({e.line, e.col}, ec::kOper, "operator " + e.op + " requires two operands "
                                "of the same non-void type");
                if (e.op == "<=>") {           // appendix A: three-way compare
                    const int d = forced >= 0 ? forced : dest_of(a, e.line);
                    emit(make_inst(IR_CMP, R(d), R(a.reg), R(b.reg), 0));
                    next_temp_ = d + 1;
                    return {d, JType::Int};
                }
                return eval_compare(e.op, a.reg, b.reg, e.line, base);
            }
        }
        err({e.line, e.col}, ec::kInternal, "internal: unknown expression kind");
    }

    // 2.7 linear scan: keep the left operand resident while the right side is
    // evaluated; when the public budget is exhausted, the compiler explicitly
    // SPILLs the live value, restarts the register window at `base` and
    // RELOADs it. Nothing about this depends on the target platform.
    // Upper bound on how many slots a subexpression may touch from its base
    // register. Deliberately an OVER-estimate: too large only costs the spill,
    // too small would run the C=8 window dry and turn working code into an
    // "expression too complex" error.
    static int expr_regs(const Expr& e) {
        switch (e.kind) {
            case ExprKind::Call: {
                int w = 2;                       // argument window + result
                for (const auto& x : e.args) w += expr_regs(*x) + 1;
                return w;
            }
            case ExprKind::Unary:  return expr_regs(*e.a) + 1;
            case ExprKind::Binary: return std::max(expr_regs(*e.a),
                                                   expr_regs(*e.b) + 1) + 1;
            case ExprKind::Index:  return 4;
            default:               return 2;      // literal / variable
        }
    }
    // Only a CALL can reach into r0..r(n-1) and overwrite a live lhs, because
    // the call-argument window overlaps the expression window (2.7).
    static bool has_call(const Expr& e) {
        // A method call clobbers the whole argument window exactly like a
        // written call, so the lhs must be parked before it too.
        if (e.kind == ExprKind::Call || e.kind == ExprKind::MethodCall)
            return true;
        if (e.a && has_call(*e.a)) return true;
        if (e.b && has_call(*e.b)) return true;
        for (const auto& x : e.args) if (has_call(*x)) return true;
        return false;
    }

    Val eval_binary_rhs(const Expr& rhs, Val& a, int base, size_t line) {
        // Call-free rhs that fits above the lhs: evaluate it in place. The lhs
        // stays in its register, which removes a SPILL/RELOAD pair from every
        // binary operator -- the single most common IR shape.
        if (!has_call(rhs)) {
            // A variable lhs lives in the holder, above the whole expression
            // window, so the rhs may use that window from its base. A
            // temporary lhs must stay untouched, so the rhs starts above it.
            const int need = expr_regs(rhs);
            if (is_var_slot(a.reg)) {
                if (need <= REG_BUDGET) {
                    // The variable itself needs no temporary, but an OUTER
                    // expression may already hold live temporaries: start at
                    // the current watermark, never below it.
                    const int b0 = std::max(next_temp_, temp_base_);
                    return eval(rhs, b0);
                }
            } else if (a.reg + 1 + need <= REG_BUDGET) {
                return eval(rhs, a.reg + 1);
            }
        }
        // Otherwise park the lhs: a nested CALL would overwrite it. This is
        // exactly the compile-time explicit spill the 2.7 contract prescribes.
        uint32_t sa = spill_value(a.reg);
        Val b = eval(rhs, base);
        if (b.reg + 1 >= REG_BUDGET) {
            uint32_t sb = spill_value(b.reg);
            next_temp_ = base;
            int ra = reload_value(sa, line);
            int rb = reload_value(sb, line);
            a.reg = ra;
            return {rb, b.type};
        }
        a.reg = reload_value(sa, line);
        return b;
    }

    // Whitepaper 6.5: fold short-circuit evaluation into conditional branches
    // so no logic-stack operations are emitted for && / ||.
    Val eval_short_circuit(const Expr& e, int base) {
        Val a = eval(*e.a, base);
        require_type(a.type, JType::Bool, {e.line, e.col}, "operator " + e.op);
        size_t sc   = new_label();
        size_t done = new_label();
        emit_jump(e.op == "&&" ? IR_BRANCH_FALSE : IR_BRANCH_TRUE, R(a.reg), sc);

        // The lhs value has already been consumed by the branch above, so the
        // rhs may reuse the same register window from `base` (2.7).
        Val b = eval(*e.b, base);
        require_type(b.type, JType::Bool, {e.line, e.col}, "operator " + e.op);
        emit(make_inst(IR_TEST, R(a.reg), R(b.reg), 0, 0));  // booleanise rhs
        emit_jump(IR_JUMP, 0, done);
        mark(sc);
        emit_mov_imm(a.reg, e.op == "||" ? 1 : 0, false);
        mark(done);
        next_temp_ = a.reg + 1;
        return {a.reg, JType::Bool};
    }

    // CMP gives -1 / 0 / 1. Derive the six boolean relations without adding
    // new opcodes: (a != b) = CMP & 1, (a < b) = CMP == -1, and the rest by
    // swapping operands and/or toggling with XOR 1.
    // A relation is ONE IR instruction. IR_ICMP carries the relation in
    // `flags` and produces a bool, so the emitter can lower it to
    // `cmp` + `setcc`; deriving booleans from the three-way IR_CMP cost four
    // IR instructions and two service calls per `if`.
    Val eval_compare(const std::string& op, int a, int b, size_t line, int base) {
        (void)base;
        const int d = is_var_slot(a) ? temp(line) : a;
        auto inst = make_inst(IR_ICMP, R(d), R(a), R(b), 0);
        inst.flags = cmp_flag(op);
        emit(inst);
        next_temp_ = d + 1;
        return {d, JType::Bool};
    }

    // Explicit numeric conversions. Whitepaper v1.1 fixes the value model but
    // defines no cast syntax, so conversions are builtins in the same spirit as
    // alloc(n): to_int / to_f64 / to_f32 / to_full.
    Val eval_convert(const Expr& e, int base) {
        Val v = eval(*e.args[0], base);
        const DiagPos ln{e.line, e.col};
        v = own(v, e.line);          // conversions work in place
        const std::string& w = e.name;
        const JType want = w == "to_int"  ? JType::Int
                         : w == "to_f64"  ? JType::Float
                         : w == "to_f32"  ? JType::Float32
                                          : JType::Full;
        if (v.type == want) return v;
        if (v.type == JType::Void || v.type == JType::Error)
            err(ln, ec::kConvert, w + " needs a value");

        if (want == JType::Int) {
            // Address -> integer is the explicit FFI escape hatch (the ABI sees
            // a handle). It is never implicit: `int x = alloc(n)` is an error.
            if (v.type == JType::Valt) { next_temp_ = v.reg + 1; return {v.reg, JType::Int}; }
            if (v.type == JType::Bool) { next_temp_ = v.reg + 1; return {v.reg, JType::Int}; }
            if (v.type == JType::Float32) {
                emit(make_inst(IR_F32_TO_F64, R(v.reg), R(v.reg), 0, 0));
                v.type = JType::Float;
            }
            const uint8_t op = v.type == JType::Full ? IR_FULL_TO_I : IR_F64_TO_I;
            emit(make_inst(op, R(v.reg), R(v.reg), 0, 0));
            next_temp_ = v.reg + 1;
            return {v.reg, JType::Int};
        }
        if (v.type == JType::Bool)
            err(ln, ec::kConvert, w + " cannot take bool; use to_int(x) first");
        if (v.type == JType::Valt)
            err(ln, ec::kConvert, w + " cannot take mpit; a pool entry address "
                                     "is not a number (use to_int for FFI)");

        if (want == JType::Float) {
            if (v.type == JType::Float32) {
                emit(make_inst(IR_F32_TO_F64, R(v.reg), R(v.reg), 0, 0));
            } else if (v.type == JType::Full) {
                emit(make_inst(IR_FULL_TO_F64, R(v.reg), R(v.reg), 0, 0));
            } else {                                    // int
                emit(make_inst(IR_I2F64, R(v.reg), R(v.reg), 0, 0));
            }
            next_temp_ = v.reg + 1;
            return {v.reg, JType::Float};
        }
        if (want == JType::Float32) {
            if (v.type == JType::Full) {
                emit(make_inst(IR_FULL_TO_F64, R(v.reg), R(v.reg), 0, 0));
            } else if (v.type == JType::Int) {
                emit(make_inst(IR_I2F64, R(v.reg), R(v.reg), 0, 0));
            }
            emit(make_inst(IR_F32_FROM_F64, R(v.reg), R(v.reg), 0, 0));
            next_temp_ = v.reg + 1;
            return {v.reg, JType::Float32};
        }
        // want == Full: the result is a fresh pair, never an in-place widening.
        if (v.type == JType::Float32) {
            emit(make_inst(IR_F32_TO_F64, R(v.reg), R(v.reg), 0, 0));
            v.type = JType::Float;
        }
        next_temp_ = v.reg + 1;
        const int d = full_temp(ln.line);
        if (v.type == JType::Int)
            emit(make_inst(IR_I2FULL, R(d), R(v.reg), 0, 0));
        else
            emit(make_inst(IR_FULL_FROM_F64, R(d), R(v.reg), 0, 0));
        next_temp_ = d + 2;
        return {d, JType::Full};
    }

    // `cout << x` / `print(x)`: one IR_PRINT; the entry class may forbid IO
    // through its environment list (`~> [false, ...]`).
    void emit_print(Val v, bool newline, size_t line) {
        if (!m_.env.allow_io)
            err({line, 1}, ec::kBuiltin,
                "IO is disabled by the entry environment (~> [false, ...])");
        uint8_t kind = 0;
        switch (v.type) {
            case JType::Int:     kind = 0; break;
            case JType::Bool:    kind = 1; break;
            case JType::Float32: kind = 2; break;
            case JType::Float:   kind = 3; break;
            case JType::Full:    kind = 4; break;
            case JType::Valt:
            case JType::Str:     kind = 5; break;
            default:
                err({line, 1}, ec::kType,
                    std::string("cannot print ") + jtype_name(v.type));
        }
        auto inst = make_inst(IR_PRINT, 0, R(v.reg), 0, 0);
        inst.flags = static_cast<uint8_t>(kind | (newline ? 0x08 : 0));
        emit(inst);
        next_temp_ = v.reg + (v.type == JType::Full ? 2 : 1);
    }

    // `this.m(args)` with `this` already in a register: park the handle, park
    // each argument as it is evaluated, then reload the whole list into r0..
    // A call into a library's pre-instantiated generic: the binding is chosen
    // by the argument types, and the callee already exists in the library.
    Val eval_generic_import(const Expr& e, int base, const std::string& stem) {
        std::vector<Val> vals;
        std::vector<uint32_t> parked;
        int win = 0;
        for (const auto& a : e.args) {
            Val v = eval(*a, temp_base_ + win);
            vals.push_back(v);
            parked.push_back(spill_value(v.reg));
            if (v.type == JType::Full) spill_value(v.reg + 1);
            win = (win + (v.type == JType::Full ? 2 : 1)) % 5;
        }
        std::string name = stem + "$";
        for (size_t i = 0; i < vals.size(); ++i) {
            if (i) name += "_";
            name += jtype_name(vals[i].type);
        }
        auto it = sigs_.find(name);
        if (it == sigs_.end())
            err({e.line, e.col}, ec::kCall,
                "library has no instance '" + name + "' for '" + stem +
                "': rebuild the library with @instantiate(" +
                [&] {
                    std::string t;
                    for (size_t i = 0; i < vals.size(); ++i) {
                        if (i) t += ", ";
                        t += jtype_name(vals[i].type);
                    }
                    return t;
                }() + ")");
        next_temp_ = 0;
        for (size_t i = 0; i < parked.size(); ++i) {
            reload_value(parked[i], e.line);
            if (vals[i].type == JType::Full) reload_value(parked[i] + 1, e.line);
        }
        const int d = base;
        emit(make_inst(IR_CALL, R(d), 0, 0, static_cast<int64_t>(it->second.index)));
        next_temp_ = d + 1;
        return {d, it->second.ret};
    }

    // `@label` classes are handed to the library's handler once, at load time.
    // The hand-off is compiled into a single function so the strings travel as
    // ordinary IR literals instead of C++-side pool handles.
    void build_meta_init() {
        if (m_.meta_entries.empty()) return;
        Function f;
        f.name = "__meta_init";
        for (const auto& me : m_.meta_entries) {
            auto h = m_.label_handlers.find(me.label);
            if (h == m_.label_handlers.end() || h->second.empty())
                err({me.line, 1}, ec::kDecl,
                    "label '@" + me.label + "' has no handler ($label ... ~> [f])");
            auto sig = sigs_.find(h->second);
            if (sig == sigs_.end())
                err({me.line, 1}, ec::kUndecl,
                    "label handler '" + h->second + "' is not defined");
            if (sig->second.params.size() != 2 ||
                sig->second.params[0] != JType::Str ||
                sig->second.params[1] != JType::Str)
                err({me.line, 1}, ec::kArgs,
                    "label handler '" + h->second +
                    "' must take (str class_name, str fields)");
            f.insts.push_back(make_inst(IR_STR_LIT, R(0), 0, 0,
                                        static_cast<int64_t>(add_data_string(me.class_name))));
            f.insts.push_back(make_inst(IR_STR_LIT, R(1), 0, 0,
                                        static_cast<int64_t>(add_data_string(me.fields_desc))));
            f.insts.push_back(make_inst(IR_CALL, R(0), 0, 0,
                                        static_cast<int64_t>(sig->second.index)));
        }
        f.insts.push_back(make_inst(IR_RET_VOID));
        FuncSig msig;
        msig.ret = JType::Void;
        msig.index = static_cast<uint32_t>(m_.funcs.size() + extra_.size());
        sigs_[f.name] = msig;
        out_.meta_init = msig.index;
        Extra me;
        me.name = f.name;
        me.direct = std::move(f);
        me.is_direct = true;
        extra_.push_back(std::move(me));
    }

    const JRootChange* root_of(const std::string& n) const {
        for (const auto& rc : m_.change_roots)
            if (rc.name == n) return &rc;
        return nullptr;
    }

    // Each root gets a `Root$none` fallback (returns zero and sets __cerr = 1)
    // and one thunk per child change (`Root$impl$<tag>(this)`), so the writable
    // slot always holds a function of the same shape.
    void build_change_functions() {
        for (const auto& rc : m_.change_roots) {
            const JClass* root_cls = class_of(rc.name);
            auto main_it = sigs_.find(rc.name + "$" + rc.main_name);
            if (main_it == sigs_.end()) continue;
            const uint32_t main_idx = main_it->second.index;
            const size_t err_off = rc.slot_names.size();   // __cerr is last

            Function nonef;
            nonef.name = rc.name + "$none";
            const std::string none_name = nonef.name;   // survives the move below
            nonef.insts.push_back(make_inst(IR_MOV_IMM64, R(1), 0, 0, 1));
            nonef.insts.push_back(make_inst(IR_STORE, 0, R(0), R(1),
                                            static_cast<int64_t>(err_off) * 8));
            nonef.insts.push_back(make_inst(IR_MOV_IMM64, R(0), 0, 0, 0));
            nonef.insts.push_back(make_inst(IR_RET, 0, R(0), 0, 0));
            FuncSig nsig;
            nsig.ret = rc.ret;
            nsig.params.push_back(JType::Obj);
            nsig.index = static_cast<uint32_t>(m_.funcs.size() + extra_.size());
            sigs_[nonef.name] = nsig;
            const uint32_t none_idx = nsig.index;
            Extra ne;
            ne.name = nonef.name;
            ne.direct = std::move(nonef);
            ne.is_direct = true;
            extra_.push_back(std::move(ne));

            // Default target of the slot: the `@Lchange` implementation when
            // there is one, otherwise `none` so `run_change()` lands on the
            // root's own body.
            std::string default_name = none_name;

            // Install the `$none` stub first: a later @Lchange registration
            // overwrites it, which is what "works without $load" means.
            out_.runtime_slots.push_back({main_idx, 0, none_idx});
            out_.change_sets.push_back({main_idx, 0, none_idx, true, 0});

            auto group = v2_impls_.find(rc.name);
            if (group == v2_impls_.end()) {
                change_default_[rc.name] = none_name;
                continue;
            }
            for (const auto& vi : group->second) {
                const std::string impl_name = m_.funcs[vi.func_index].name;
                auto impl_it = sigs_.find(impl_name);
                if (impl_it == sigs_.end()) continue;
                Function tf;
                tf.name = rc.name + "$impl$" + (vi.tag.empty() ? "0" : vi.tag);
                const std::string tf_name = tf.name;
                tf.insts.push_back(make_inst(IR_SPILL, 0, R(0), 0, 0));
                bool ok = true;
                for (size_t i = 0; i < vi.binds.size(); ++i) {
                    int off = -1;
                    for (size_t k = 0; k < rc.slot_names.size(); ++k)
                        if (rc.slot_names[k] == vi.binds[i].second) off = static_cast<int>(k);
                    if (off < 0) { ok = false; break; }
                    // Second layer of the two-layer check: the slot's type must
                    // match the child's parameter. The first layer (argument ->
                    // slot) is enforced when the root object is constructed.
                    if (i < impl_it->second.params.size()) {
                        const JType slot_ty =
                            root_cls->fields[static_cast<size_t>(off)].type;
                        const JType param_ty = impl_it->second.params[i];
                        if (slot_ty != param_ty)
                            err({m_.funcs[vi.func_index].line, 1}, ec::kType,
                                "child change '" + impl_name + "' binds '" +
                                vi.binds[i].second + "' (" + jtype_name(slot_ty) +
                                ") to parameter '" + vi.binds[i].first + "' (" +
                                jtype_name(param_ty) + ")");
                    }
                    tf.insts.push_back(make_inst(IR_RELOAD, R(i), 0, 0, 0));
                    tf.insts.push_back(make_inst(IR_LOAD, R(i), R(i), 0,
                                                 static_cast<int64_t>(off) * 8));
                }
                if (!ok) continue;
                tf.insts.push_back(make_inst(IR_CALL, R(0), 0, 0,
                                             static_cast<int64_t>(impl_it->second.index)));
                tf.insts.push_back(make_inst(IR_RET, 0, R(0), 0, 0));
                FuncSig tsig;
                tsig.ret = rc.ret;
                tsig.params.push_back(JType::Obj);
                tsig.index = static_cast<uint32_t>(m_.funcs.size() + extra_.size());
                sigs_[tf.name] = tsig;
                Extra te;
                te.name = tf.name;
                te.direct = std::move(tf);
                te.is_direct = true;
                extra_.push_back(std::move(te));

                // `@Lchange` is the half that works without `$load`: it becomes
                // the slot's default, so a library extends a root just by being
                // present. Later declarations win.
                if (vi.lchange) {
                    // Registered on the extension chain at load time: the frozen
                    // main table is untouched, so a library can be added or
                    // dropped without invalidating any call site.
                    out_.change_sets.push_back({main_idx, 0, tsig.index, true, 2});
                    default_name = tf_name;
                }
            }
            change_default_[rc.name] = default_name;
        }
    }

    // Append bytes to the read-only data section and return the offset, the
    // same way a string literal is stored.
    uint32_t add_data_string(const std::string& s) {
        while (out_.data.size() % 8 != 0) out_.data.push_back(0);
        const uint32_t off = static_cast<uint32_t>(out_.data.size());
        out_.data.insert(out_.data.end(), s.begin(), s.end());
        out_.data.push_back(0);
        return off;
    }

    // `Root(args)`: allocate the object, fill its slots, call `Root$main(this)`.
    Val eval_root_call(const Expr& e, int base, const JRootChange& rc) {
        const JClass* c = class_of(rc.name);
        if (!c) err({e.line, e.col}, ec::kUndecl, "unknown change root '" + rc.name + "'");
        if (e.args.size() > rc.slot_names.size())
            err({e.line, e.col}, ec::kArgs,
                "change '" + rc.name + "' takes " +
                std::to_string(rc.slot_names.size()) + " slot(s), got " +
                std::to_string(e.args.size()));
        std::vector<uint32_t> parked;
        for (size_t i = 0; i < e.args.size(); ++i) {
            Val v = eval(*e.args[i], temp_base_);
            v = coerce(v, c->fields[i].type, {e.line, e.col},
                       "slot '" + rc.slot_names[i] + "'");
            parked.push_back(spill_value(v.reg));
        }
        const int obj = temp(e.line);
        // src1 carries the allocation form, not a level: creation is always
        // RAM, and `~> [nofrag]` asks for one contiguous, undemotable span.
        emit(make_inst(IR_POOL_ALLOC, R(obj),
                       alloc_src1(e.new_frag ? 4 : 0, HT_OBJ), 0,
                       static_cast<int64_t>(c->fields.size()) * 8));
        next_temp_ = obj + 1;
        for (size_t i = 0; i < parked.size(); ++i) {
            const int vr = reload_value(parked[i], e.line);
            emit(make_inst(IR_STORE, 0, R(obj), R(vr),
                           static_cast<int64_t>(i) * 8));
        }
        // The dispatcher takes only `this`; call_with_this handles parking and
        // puts arguments in r0.. by the callee's convention.
        const std::vector<ExprPtr> no_args;
        return call_with_this(rc.name + "$" + rc.main_name, obj, no_args,
                              e.line, base);
    }

    Val call_with_this(const std::string& fn, int this_reg,
                       const std::vector<ExprPtr>& args, size_t line,
                       int base, size_t skip = 0) {
        auto it = sigs_.find(fn);
        if (it == sigs_.end()) return {0, JType::Error};
        const FuncSig& sig = it->second;
        const size_t nargs = args.size() - skip;
        if (sig.params.size() != nargs + 1)
            err({line, 1}, ec::kArgs,
                "method expects " + std::to_string(sig.params.size() - 1) +
                " arguments, got " + std::to_string(nargs));
        std::vector<uint32_t> parked;
        std::vector<JType> types;
        parked.push_back(spill_value(this_reg));
        types.push_back(JType::Valt);
        int win = 0;
        for (size_t i = skip; i < args.size(); ++i) {
            Val v = eval(*args[i], temp_base_ + win);
            parked.push_back(spill_value(v.reg));
            types.push_back(v.type);
            win = (win + (v.type == JType::Full ? 2 : 1)) % 5;
        }
        // Arguments always arrive in r0..: that is the callee's convention.
        // The caller's live temporaries are safe because a call in the rhs
        // makes eval_binary_rhs spill the lhs first; only the RESULT uses the
        // caller's base (`p.f() == q.f()` gets its two results in different
        // registers).
        next_temp_ = 0;
        for (size_t i = 0; i < parked.size(); ++i) {
            reload_value(parked[i], line);
            if (types[i] == JType::Full) reload_value(parked[i] + 1, line);
        }
        const int d = base;
        emit(make_inst(IR_CALL, R(d), 0, 0, static_cast<int64_t>(sig.index)));
        next_temp_ = d + 1;
        return {d, sig.ret};
    }

    // One-operand form of the above: a function operator like `begin(c)`.
    Val emit_logic_call1(const std::string& fn, Val a, size_t line) {
        auto it = sigs_.find(fn);
        if (it == sigs_.end())
            err({line, 1}, ec::kCall, "@logic target '" + fn + "' is not defined");
        const FuncSig& sig = it->second;
        const uint32_t sa = spill_value(a.reg);
        next_temp_ = temp_base_;
        reload_value(sa, line);
        const int d = temp_base_;
        emit(make_inst(IR_CALL, R(d), 0, 0, static_cast<int64_t>(sig.index)));
        next_temp_ = d + 1;
        return {d, sig.ret};
    }

    // Direct call with already-evaluated operands: the @logic path. Same
    // marshalling as a written call (park, reload into r0.., CALL).
    Val emit_logic_call(const std::string& fn, Val a, Val b, size_t line) {
        auto it = sigs_.find(fn);
        if (it == sigs_.end())
            err({line, 1}, ec::kCall, "@logic target '" + fn + "' is not defined");
        const FuncSig& sig = it->second;
        uint32_t sa = spill_value(a.reg);
        uint32_t sb = spill_value(b.reg);
        next_temp_ = temp_base_;
        reload_value(sa, line);
        reload_value(sb, line);
        const int d = temp_base_;
        emit(make_inst(IR_CALL, R(d), 0, 0, static_cast<int64_t>(sig.index)));
        next_temp_ = d + 1;
        return {d, sig.ret};
    }

    // A call into a template method: infer the bindings from the argument
    // types, monomorphise once per binding, then call it like any function.
    Val eval_template_call(const Expr& e, int, const JTemplate& jt,
                           const JFunc& tf) {
        if (e.args.size() != tf.params.size())
            err({e.line, e.col}, ec::kDecl,
                "template method '" + tf.name + "' expects " +
                std::to_string(tf.params.size()) + " arguments, got " +
                std::to_string(e.args.size()));
        // Evaluate one argument at a time and spill it immediately: `eval`
        // resets the temporary window, so two literals would otherwise both
        // land in r0 and the second would overwrite the first.
        std::vector<Val> vals;
        std::vector<uint32_t> parked;
        int win = 0;
        for (const auto& a : e.args) {
            Val v = eval(*a, temp_base_ + win);
            vals.push_back(v);
            const uint32_t s0 = spill_value(v.reg);
            if (v.type == JType::Full) spill_value(v.reg + 1);
            parked.push_back(s0);
            win += (v.type == JType::Full ? 2 : 1);
            if (temp_base_ + win > 7) win = 0;
        }
        std::map<std::string, JType> bind;
        for (size_t i = 0; i < vals.size(); ++i) {
            const JParam& p = tf.params[i];
            if (p.type != JType::Param) {
                require_type(vals[i].type, p.type, {e.line, e.col},
                             "argument " + std::to_string(i + 1));
                continue;
            }
            auto b = bind.find(p.type_name);
            if (b == bind.end()) bind[p.type_name] = vals[i].type;
            else if (!same_kind(b->second, vals[i].type))
                err({e.line, e.col}, ec::kType,
                    "cannot infer '" + p.type_name + "': argument types disagree");
        }
        for (const auto& tp : jt.params)
            if (!bind.count(tp))
                err({e.line, e.col}, ec::kType,
                    "cannot infer template parameter '" + tp + "'");
        JType ret = JType::Int;
        const uint32_t idx = instantiate(jt, tf, bind, &ret);
        // Park every argument, then reload into r0.. -- the same discipline a
        // written call uses, so nesting cannot clobber a live temporary.
        next_temp_ = temp_base_;
        for (size_t i = 0; i < parked.size(); ++i) {
            reload_value(parked[i], e.line);
            if (vals[i].type == JType::Full) reload_value(parked[i] + 1, e.line);
        }
        const int d = temp_base_;
        emit(make_inst(IR_CALL, R(d), 0, 0, static_cast<int64_t>(idx)));
        next_temp_ = d + 1;
        return {d, ret};
    }

    // Lift a lambda to a hidden function. The name is derived from the source
    // position, so EVERY occurrence of the same `[caps](params)` shares one
    // function -- instances differ only by the arguments passed in.
    std::string add_lambda(const Expr& lam) {
        const std::string name = "__lambda@" + std::to_string(lam.line) + ":" +
                                 std::to_string(lam.col);
        if (sigs_.count(name)) return name;
        auto f = std::make_unique<JFunc>();
        f->name = name;
        f->ret  = JType::Int;
        f->line = lam.line;
        // Captures travel through the environment block, not the parameter
        // list; the body reads them back by offset (see gen_func).
        for (const auto& c : lam.caps) {
            const bool by_ref = !c.empty() && c[0] == '&';
            const std::string bare = by_ref ? c.substr(1) : c;
            auto vit = vars_.find(bare);
            if (vit == vars_.end())
                err({lam.line, lam.col}, ec::kType,
                    "captured name '" + bare + "' is not in scope");
            if (by_ref && (!vit->second.addressed || vit->second.type == JType::Full))
                err({lam.line, lam.col}, ec::kType,
                    "reference capture '&" + bare +
                    "' needs a stack-addressed scalar variable");
            f->caps_from_env.push_back(bare);
            f->caps_types.push_back(vit->second.type);
            f->caps_is_ref.push_back(by_ref ? 1 : 0);
        }
        // The environment is the hidden first parameter: r0 carries the
        // closure block, explicit arguments start at r1.
        {
            JParam envp;
            envp.type = JType::Valt;
            envp.name = "__env";
            f->params.insert(f->params.begin(), envp);
        }
        for (const auto& p : lam.lparams) f->params.push_back(p);
        if (!lam.lbody)
            err({lam.line, lam.col}, ec::kInternal, "lambda without a body");
        f->body_ref = lam.lbody;
        FuncSig sg;
        sg.ret = f->ret;
        for (const auto& p : f->params) sg.params.push_back(p.type);
        sg.index = static_cast<uint32_t>(m_.funcs.size() + extra_.size());
        sigs_[name] = sg;
        extra_.push_back(Extra{f.get(), name, std::string(), {}, false});
        lam_store_.push_back(std::move(f));
        return name;
    }

    // `[x](int a) { return a + x; }(3)`: an immediately-invoked lambda.
    // Captures and parameters become locals for the duration of the body, and
    // the body must currently be a single `return <expr>;` -- the general
    // form needs function lifting (docs/CLOSURE.md stage 2).
    Val eval_iife(const Expr& call, int base) {
        const Expr& lam = *call.a;
        const std::string name = add_lambda(lam);
        auto saved = vars_;
        Val out{0, JType::Int};
        for (size_t i = 0; i < lam.caps.size(); ++i) {
            const bool by_ref = !lam.caps[i].empty() && lam.caps[i][0] == '&';
            const std::string bare = by_ref ? lam.caps[i].substr(1) : lam.caps[i];
            auto it = saved.find(bare);
            if (it == saved.end())
                err({lam.line, lam.col}, ec::kType,
                    "captured name '" + bare + "' is not in scope");
            vars_[bare] = it->second;          // same slot: by-value copy
        }
        if (lam.lparams.size() != call.args.size())
            err({call.line, call.col}, ec::kArgs,
                "lambda takes " + std::to_string(lam.lparams.size()) +
                " arguments, got " + std::to_string(call.args.size()));
        for (size_t i = 0; i < lam.lparams.size(); ++i) {
            Val a = eval(*call.args[i], base);
            require_type(a.type, lam.lparams[i].type, {call.line, call.col},
                         "lambda argument");
            VarInfo vi = alloc_var(lam.lparams[i].type, lam.line);
            if (lam.lparams[i].type == JType::Obj)
                vi.cls = lam.lparams[i].type_name;
            store_var(vi, a, lam.line);
            vars_[lam.lparams[i].name] = vi;
        }
        // Captures first, then the explicit arguments: the lifted function's
        // parameter list is exactly that order.
        std::vector<uint32_t> parked;
        // Hidden environment argument: [function index, captures...]. Captures
        // are evaluated HERE, at creation time -- that is what makes the value
        // a closure rather than a late-bound parameter.
        {
            const size_t ncap = lam.caps.size();
            const int eh = temp(lam.line);
            emit(make_inst(IR_POOL_ALLOC, R(eh), alloc_src1(4, HT_ENV), 0,
                           static_cast<int64_t>((ncap + 1) * 8)));
            const int ix = temp(lam.line);
            emit_mov_imm(ix, sigs_.at(name).index, false);
            emit(make_inst(IR_STORE, 0, R(eh), R(ix), 0));
            for (size_t ci = 0; ci < ncap; ++ci) {
                const bool by_ref = !lam.caps[ci].empty() && lam.caps[ci][0] == '&';
                const std::string bare = by_ref ? lam.caps[ci].substr(1) : lam.caps[ci];
                auto it = saved.find(bare);
                if (it == saved.end())
                    err({lam.line, lam.col}, ec::kType,
                        "captured name '" + bare + "' is not in scope");
                int vr;
                if (by_ref) {
                    vr = temp(lam.line);
                    emit(make_inst(IR_ADDR_OF, R(vr), 0, 0,
                                   it->second.addr_disp));
                    next_temp_ = vr + 1;
                } else if (it->second.frame)
                    vr = reload_value(it->second.slot, lam.line);
                else
                    vr = static_cast<int>(it->second.slot);
                emit(make_inst(IR_STORE, 0, R(eh), R(vr),
                               static_cast<int64_t>((ci + 1) * 8)));
            }
            parked.push_back(spill_value(eh));
        }
        for (const auto& a : call.args) {
            Val v = eval(*a, base);
            parked.push_back(spill_value(v.reg));
        }
        next_temp_ = 0;
        for (const auto& pk : parked) reload_value(pk, call.line);
        const int d0 = base;
        emit(make_inst(IR_CALL, R(d0), 0, 0,
                       static_cast<int64_t>(sigs_.at(name).index)));
        next_temp_ = d0 + 1;
        vars_ = saved;
        return {d0, JType::Int};
    }

    Val eval_call(const Expr& e, int base) {
        if (e.a && e.a->kind == ExprKind::Lambda) return eval_iife(e, base);
        // Design 11: `C::m(body, args...)` on a @valt class requires an
        // explicit valt body as the first argument; `body.m(args...)` supplies
        // the same body implicitly. Both lower to the identical CALL.
        const size_t sep = e.name.find("::");
        if (sep != std::string::npos && e.dispatch_seq < 0) {
            const std::string cls_name = e.name.substr(0, sep);
            const std::string meth = e.name.substr(sep + 2);
            const std::string fn = cls_name + "$" + meth;
            if (classes_.count(cls_name) && sigs_.count(fn)) {
                if (e.args.empty())
                    err({e.line, e.col}, ec::kArgs,
                        "'" + e.name + "' requires an explicit valt body as "
                        "the first argument; write '" + cls_name + "::" + meth +
                        "(body, ...)' or 'body." + meth + "(...)'");
                Val body = eval(*e.args[0], base);
                if (body.type != JType::Valt &&
                    !(body.type == JType::Obj && body.cls == cls_name))
                    err({e.line, e.col}, ec::kType,
                        "'" + e.name + "' expects a valt body, got " +
                        jtype_name(body.type));
                return call_with_this(fn, body.reg, e.args, e.line, base, 1);
            }
        }
        // A bare call inside a method may name a SIBLING method of a template
        // record (`grow()`); route it through the same monomorphiser instead of
        // falling into the free-function template path, where `T` has no source.
        if (cur_class_ && has_this_ && e.dispatch_seq < 0 &&
            !sigs_.count(e.name)) {
            // Only if the template really HAS such a method -- otherwise this
            // is a builtin like alloc(), which must keep its own path.
            auto tp = templates_.find(cur_class_->name);
            bool has_method = false;
            if (tp != templates_.end())
                for (const auto& m : tp->second->funcs)
                    if (m.name == e.name) has_method = true;
            if (has_method) {
                Val th = this_val(e.line);
                return call_template_method(cur_class_, e.name, th.reg, e.args,
                                            e.line, base);
            }
        }
        // `$Core::type::op(...)`: questions about a cit descriptor (`type`).
        // One-arg ops ask about the type itself; field_x(t, i) asks about one
        // field, with the index a compile-time constant.
        if (e.name.rfind("$Core::type::", 0) == 0) {
            use_feature(FEAT_CIT, "$Core::type", {e.line, e.col});
            const std::string op = e.name.substr(13);
            const bool field_op = (op == "field_name" || op == "field_type");
            const size_t want = field_op ? 2 : 1;
            if (e.args.size() != want)
                err({e.line, e.col}, ec::kArgs,
                    "$Core::type::" + op + " expects " + std::to_string(want) +
                    " argument(s)");
            Val v = eval(*e.args[0], base);
            if (v.type != JType::Type)
                err({e.line, e.col}, ec::kType,
                    "$Core::type::" + op + " expects a value of type 'type'");
            const JClass* tc = class_of(v.cls);
            if (field_op) {
                if (!tc)
                    err({e.line, e.col}, ec::kType,
                        "'$Core::type::" + op + "' needs a class: '" + v.cls +
                        "' is a builtin type");
                if (e.args[1]->kind != ExprKind::IntLit)
                    err({e.line, e.col}, ec::kType,
                        "$Core::type::" + op + " takes a constant field index");
                const int64_t i = e.args[1]->ival;
                if (i < 0 || static_cast<size_t>(i) >= tc->fields.size())
                    err({e.line, e.col}, ec::kType,
                        "field index " + std::to_string(i) + " is out of range for '" +
                        v.cls + "' (" + std::to_string(tc->fields.size()) + " fields)");
                const JClassField& f = tc->fields[static_cast<size_t>(i)];
                return emit_str(op == "field_name" ? f.name : jtype_name(f.type),
                                e.line);
            }
            if (op == "name")   return emit_str(v.cls, e.line);
            if (op == "kind") {                 // 1 = class, 2 = builtin type
                const int d = temp(e.line);
                emit_mov_imm(d, tc ? 1 : 2, false);
                next_temp_ = d + 1;
                return {d, JType::Int};
            }
            if (op == "size") {                 // bytes of one instance
                const int64_t sz = tc ? static_cast<int64_t>(tc->fields.size()) * 8 : 8;
                const int d = temp(e.line);
                emit_mov_imm(d, sz, false);
                next_temp_ = d + 1;
                return {d, JType::Int};
            }
            if (op == "fields") {
                const int64_t n = tc ? static_cast<int64_t>(tc->fields.size()) : 0;
                const int d = temp(e.line);
                emit_mov_imm(d, n, false);
                next_temp_ = d + 1;
                return {d, JType::Int};
            }
            err({e.line, e.col}, ec::kCall,
                "unknown $Core::type operation '" + op +
                "' (name / kind / size / fields / field_name / field_type)");
        }
        // `$Core::FS::op(...)`: file access. The runtime picks the backend
        // (real disk or in-process fallback) on first use.
        if (e.name.rfind("$Core::FS::", 0) == 0) {
            use_feature(FEAT_FS, "$Core::FS", {e.line, e.col});
            static const std::map<std::string, int64_t> ops = {
                {"kind", 0}, {"write", 1}, {"read", 2},
                {"exists", 3}, {"remove", 4}};
            const std::string op = e.name.substr(11);
            auto it = ops.find(op);
            if (it == ops.end())
                err({e.line, e.col}, ec::kCall, "unknown $Core::FS operation '" + op + "'");
            const size_t want = (it->second == 1) ? 2 : (it->second == 0 ? 0 : 1);
            if (e.args.size() != want)
                err({e.line, e.col}, ec::kArgs,
                    "$Core::FS::" + op + " expects " + std::to_string(want) +
                    " argument(s), got " + std::to_string(e.args.size()));
            int a1 = 0, a2 = 0;
            std::vector<uint32_t> parked;
            for (const auto& arg : e.args) {
                Val v = eval(*arg, base);
                if (v.type != JType::Str)
                    err({e.line, e.col}, ec::kType,
                        "$Core::FS::" + op + " expects str arguments");
                parked.push_back(spill_value(v.reg));
            }
            if (parked.size() > 0) a1 = reload_value(parked[0], e.line);
            if (parked.size() > 1) a2 = reload_value(parked[1], e.line);
            const int d = temp(e.line);
            emit(make_inst(IR_FS, R(d), R(a1), R(a2), it->second));
            next_temp_ = d + 1;
            return {d, it->second == 2 ? JType::Str : JType::Int};
        }
        // `$Core::env::op(...)`: startup environment object and its key-value
        // slots. One IR_ENV instruction, imm = sub-op.
        if (e.name.rfind("$Core::env::", 0) == 0) {
            const std::string op = e.name.substr(12);
            static const std::map<std::string, std::pair<int64_t, size_t>> ops = {
                {"allow_io", {1, 0}}, {"encoding", {2, 0}},
                {"get",      {3, 1}}, {"set",      {4, 2}},
                {"has",      {5, 1}},
            };
            auto it = ops.find(op);
            if (it == ops.end())
                err({e.line, e.col}, ec::kUndecl,
                    "unknown $Core::env operation '" + op + "'");
            const int64_t sub = it->second.first;
            const size_t want = it->second.second;
            if (e.args.size() != want)
                err({e.line, e.col}, ec::kArgs,
                    "$Core::env::" + op + " expects " + std::to_string(want) +
                    " argument(s), got " + std::to_string(e.args.size()));
            int kreg = 0, vreg = 0;
            uint32_t ks = 0;
            if (want >= 1) {
                Val k = eval(*e.args[0], base);
                require_type(k.type, JType::Str, {e.line, e.col},
                             "$Core::env::" + op + " key");
                kreg = k.reg;
                if (want >= 2) ks = spill_value(k.reg);
            }
            if (want >= 2) {
                Val v = eval(*e.args[1], base);
                require_type(v.type, JType::Int, {e.line, e.col},
                             "$Core::env::" + op + " value");
                vreg = v.reg;
                kreg = reload_value(ks, e.line);   // value eval may reuse r0
            }
            const int d = temp(e.line);
            emit(make_inst(IR_ENV, R(d), R(kreg), R(vreg), sub));
            next_temp_ = d + 1;
            if (sub == 2) return {d, JType::Str};
            if (sub == 4) return {0, JType::Void};
            return {d, sub == 1 || sub == 5 ? JType::Bool : JType::Int};
        }
        // `$Core::GC::op(...)`: one service instruction, imm = sub-op.
        if (e.name.rfind("$Core::GC::", 0) == 0) {
            use_feature(FEAT_GC, "$Core::GC", {e.line, e.col});
            static const std::map<std::string, int64_t> ops = {
                {"track", 0},      {"untrack", 1},  {"pin", 2},   {"unpin", 3},
                {"demote", 4},     {"collect", 5},  {"ram_blocks", 6},
                {"flash_blocks", 7}, {"demotions", 8}, {"loads", 9},
                {"load", 10},
                {"flash_writes", 11}, {"flash_reads", 12},
                {"flash_write_bytes", 13}, {"flash_read_bytes", 14}};
            const std::string op = e.name.substr(11);
            auto it = ops.find(op);
            if (it == ops.end())
                err({e.line, e.col}, ec::kCall,
                    "unknown $Core::GC operation '" + op + "'");
            const bool needs_arg = it->second <= 4 || it->second == 10;
            if (needs_arg != (e.args.size() == 1))
                err({e.line, e.col}, ec::kArgs,
                    "$Core::GC::" + op + (needs_arg ? " expects one handle"
                                                   : " takes no argument"));
            int hreg = 0;
            if (needs_arg) {
                Val v = eval(*e.args[0], base);
                // An object IS a pool handle; both forms are accepted so a
                // class instance can be tracked/demoted directly.
                if (v.type != JType::Valt && v.type != JType::Obj)
                    err({e.line, e.col}, ec::kType,
                        "$Core::GC::" + op + " expects a pool handle or object");
                hreg = v.reg;
            }
            const int d = temp(e.line);
            emit(make_inst(IR_GC, R(d), R(hreg), 0, it->second));
            next_temp_ = d + 1;
            return {d, JType::Int};
        }
        // `f(3)` where `f` holds a closure block: an indirect call.
        {
            auto vit = vars_.find(e.name);
            if (vit != vars_.end() && vit->second.type == JType::Valt) {
                std::vector<uint32_t> parked;
                if (vit->second.frame)
                    parked.push_back(spill_value(
                        reload_value(vit->second.slot, e.line)));
                else
                    parked.push_back(spill_value(static_cast<int>(vit->second.slot)));
                for (const auto& a : e.args) {
                    Val v = eval(*a, base);
                    parked.push_back(spill_value(v.reg));
                }
                next_temp_ = 0;
                for (size_t i = 0; i < parked.size(); ++i)
                    reload_value(parked[i], e.line);
                const int d0 = base;
                emit(make_inst(IR_CALL_INDIRECT, R(d0), R(0), 0, 0));
                next_temp_ = d0 + 1;
                return {d0, JType::Int};
            }
        }
        // `logic::begin(c)`: a function operator. The binding is static, so
        // this compiles to a direct CALL -- unlike change, which needs a
        // dispatch slot.
        if (e.name.rfind("logic::", 0) == 0 && e.dispatch_seq < 0) {
            const std::string op = e.name.substr(7);
            // C/C++ unqualified lookup: `using namespace logic` only adds
            // one-argument @logic candidates alongside ordinary functions.
            // The arity restriction applies to @logic bindings, never before
            // ordinary function lookup.
            Val a;
            const std::string* fn = nullptr;
            if (e.args.size() == 1) {
                a = eval(*e.args[0], base);
                if (a.type == JType::Obj) {
                    auto ct = class_logic_.find(a.cls);
                    if (ct != class_logic_.end()) {
                        auto ot = ct->second.find(op);
                        if (ot != ct->second.end()) fn = &ot->second;
                    }
                } else {
                    auto lt = logic_.find(op);
                    if (lt != logic_.end()) fn = &lt->second;
                }
            }
            if (!fn) {
                auto plain = sigs_.find(op);
                if (plain == sigs_.end())
                    err({e.line, e.col}, ec::kOper,
                        "no @logic binding for function operator '" + op +
                        "' on '" +
                        (e.args.size() == 1 && a.type == JType::Obj
                             ? a.cls : std::string("scalar")) +
                        "', and no function of that name");
                // Ordinary call, same marshalling as a written one.
                std::vector<uint32_t> parked;
                std::vector<JType> ptypes;
                for (const auto& arg : e.args) {
                    Val v = eval(*arg, base);
                    parked.push_back(spill_value(v.reg));
                    ptypes.push_back(v.type);
                }
                next_temp_ = 0;
                for (size_t i = 0; i < parked.size(); ++i) {
                    reload_value(parked[i], e.line);
                    if (ptypes[i] == JType::Full)
                        reload_value(parked[i] + 1, e.line);
                }
                const int d0 = base;
                emit(make_inst(IR_CALL, R(d0), 0, 0,
                               static_cast<int64_t>(plain->second.index)));
                next_temp_ = d0 + 1;
                return {d0, plain->second.ret};
            }
            return emit_logic_call1(*fn, a, e.line);
        }
        // `fail(code)`: raise a user error, caught by the nearest `catch`.
        if (e.name == "fail" && e.dispatch_seq < 0 && e.args.size() == 1) {
            Val v = eval(*e.args[0], base);
            if (v.type != JType::Int)
                err({e.line, e.col}, ec::kType, "fail expects an int error code");
            emit(make_inst(IR_RAISE, 0, R(v.reg), 0, -1));
            return {0, JType::Void};
        }
        // 符号篇 7: alloc(n) returns a pool handle of n int64 elements.
        // Size is a compile-time fact (the IR POOL_ALLOC immediate).
        if (e.dispatch_seq < 0 &&
            (e.name == "alloc" || e.name == "$Core::mpit::alloc")) {
            // Tag every instruction here with the package entry that made it.
            OriginScope os(this, add_origin(e.name, e.line));
            if (e.args.size() != 1)
                err({e.line, e.col}, ec::kBuiltin, e.name + " expects one element count");
            // A literal keeps the size in the instruction (fast path, no
            // register). A runtime length goes through src2 with imm = -1, so
            // containers can size themselves from a parameter.
            if (e.args[0]->kind == ExprKind::IntLit) {
                if (e.args[0]->ival <= 0)
                    err({e.line, e.col}, ec::kBuiltin,
                        e.name + " expects a positive element count");
                const int d = temp(e.line);
                emit(make_inst(IR_POOL_ALLOC, R(d), alloc_src1(4, HT_INT), 0,
                               static_cast<int64_t>(e.args[0]->ival) * 8));
                next_temp_ = d + 1;
                return {d, JType::Valt};
            }
            Val n = eval(*e.args[0], base);
            if (n.type != JType::Int)
                err({e.line, e.col}, ec::kBuiltin, e.name + " expects an int element count");
            const uint32_t sn = spill_value(n.reg);
            const int rn = reload_value(sn, e.line);
            // elements -> bytes: compile-time constant shift, no register needed
            const int bytes = temp(e.line);
            auto bs = make_inst(IR_SHL, R(bytes), R(rn), 0, 3);
            bs.flags = 1;
            emit(bs);
            const int d = temp(e.line);
            emit(make_inst(IR_POOL_ALLOC, R(d), alloc_src1(4, HT_INT), R(bytes), -1));
            next_temp_ = d + 1;
            return {d, JType::Valt};
        }
        // argc() / argv(i): the runner's arguments, not the image's.
        if (e.dispatch_seq < 0 && e.name == "argc" && e.args.empty()) {
            const int d = temp(e.line);
            emit(make_inst(IR_ARGC, R(d), 0, 0, 0));
            next_temp_ = d + 1;
            return {d, JType::Int};
        }
        if (e.dispatch_seq < 0 && e.name == "argv" && e.args.size() == 1) {
            Val i = eval(*e.args[0], base);
            require_type(i.type, JType::Int, {e.line, e.col}, "argv index");
            const int d = temp(e.line);
            emit(make_inst(IR_ARGV, R(d), R(i.reg), 0, 0));
            next_temp_ = d + 1;
            return {d, JType::Str};
        }
        // str_concat(a, b): the primitive behind the `+` binding.
        if (e.dispatch_seq < 0 && e.name == "str_concat") {
            if (e.args.size() != 2)
                err({e.line, e.col}, ec::kArgs, "'str_concat' expects 2 arguments");
            Val a = eval(*e.args[0], base);
            Val b = eval(*e.args[1], base);
            const int d = temp(e.line);
            emit(make_inst(IR_STR_CONCAT, R(d), R(a.reg), R(b.reg), 0));
            next_temp_ = d + 1;
            return {d, JType::Str};
        }
        // str_cmp(a, b): -1 / 0 / +1, the primitive a string library binds
        // its operators to. It is a service instruction on every backend, so
        // the library stays portable (no libc symbol names).
        if (e.dispatch_seq < 0 && e.name == "str_cmp") {
            if (e.args.size() != 2)
                err({e.line, e.col}, ec::kArgs, "'str_cmp' expects 2 arguments");
            Val a = eval(*e.args[0], base);
            Val b = eval(*e.args[1], base);
            const int d = temp(e.line);
            emit(make_inst(IR_STR_CMP, R(d), R(a.reg), R(b.reg), 0));
            next_temp_ = d + 1;
            return {d, JType::Int};
        }
        // `sset(a, i, s)` / `sget(a, i)`: a string handle inside a pool block.
        // The generic index path is int-typed by design, so string slots get
        // their own pair instead of loosening that check.
        if (e.dispatch_seq < 0 && e.name == "sset") {
            if (e.args.size() != 3)
                err({e.line, e.col}, ec::kArgs, "'sset' expects 3 arguments");
            Val base_v = eval(*e.args[0], base);
            require_type(base_v.type, JType::Valt, {e.line, e.col}, "sset base");
            const uint32_t bp = spill_value(base_v.reg);
            Val iv = eval(*e.args[1], base);
            require_type(iv.type, JType::Int, {e.line, e.col}, "sset index");
            const uint32_t ip = spill_value(iv.reg);
            Val sv = eval(*e.args[2], base);
            require_type(sv.type, JType::Str, {e.line, e.col}, "sset value");
            const uint32_t sp = spill_value(sv.reg);
            // All three operands are parked: computing the offset allocates a
            // temporary that would otherwise land on the value's register.
            const int h = reload_value(bp, e.line);
            const int i2 = reload_value(ip, e.line);
            const int off = temp(e.line);
            auto sh = make_inst(IR_SHL, R(off), R(i2), 0, 3);
            sh.flags = 1;
            emit(sh);
            const int v2 = reload_value(sp, e.line);
            // STORE is (value, handle, offset); imm = -1 says the offset is
            // in src2.
            emit(make_inst(IR_STORE, R(v2), R(h), R(off), -1));
            const int d = temp(e.line);
            emit_mov_imm(d, 0, false);
            next_temp_ = d + 1;
            return {d, JType::Int};
        }
        if (e.dispatch_seq < 0 && e.name == "sget") {
            if (e.args.size() != 2)
                err({e.line, e.col}, ec::kArgs, "'sget' expects 2 arguments");
            Val base_v = eval(*e.args[0], base);
            require_type(base_v.type, JType::Valt, {e.line, e.col}, "sget base");
            const uint32_t bp = spill_value(base_v.reg);
            Val iv = eval(*e.args[1], base);
            require_type(iv.type, JType::Int, {e.line, e.col}, "sget index");
            const uint32_t ip = spill_value(iv.reg);
            const int h = reload_value(bp, e.line);
            const int i2 = reload_value(ip, e.line);
            const int off = temp(e.line);
            auto sh = make_inst(IR_SHL, R(off), R(i2), 0, 3);
            sh.flags = 1;
            emit(sh);
            const int d = temp(e.line);
            emit(make_inst(IR_LOAD, R(d), R(h), R(off), -1));
            next_temp_ = d + 1;
            return {d, JType::Str};
        }
        // `free(h)`: release a pool block. Memory v2 makes reclamation the
        // caller's job, and until now the language had no way to say it.
        if (e.dispatch_seq < 0 &&
            (e.name == "free" || e.name == "$Core::mpit::free")) {
            OriginScope os(this, add_origin(e.name, e.line));
            if (e.args.size() != 1)
                err({e.line, e.col}, ec::kArgs, e.name + " expects 1 argument");
            Val v = eval(*e.args[0], base);
            if (v.type != JType::Valt && v.type != JType::Obj)
                err({e.line, e.col}, ec::kType,
                    e.name + " expects a valt handle, got " +
                        jtype_name(v.type));
            emit(make_inst(IR_FREE, 0, R(v.reg), 0, 0));
            return {0, JType::Void};
        }
        // `err_kind(e)`: which system fault is behind the code `e`. Every
        // system fault is -1, so this is the only way to tell them apart.
        // Compare against `$Core::err::<name>` (compile-time constants).
        if (e.dispatch_seq < 0 && e.name == "err_kind") {
            if (e.args.size() != 1)
                err({e.line, e.col}, ec::kArgs, "'err_kind' expects 1 argument");
            Val v = eval(*e.args[0], base);
            require_type(v.type, JType::Int, {e.line, e.col}, "err_kind");
            const int d = temp(e.line);
            emit(make_inst(IR_ERR_KIND, R(d), R(v.reg), 0, 0));
            next_temp_ = d + 1;
            return {d, JType::Int};
        }
        // `$Core::err::range` and friends: the ErrKind constants, folded to
        // immediates. Names mean a typo is a compile error instead of a number
        // that silently never matches.
        if (e.dispatch_seq < 0 && e.name.rfind("$Core::err::", 0) == 0) {
            static const std::map<std::string, int64_t> kinds = {
                {"none", EK_NONE},       {"range", EK_RANGE},
                {"handle", EK_HANDLE},   {"arith", EK_ARITH},
                {"pool", EK_POOL},       {"step", EK_STEP},
                {"type", EK_TYPE},       {"string", EK_STRING},
                {"ffi", EK_FFI},         {"change", EK_CHANGE},
                {"io", EK_IO},           {"internal", EK_INTERNAL}};
            if (!e.args.empty())
                err({e.line, e.col}, ec::kArgs,
                    "$Core::err kinds take no arguments");
            const std::string op = e.name.substr(12);   // "$Core::err::"
            auto it = kinds.find(op);
            if (it == kinds.end())
                err({e.line, e.col}, ec::kCall,
                    "unknown $Core::err kind '" + op + "'");
            const int d = temp(e.line);
            emit_mov_imm(d, it->second, false);
            next_temp_ = d + 1;
            return {d, JType::Int};
        }
        if (e.dispatch_seq < 0 &&
            (e.name == "alen" || e.name == "$Core::mpit::alen")) {
            OriginScope os(this, add_origin(e.name, e.line));
            if (e.args.size() != 1)
                err({e.line, e.col}, ec::kArgs, e.name + " expects 1 argument");
            Val v = eval(*e.args[0], base);
            require_type(v.type, JType::Valt, {e.line, e.col}, e.name);
            const int d = temp(e.line);
            emit(make_inst(IR_ALEN, R(d), R(v.reg), 0, 0));
            next_temp_ = d + 1;
            return {d, JType::Int};
        }
        if (e.dispatch_seq < 0 && e.name == "len") {
            if (e.args.size() != 1)
                err({e.line, e.col}, ec::kArgs, "'len' expects 1 argument");
            Val v = eval(*e.args[0], base);
            require_type(v.type, JType::Str, {e.line, e.col}, "len");
            const int d = temp(e.line);
            emit(make_inst(IR_STRLEN, R(d), R(v.reg), 0, 0));
            next_temp_ = d + 1;
            return {d, JType::Int};
        }
        // print(x) / println(x): one service instruction, whatever the kind.
        // The kinds match IR_STR_FMT so the text is identical to `${x}`.
        if (e.dispatch_seq < 0 && (e.name == "print" || e.name == "println")) {
            if (e.args.empty())
                err({e.line, e.col}, ec::kArgs, "'" + e.name +
                            "' expects at least 1 argument");
            for (size_t i = 0; i < e.args.size(); ++i) {
                Val v = eval(*e.args[i], base);
                emit_print(v, e.name == "println" && i + 1 == e.args.size(), e.line);
            }
            return {0, JType::Void};
        }
        if (e.dispatch_seq < 0 &&
            (e.name == "to_int" || e.name == "to_f64" ||
             e.name == "to_f32" || e.name == "to_full")) {
            if (e.args.size() != 1)
                err({e.line, e.col}, ec::kArgs, "'" + e.name + "' expects 1 argument, got " +
                            std::to_string(e.args.size()));
            return eval_convert(e, base);
        }
        auto it = sigs_.find(e.name);
        if (it == sigs_.end()) {
            // Not a plain function: maybe a method of a `@templete` class.
            for (const auto& kv : templates_) {
                for (const auto& tf : kv.second->funcs) {
                    if (tf.name == e.name)
                        return eval_template_call(e, base, *kv.second, tf);
                }
            }
            // `error()` / `str_error()`: the root's own error slot. `__cerr` is
            // the last field, so its index is the slot count.
            if ((e.name == "error" || e.name == "str_error") && cur_class_ &&
                e.args.empty()) {
                if (const JRootChange* rc = root_of(cur_class_->name)) {
                    const size_t err_off = rc->slot_names.size();
                    Val th = this_val(e.line);
                    const uint32_t hs = spill_value(th.reg);
                    const int d = base;
                    const int br = reload_value(hs, e.line);
                    emit(make_inst(IR_LOAD, R(d), R(br), 0,
                                   static_cast<int64_t>(err_off) * 8));
                    if (e.name == "error") {
                        next_temp_ = d + 1;
                        return {d, JType::Int};
                    }
                    const size_t l_fail = new_label();
                    const size_t l_done = new_label();
                    emit_jump(IR_BRANCH_TRUE, R(d), l_fail);
                    emit(make_inst(IR_STR_LIT, R(d), 0, 0,
                                   static_cast<int64_t>(add_data_string("ok"))));
                    emit_jump(IR_JUMP, 0, l_done);
                    mark(l_fail);
                    emit(make_inst(IR_STR_LIT, R(d), 0, 0,
                                   static_cast<int64_t>(add_data_string("change failed"))));
                    mark(l_done);
                    next_temp_ = d + 1;
                    return {d, JType::Str};
                }
            }
            // `run_change()`: hand over to whatever the writable slot holds.
            // The fallback (`Root$none`) is what makes "no child change" land
            // back on the root itself, with __cerr set.
            if (e.name == "run_change" && e.args.empty() && cur_class_) {
                if (const JRootChange* rc = root_of(cur_class_->name)) {
                    auto it = sigs_.find(rc->name + "$" + rc->main_name);
                    if (it != sigs_.end()) {
                        Val th = this_val(e.line);
                        const uint32_t hs = spill_value(th.reg);
                        // Arguments arrive in r0.. by the callee's convention.
                        emit(make_inst(IR_RELOAD, R(0), 0, 0,
                                       static_cast<int64_t>(hs)));
                        const int d = base;
                        emit(make_inst(IR_DISPATCH, R(d), 0, 0,
                                       static_cast<int64_t>(it->second.index)));
                        next_temp_ = d + 1;
                        return {d, rc->ret};
                    }
                }
            }
            // `Damage(10)` where Damage is a @root::change object: build the
            // object (slots = its fields) and run its @main dispatcher.
            for (const auto& rc : m_.change_roots) {
                if (rc.name != e.name) continue;
                return eval_root_call(e, base, rc);
            }
            // `id(5)` where the library exports `id$int`: pick the instance by
            // argument type instead of demanding the caller re-declare a template.
            for (const auto& kv : sigs_) {
                if (!kv.second.is_import) continue;
                if (kv.first.rfind(e.name + "$", 0) == 0)
                    return eval_generic_import(e, base, e.name);
            }
            if (cur_class_ && has_this_) {
                const std::string fn = cur_class_->name + "$" + e.name;
                if (sigs_.count(fn))
                    return call_with_this(fn, this_val(e.line).reg, e.args,
                                          e.line, base);
            }
            err({e.line, e.col}, ec::kCall, "unknown function '" + e.name + "'");
        }
        const FuncSig& base_sig = it->second;
        if (e.args.size() != base_sig.params.size())
            err({e.line, e.col}, ec::kDecl, "function '" + e.name + "' expects " +
                        std::to_string(base_sig.params.size()) + " arguments, got " +
                        std::to_string(e.args.size()));
        // A `type[]` parameter has no runtime value: the call site specialises
        // the callee with the concrete list, and the instance signature carries
        // only the real arguments.
        FuncSig spec;
        const FuncSig* sigp = &base_sig;
        if (!base_sig.tlist_params.empty()) {
            spec = instantiate_typelist_call(e, base_sig);
            sigp = &spec;
        }
        const FuncSig& sig = *sigp;
        // Positions of the arguments that actually reach the callee.
        std::vector<size_t> argv;
        argv.reserve(e.args.size());
        for (size_t i = 0; i < base_sig.params.size(); ++i) {
            if (base_sig.params[i] == JType::Type) continue;
            argv.push_back(i);
        }
        if (argv.size() != sig.params.size())
            err({e.line, e.col}, ec::kInternal,
                "specialised call to '" + e.name + "' expects " +
                std::to_string(sig.params.size()) + " runtime arguments, the call " +
                "site supplies " + std::to_string(argv.size()));
        // Arguments are evaluated one at a time into the SAME register window
        // and parked in frame slots, then reloaded into r0..r(n-1). This keeps
        // a nested call from clobbering live temporaries. A `full` argument is
        // a register PAIR, so both widths and register numbers advance by 2.
        uint32_t arg_regs = 0;
        for (JType t : sig.params) arg_regs += (t == JType::Full ? 2u : 1u);
        if (!sig.packed_params && arg_regs > static_cast<uint32_t>(REG_BUDGET))
            err({e.line, e.col}, ec::kBudget, "call to '" + e.name + "' needs " +
                        std::to_string(arg_regs) + " argument registers, budget C=" +
                        std::to_string(REG_BUDGET));
        uint32_t parked = slots(arg_regs);
        uint32_t off = 0;
        // Compile-time peephole: a single scalar argument that already lives
        // in r0 makes its park/reload pair a pure no-op. Emitting it costs two
        // IR instructions at EVERY call site (two per fib recursion). Earlier
        // attempts to fold this in the translator failed because they could
        // not distinguish a real scratch register from a variable slot; the
        // compiler knows the difference (`is_var_slot`) and can drop the pair
        // at the source. The frame slot stays allocated, so any debug/live
        // consumer of spill_count keeps a consistent image.
        bool park_skipped = false;
        for (size_t k = 0; k < argv.size(); ++k) {
            const size_t i = argv[k];
            Val v = eval(*e.args[i], base);
            // The ABI only sees 64-bit words, so a valt may be handed to an
            // extern that declares i64. It stays an error everywhere else.
            if (!(sig.is_extern && v.type == JType::Valt &&
                  sig.params[k] == JType::Int))
                v = coerce(v, sig.params[k], {e.args[i]->line, e.args[i]->col},
                           "argument " + std::to_string(k + 1) + " of '" + e.name + "'");
            else
                v.type = JType::Int;
            if (argv.size() == 1 && sig.params[k] != JType::Full &&
                v.reg == 0 && !is_var_slot(v.reg)) {
                park_skipped = true;
                continue;
            }
            emit(make_inst(IR_SPILL, 0, R(v.reg), 0,
                           static_cast<int64_t>(parked + off)));
            if (sig.params[k] == JType::Full)
                emit(make_inst(IR_SPILL, 0, R(v.reg + 1), 0,
                               static_cast<int64_t>(parked + off + 1)));
            off += (sig.params[k] == JType::Full ? 2u : 1u);
        }
        if (sig.packed_params) {
            // Pack parameter words 7.. into one pool block FIRST (r0 is scratch
            // here); direct argument registers r0..r6 are reloaded afterwards.
            constexpr int h = 7;
            emit(make_inst(IR_POOL_ALLOC, R(h), alloc_src1(4, HT_INT), 0,
                           static_cast<int64_t>((arg_regs - 7) * 8)));
            for (uint32_t w = 7; w < arg_regs; ++w) {
                next_temp_ = temp_base_;
                const int v = temp(e.line);
                emit(make_inst(IR_RELOAD, R(v), 0, 0,
                               static_cast<int64_t>(parked + w)));
                emit(make_inst(IR_STORE, 0, R(h), R(v),
                               static_cast<int64_t>((w - 7) * 8)));
                next_temp_ = v + 1;
            }
        }
        off = 0;
        for (size_t k = 0; k < argv.size(); ++k) {
            const uint32_t w = (sig.params[k] == JType::Full) ? 2u : 1u;
            if (sig.packed_params && off + w > 7) {
                off += w;
                continue;                    // packed into the extra block above
            }
            if (park_skipped && k == 0) { off = w; continue; }
            emit(make_inst(IR_RELOAD, R(static_cast<int>(off)), 0, 0,
                           static_cast<int64_t>(parked + off)));
            if (sig.params[k] == JType::Full)
                emit(make_inst(IR_RELOAD, R(static_cast<int>(off + 1)), 0, 0,
                               static_cast<int64_t>(parked + off + 1)));
            off += w;
        }
        int d = base;
        if (e.dispatch_seq >= 0) {
            // change 篇: f[tag](args) dispatches through the frozen main table.
            auto root = root_by_name_.find(e.name);
            if (root == root_by_name_.end() &&
                (!sigs_.count(e.name) || sigs_[e.name].is_extern))
                err({e.line, e.col}, ec::kDispatch, "dispatch target '" + e.name + "' has no @root");
            const uint32_t owner = root != root_by_name_.end()
                ? root->second : sigs_[e.name].index;
            if (e.dispatch_seq > 255)
                err({e.line, e.col}, ec::kDispatch, "dispatch tag(seq) must be in 0..255");
            const ChangeImpl* chosen = nullptr;
            auto group = change_impls_.find(e.name);
            if (group != change_impls_.end())
                for (const auto& impl : group->second)
                    if (impl.seq == e.dispatch_seq) { chosen = &impl; break; }
            if (chosen && chosen->kind == JChangeKind::Change) {
                // Best performance for a compile-time binding: fold the
                // constant tag into a direct call. The 4.6 slot is still
                // registered, but the hot path needs no table lookup.
                emit(make_inst(IR_CALL, R(d), 0, 0,
                               static_cast<int64_t>(chosen->index)));
            } else {
                // @Lchange (or a future runtime extension) must go through
                // the frozen slot page so rebinding remains observable.
                emit(make_inst(IR_DISPATCH, R(d),
                               static_cast<uint8_t>(e.dispatch_seq), 0,
                               static_cast<int64_t>(owner)));
            }
        } else if (sig.is_extern) {
            // 10.1: source-level call to a declared ABI symbol.
            emit(make_inst(IR_FFI_CALL, R(d),
                           static_cast<uint8_t>(e.args.size()), 0,
                           static_cast<int64_t>(sig.ffi_sym_index)));
        } else {
            auto call = make_inst(IR_CALL, R(d), 0, 0,
                                  static_cast<int64_t>(sig.index));
            if (sig.ret == JType::Full) call.flags = 1;
            emit(call);
        }
        if (sig.ret == JType::Full) {
            if (d + 1 >= REG_BUDGET)
                err({e.line, e.col}, ec::kBudget,
                    "no adjacent register pair for the full result of '" +
                    e.name + "' (C=" + std::to_string(REG_BUDGET) + ")");
            next_temp_ = d + 2;
        } else {
            next_temp_ = d + 1;
        }
        return {d, sig.ret};
    }

    // ---- statement generation ------------------------------------------
    // A source-level scope. Every `{ ... }` is one (bare block, if/else
    // branch, loop body) and so is the whole for-statement, so `for (int i...)`
    // cannot leak `i`. Shadowing is resolved at COMPILE time: the outer binding
    // is saved and restored, and each declaration gets its own frame slot, so
    // scoping costs nothing at run time.
    struct Scope {
        Codegen& cg;
        std::vector<std::pair<std::string, VarInfo>> saved;   // shadowed outer
        std::vector<std::string> declared;                    // born here
        uint32_t holder_mark;
        explicit Scope(Codegen& g)
            : cg(g), holder_mark(g.next_var_) { cg.scope_stack_.emplace_back(); }
        ~Scope() {
            // Drop everything this scope introduced, then put back whatever it
            // shadowed. Without the first loop a block-local name would stay
            // visible after the block (pre-existing leak).
            for (const auto& n : declared) cg.vars_.erase(n);
            for (auto& kv : saved) cg.vars_[kv.first] = kv.second;
            cg.next_var_ = holder_mark;        // the holder is a stack
            cg.scope_stack_.pop_back();
        }
        // Called before generating a statement: if it declares a name that is
        // visible from an enclosing scope, park the outer binding.
        void before_decl(const Stmt& st) {
            if (st.kind != StmtKind::VarDecl) return;
            declared.push_back(st.name);
            auto it = cg.vars_.find(st.name);
            if (it != cg.vars_.end()) {
                saved.push_back(*it);
                cg.vars_.erase(it);
            }
        }
    };

    void gen_stmts(const std::vector<StmtPtr>& body) {
        for (const auto& s : body) gen_stmt(*s);
    }

    void gen_scoped(const std::vector<StmtPtr>& body) {
        Scope sc(*this);
        for (const auto& st : body) {
            sc.before_decl(*st);
            gen_stmt(*st);
        }
    }

    void gen_stmt(const Stmt& s) {
        switch (s.kind) {
            case StmtKind::VarDecl: {
                if (vars_.count(s.name))
                    err({s.line, s.col}, ec::kScope, "duplicate variable '" + s.name +
                                "' in this scope");
                const JType decl = resolve_param(s.declared, s.type_name,
                                                 fn_name_, s.line);
                // `type[] ts = {...}` / `type ts[2] = {...}`: a compile-time
                // list of descriptors. Storage is unchanged -- `type` still has
                // none -- so this declares a name, not a slot.
                if (decl == JType::Type && s.array_len != 0) {
                    std::vector<std::string> list;
                    for (const auto& el : s.array_init) {
                        if (el->kind != ExprKind::Var)
                            err({el->line, el->col}, ec::kType,
                                "a type list holds type names, not expressions");
                        if (!class_of(el->name) && !is_builtin_type_name(el->name))
                            err({el->line, el->col}, ec::kUndecl,
                                "unknown type '" + el->name +
                                "' in the type list of '" + s.name + "'");
                        list.push_back(el->name);
                    }
                    if (s.array_len > 0 &&
                        static_cast<size_t>(s.array_len) != list.size())
                        err({s.line, s.col}, ec::kType,
                            "type list '" + s.name + "' declares " +
                            std::to_string(s.array_len) + " entries but lists " +
                            std::to_string(list.size()));
                    if (list.empty())
                        err({s.line, s.col}, ec::kType,
                            "type list '" + s.name + "' is empty");
                    VarInfo tv;
                    tv.type = JType::Type;
                    tv.cls = "type[]";
                    tv.is_typelist = true;
                    tv.tlist = std::move(list);
                    vars_[s.name] = std::move(tv);
                    break;
                }
                // `int[3] pos = {1,2,3};` -- one pool block plus one STORE per
                // element; the variable itself is the block handle (mpit), so
                // the existing `pos[i]` path works unchanged.
                if (s.array_len > 0) {
                    const int h = temp(s.line);
                    emit(make_inst(IR_POOL_ALLOC, R(h), alloc_src1(4, HT_INT), 0,
                                   s.array_len * 8));
                    next_temp_ = h + 1;
                    // Element expressions may reuse the register window, so the
                    // handle lives in a frame slot while they are evaluated.
                    const uint32_t hs = spill_value(h);
                    for (size_t i = 0; i < static_cast<size_t>(s.array_len); ++i) {
                        // Each element gets a fresh window: they are independent
                        // statements, and the handle is already in a slot.
                        next_temp_ = temp_base_;
                        // Omitted elements are zero-filled: the pool block may
                        // carry a previous lifetime's bytes.
                        Val it;
                        if (i < s.array_init.size()) {
                            it = eval(*s.array_init[i], temp_base_);
                        } else {
                            const int z = temp(s.line);
                            emit_mov_imm(z, 0, false);
                            it = {z, JType::Int};
                        }
                        it = coerce(it, s.declared, {s.line, s.col},
                                    "element " + std::to_string(i) + " of '" +
                                    s.name + "'");
                        const int hr = reload_value(hs, s.line);
                        emit(make_inst(IR_STORE, 0, R(hr), R(it.reg),
                                       static_cast<int64_t>(i) * 8));
                    }
                    VarInfo vi = alloc_var(JType::Valt, s.line);
                    vi.array_len = static_cast<size_t>(s.array_len);
                    vars_[s.name] = vi;
                    store_var(vi, {reload_value(hs, s.line), JType::Valt}, s.line);
                    break;
                }
                if (decl == JType::Type) {
                    // A cit descriptor: compile-time name, no storage. B1: the
                    // name may come from a `type[]` slot or another `type` var.
                    VarInfo tv;
                    tv.type = JType::Type;
                    tv.frame = false;
                    tv.slot = 0;
                    if (s.expr) {
                        const Expr& ex = *s.expr;
                        if (ex.kind == ExprKind::Var) {
                            auto vit = vars_.find(ex.name);
                            if (vit != vars_.end() && vit->second.type == JType::Type)
                                tv.cls = vit->second.cls;
                            else if (class_of(ex.name) ||
                                     ex.name == "int" || ex.name == "bool" ||
                                     ex.name == "f64" || ex.name == "f32" ||
                                     ex.name == "full" || ex.name == "valt" ||
                                     ex.name == "str")
                                tv.cls = ex.name;
                            else
                                err({s.line, s.col}, ec::kType,
                                    "'type' initialiser '" + ex.name +
                                    "' is not a type descriptor");
                        } else if (ex.kind == ExprKind::Index &&
                                   ex.a && ex.a->kind == ExprKind::Var &&
                                   ex.b && ex.b->kind == ExprKind::IntLit) {
                            auto vit = vars_.find(ex.a->name);
                            if (vit == vars_.end() || !vit->second.is_typelist)
                                err({s.line, s.col}, ec::kType,
                                    "'" + ex.a->name + "' is not a type[] list");
                            if (ex.b->ival < 0 ||
                                static_cast<size_t>(ex.b->ival) >= vit->second.tlist.size())
                                err({s.line, s.col}, ec::kArgs,
                                    "type list index out of range");
                            tv.cls = vit->second.tlist[static_cast<size_t>(ex.b->ival)];
                        } else {
                            err({s.line, s.col}, ec::kType,
                                "'type' needs a type name, type variable, or constant type[] index");
                        }
                    } else {
                        tv.cls = s.type_name;
                    }
                    vars_[s.name] = tv;
                    break;
                }
                Val v = eval_want(s.expr, decl, temp_base_);
                v = coerce(v, decl, {s.line, s.col},
                           "initialiser of '" + s.name + "'");
                VarInfo vi = alloc_var(decl, s.line);
                vi.cls = (decl == JType::Obj || decl == JType::Ptr)
                             ? s.type_name : std::string();
                if (auto ad = addr_disp_.find(s.name); ad != addr_disp_.end()) {
                    vi.addressed = true;
                    vi.addr_disp = ad->second;
                }
                vars_[s.name] = vi;
                store_var(vi, v, s.line);
                // Remember a literal initialiser: the bounded-loop proof needs
                // to know the counter's starting value.
                const_int_.erase(s.name);
                if (decl == JType::Int && s.expr &&
                    s.expr->kind == ExprKind::IntLit && s.array_len == 0)
                    const_int_[s.name] = s.expr->ival;
                break;
            }
            case StmtKind::ChangeLoad: {
                const JRootChange* rc = root_of(s.name);
                if (!rc)
                    err({s.line, s.col}, ec::kUndecl,
                        "$load/$unload names an unknown change root '" + s.name + "'");
                auto main_it = sigs_.find(rc->name + "$" + rc->main_name);
                if (main_it == sigs_.end())
                    err({s.line, s.col}, ec::kCall,
                        "change root '" + s.name + "' has no dispatcher");
                std::string target = rc->name + "$none";
                const auto def = change_default_.find(rc->name);
                if (def != change_default_.end()) target = def->second;
                if (s.load_on && !s.type_name.empty())
                    target = rc->name + "$impl$" + s.type_name;
                auto t = sigs_.find(target);
                if (t == sigs_.end())
                    err({s.line, s.col}, ec::kCall,
                        "no child change '" + s.type_name + "' on '" +
                        s.name + "'");
                const uint32_t si = static_cast<uint32_t>(out_.change_sets.size());
                // `$load` writes the slot; `$unload` clears it so dispatch
                // falls back to the @Lchange entry on the chain (or to $none).
                out_.change_sets.push_back({main_it->second.index, 0,
                                            t->second.index, false,
                                            static_cast<uint8_t>(s.load_on ? 0 : 1)});
                emit(make_inst(IR_CHANGE_SET, 0, 0, 0,
                               static_cast<int64_t>(si)));
                break;
            }
            case StmtKind::Assign: {
                // Any write invalidates the "literal initialiser" fact.
                const_int_.erase(s.name);
                auto it = vars_.find(s.name);
                // `x = v` inside a method, where `x` is a field: that is
                // `this.x = v`, so it goes through the handle.
                if (it == vars_.end() && cur_class_ && has_this_) {
                    const int fi = field_index(cur_class_, s.name);
                    if (fi >= 0) {
                        Val th = this_val(s.line);
                        const uint32_t hs = spill_value(th.reg);
                        Val v = eval_want(s.expr, cur_class_->fields[fi].type,
                                          temp_base_);
                        v = coerce(v, cur_class_->fields[fi].type, {s.line, s.col},
                                   "field '" + s.name + "'");
                        const int hr = reload_value(hs, s.line);
                        emit(make_inst(IR_STORE, 0, R(hr), R(v.reg),
                                       static_cast<int64_t>(fi) * 8));
                        break;
                    }
                }
                if (it == vars_.end())
                    err({s.line, s.col}, ec::kUndecl, "assignment to undeclared variable '" + s.name + "'");
                require_mutable(s.name, {s.line, s.col});
                // Self-assignment writes the result into the variable's own
                // slot; `x = x + 1` then costs one LEA instead of LEA + MOV.
                // Assign straight into the variable's own slot: `x = x + 1`
                // then costs one LEA with no follow-up copy. Safe because the
                // operands are read before the destination is written.
                const int forced = it->second.frame
                                       ? -1 : static_cast<int>(it->second.slot);
                Val v = eval_want(s.expr, it->second.type, temp_base_, forced);
                v = coerce(v, it->second.type, {s.line, s.col},
                           "assignment to '" + s.name + "'");
                store_var(it->second, v, s.line);
                break;
            }
            case StmtKind::IndexAssign: {
                auto it = vars_.find(s.name);
                if (it == vars_.end() && cur_class_ && has_this_) {
                    // `data[n] = v` where `data` is a FIELD: load the handle out
                    // of `this` first, then store through it.
                    const int fi = field_index(cur_class_, s.name);
                    if (fi >= 0) {
                        if (cur_class_->fields[fi].type != JType::Valt)
                            err({s.line, s.col}, ec::kType,
                                "indexed assignment needs a valt field; '" +
                                s.name + "' is " +
                                jtype_name(cur_class_->fields[fi].type));
                        const int hreg = temp(s.line);
                        Val tv = this_val(s.line);          // register or RELOAD
                        emit(make_inst(IR_LOAD, R(hreg), R(tv.reg), 0,
                                       static_cast<int64_t>(fi) * 8));
                        uint32_t sh = spill_value(hreg);
                        if (s.index->kind == ExprKind::IntLit && s.index->ival >= 0) {
                            Val v = eval(*s.expr, temp_base_);
                            require_type(v.type, JType::Int, {s.line, s.col},
                                         "indexed assignment");
                            const int rh = reload_value(sh, s.line);
                            emit(make_inst(IR_STORE, 0, R(rh), R(v.reg),
                                           s.index->ival * 8));
                        } else {
                            Val idx = eval(*s.index, temp_base_);
                            require_type(idx.type, JType::Int, {s.line, s.col}, "subscript");
                            const uint32_t si = spill_value(idx.reg);
                            Val v = eval(*s.expr, temp_base_);
                            require_type(v.type, JType::Int, {s.line, s.col},
                                         "indexed assignment");
                            const uint32_t sv = spill_value(v.reg);
                            const int rh = reload_value(sh, s.line);
                            const int ri = reload_value(si, s.line);
                            const int rv = reload_value(sv, s.line);
                            // The dynamic STORE takes a BYTE offset: element
                            // index must be shifted by 3 first (the local-variable
                            // path below does the same).
                            const int off = temp(s.line);
                            auto sh = make_inst(IR_SHL, R(off), R(ri), 0, 3);
                            sh.flags = 1;
                            emit(sh);
                            emit(make_inst(IR_STORE, R(rv), R(rh), R(off), -1));
                        }
                        break;
                    }
                }
                if (it == vars_.end())
                    err({s.line, s.col}, ec::kUndecl, "index assignment to undeclared '" + s.name + "'");
                require_mutable(s.name, {s.line, s.col});
                if (it->second.type == JType::Str) {
                    // `s[i] = <one-char str>` writes one byte in place; the
                    // string's length is unchanged and out-of-range is caught.
                    const int hreg = [&]() -> int {
                        if (!it->second.frame && !it->second.addressed)
                            return static_cast<int>(it->second.slot);
                        int d = temp(s.line);
                        if (it->second.addressed) {
                            auto ld = make_inst(IR_STACK_LOAD, R(d), 0, 0,
                                                it->second.addr_disp);
                            ld.flags = 1;
                            emit(ld);
                        } else {
                            emit(make_inst(IR_RELOAD, R(d), 0, 0,
                                           it->second.slot));
                        }
                        next_temp_ = d + 1;
                        return d;
                    }();
                    const uint32_t hs = spill_value(hreg);
                    if (s.index->kind == ExprKind::IntLit && s.index->ival >= 0) {
                        Val v = eval(*s.expr, temp_base_);
                        require_type(v.type, JType::Str, {s.line, s.col},
                                     "string indexed assignment");
                        const int ch = temp(s.line);
                        emit(make_inst(IR_LOAD_BYTE, R(ch), R(v.reg), 0, 0));
                        const int rh = reload_value(hs, s.line);
                        auto st = make_inst(IR_STORE_BYTE, R(ch), R(rh), 0,
                                            s.index->ival);
                        st.flags = HT_STR;
                        emit(st);
                    } else {
                        Val idx = eval(*s.index, temp_base_);
                        require_type(idx.type, JType::Int, {s.line, s.col},
                                     "subscript");
                        const uint32_t si = spill_value(idx.reg);
                        Val v = eval(*s.expr, temp_base_);
                        require_type(v.type, JType::Str, {s.line, s.col},
                                     "string indexed assignment");
                        const uint32_t sv = spill_value(v.reg);
                        const int rv = reload_value(sv, s.line);
                        const int ch = temp(s.line);
                        emit(make_inst(IR_LOAD_BYTE, R(ch), R(rv), 0, 0));
                        const int rh = reload_value(hs, s.line);
                        const int ri = reload_value(si, s.line);
                        auto st = make_inst(IR_STORE_BYTE, R(ch), R(rh), R(ri), -1);
                        st.flags = HT_STR;
                        emit(st);
                    }
                    break;
                }
                if (it->second.type != JType::Valt)
                    err({s.line, s.col}, ec::kType,
                        "indexed assignment needs a valt or str base; '" + s.name +
                        "' is " + jtype_name(it->second.type));
                const bool stack_wr = is_stack_var(s.name);
                if (stack_wr) {
                    // v2 stack array write: one indexed store into the RAM area.
                    if (s.index->kind == ExprKind::IntLit && s.index->ival >= 0) {
                        Val v = eval(*s.expr, temp_base_);
                        require_type(v.type, JType::Int, {s.line, s.col}, "indexed assignment");
                        auto st = make_inst(IR_STACK_STORE, R(v.reg),
                                            static_cast<uint8_t>(stack_id(s.name)),
                                            0, stack_disp(s.name) + s.index->ival * 8);
                        st.flags = 1;
                        emit(st);
                    } else {
                        Val idx = eval(*s.index, temp_base_);
                        require_type(idx.type, JType::Int, {s.line, s.col}, "subscript");
                        uint32_t si = spill_value(idx.reg);
                        Val v = eval(*s.expr, temp_base_);
                        require_type(v.type, JType::Int, {s.line, s.col}, "indexed assignment");
                        uint32_t sv = spill_value(v.reg);
                        int ri = reload_value(si, s.line);
                        int rv = reload_value(sv, s.line);
                        int off = temp(s.line);
                        auto sh = make_inst(IR_SHL, R(off), R(ri), 0, 3);
                        sh.flags = 1;
                        emit(sh);
                        emit(make_inst(IR_STACK_STORE, R(rv),
                                       static_cast<uint8_t>(stack_id(s.name)),
                                       R(off), stack_disp(s.name)));
                    }
                    break;
                }
                int handle;
                if (it->second.frame) {
                    handle = temp(s.line);
                    emit(make_inst(IR_RELOAD, R(handle), 0, 0,
                                   static_cast<int64_t>(it->second.slot)));
                } else {
                    handle = static_cast<int>(it->second.slot);
                }
                uint32_t sh = spill_value(handle);
                if (s.index->kind == ExprKind::IntLit && s.index->ival >= 0) {
                    Val v = eval(*s.expr, temp_base_);
                    require_type(v.type, JType::Int, {s.line, s.col}, "indexed assignment");
                    int rh = reload_value(sh, s.line);
                    emit(make_inst(IR_STORE, 0, R(rh), R(v.reg),
                                   s.index->ival * 8));
                } else {
                    Val idx = eval(*s.index, temp_base_);
                    require_type(idx.type, JType::Int, {s.line, s.col}, "subscript");
                    uint32_t si = spill_value(idx.reg);
                    Val v = eval(*s.expr, temp_base_);
                    require_type(v.type, JType::Int, {s.line, s.col}, "indexed assignment");
                    uint32_t sv = spill_value(v.reg);
                    int rh = reload_value(sh, s.line);
                    int ri = reload_value(si, s.line);
                    int rv = reload_value(sv, s.line);
                    int off = temp(s.line);
                    auto sh = make_inst(IR_SHL, R(off), R(ri), 0, 3);
                    sh.flags = 1;
                    emit(sh);
                    // imm=-1: value in dst, byte offset in src2.
                    emit(make_inst(IR_STORE, R(rv), R(rh), R(off), -1));
                }
                break;
            }
            case StmtKind::Try: {
                const size_t l_catch = new_label(), l_exit = new_label();
                // The error code lands in a frame slot created here, so the
                // catch body can read it as an ordinary int.
                VarInfo ev;
                ev.type  = JType::Int;
                ev.frame = true;
                ev.slot  = slots(1);
                vars_[s.name] = ev;
                auto tb = make_inst(IR_TRY_BEGIN, 0,
                                    static_cast<int64_t>(ev.slot), 0, 0);
                // flags bit0 = write-undo is requested somewhere in the body.
                // `again` lives in the CATCH body, so the scan must cover
                // both halves: the try body can nest further tries whose catch
                // blocks retry with undo.
                tb.flags = (contains_wundo(s.body) || contains_wundo(s.else_body))
                               ? 1 : 0;
                emit(tb);
                // The catch address is an imm field patched like a jump target:
                // labels are ids until `mark`, never absolute PCs.
                fixups_.push_back({here() - 1, l_catch});
                tries_.push_back({l_exit, loops_.size()});
                gen_scoped(s.body);
                emit(make_inst(IR_TRY_END, 0, 0, 0, 0));
                emit_jump(IR_JUMP, 0, l_exit);
                mark(l_catch);
                gen_scoped(s.else_body);
                emit(make_inst(IR_TRY_EXIT, 0, 0, 0, 0));   // fallthrough == break
                tries_.pop_back();
                mark(l_exit);
                break;
            }
            case StmtKind::Again: {
                auto a = make_inst(IR_AGAIN, 0, 0, 0, 0);
                a.flags = s.wundo ? 1 : 0;   // bit0 = write-undo
                emit(a);
                break;
            }
            case StmtKind::Switch: {
                // The subject is evaluated once; each case is a compare and a
                // branch, so a switch costs the same as a chain of ifs with no
                // hidden jump table (and works for strings via STR_CMP).
                Val subj = eval(*s.expr, temp_base_);
                // A case expression is evaluated from `temp_base_`, which may
                // reuse the subject's register: park it first (a `switch` on a
                // call result such as `switch(error())` hits this).
                const uint32_t subj_park = spill_value(subj.reg);
                const bool str_subject = (subj.type == JType::Str ||
                                          subj.type == JType::Valt);
                if (!str_subject && subj.type != JType::Int &&
                    subj.type != JType::Bool)
                    err({s.line, s.col}, ec::kType,
                        "switch subject must be int, bool or str, got " +
                        std::string(jtype_name(subj.type)));
                std::vector<size_t> bodies;
                const size_t l_else = new_label();
                for (const auto& c : s.body) {
                    Val cv = eval(*c->expr, temp_base_);
                    const size_t l_body = new_label();
                    bodies.push_back(l_body);
                    const int sr = reload_value(subj_park, c->line);
                    int cond;
                    if (str_subject) {
                        require_type(cv.type, JType::Str, {c->line, 1}, "case value");
                        cond = temp(c->line);
                        emit(make_inst(IR_STR_CMP, R(cond), R(sr), R(cv.reg), 0));
                        auto eq = make_inst(IR_ICMP, R(cond), R(cond), 0, 0);
                        eq.flags = 0x08;            // equal, immediate 0
                        emit(eq);
                    } else {
                        cond = temp(c->line);
                        auto eq = make_inst(IR_ICMP, R(cond), R(sr),
                                            R(cv.reg), 0);
                        eq.flags = 0x00;            // equal, register
                        emit(eq);
                    }
                    emit_jump(IR_BRANCH_TRUE, R(cond), l_body);
                    next_temp_ = temp_base_;
                }
                const size_t l_done = new_label();
                switches_.push_back({l_done, loops_.size()});
                emit_jump(IR_JUMP, 0, l_else);
                for (size_t i = 0; i < s.body.size(); ++i) {
                    mark(bodies[i]);
                    gen_scoped(s.body[i]->body);
                    emit_jump(IR_JUMP, 0, l_done);
                }
                mark(l_else);
                gen_scoped(s.else_body);
                mark(l_done);
                switches_.pop_back();
                break;
            }
            case StmtKind::Read: {
                if (!m_.env.allow_io)
                    err({s.line, s.col}, ec::kBuiltin,
                        "IO is disabled by the entry environment (~> [false, ...])");
                // `cin >> x` / `T x << cin`: one IR_READ into the target slot.
                uint8_t kind = 0;
                VarInfo vi;
                if (s.declared != JType::Error) {
                    vi = alloc_var(s.declared, s.line);
                    vars_[s.name] = vi;
                } else {
                    auto it = vars_.find(s.name);
                    if (it == vars_.end())
                        err({s.line, s.col}, ec::kUndecl,
                            "cin >> undeclared variable '" + s.name + "'");
                    require_mutable(s.name, {s.line, s.col});
                    vi = it->second;
                }
                switch (vi.type) {
                    case JType::Int:     kind = 0; break;
                    case JType::Bool:    kind = 1; break;
                    case JType::Float32: kind = 2; break;
                    case JType::Float:   kind = 3; break;
                    case JType::Valt:
                    case JType::Str:     kind = 4; break;
                    default:
                        err({s.line, s.col}, ec::kType,
                            "cin cannot read into " + std::string(jtype_name(vi.type)));
                }
                if (vi.frame) {
                    const int d = temp(s.line);
                    auto rd = make_inst(IR_READ, R(d), 0, 0, 0);
                    rd.flags = kind;
                    emit(rd);
                    emit(make_inst(IR_SPILL, 0, R(d), 0, vi.slot));
                } else {
                    auto rd = make_inst(IR_READ, R(vi.slot), 0, 0, 0);
                    rd.flags = kind;
                    emit(rd);
                }
                break;
            }
            case StmtKind::MemberAssign: {
                // `p.x = v`: the object handle is parked while the value is
                // evaluated, so the value's temporaries cannot clobber it.
                if (s.index->a && s.index->a->kind == ExprKind::Var)
                    require_mutable(s.index->a->name, {s.line, s.col});
                Val b = eval(*s.index->a, temp_base_);
                const JClass* c = class_of(b.cls);
                if (!c) err({s.line, s.col}, ec::kType,
                            "field assignment needs an object");
                const int fi = field_index(c, s.index->name);
                if (fi < 0) err({s.line, s.col}, ec::kUndecl,
                                "class '" + b.cls + "' has no field '" +
                                s.index->name + "'");
                const uint32_t hs = spill_value(b.reg);
                Val v = eval(*s.expr, temp_base_);
                v = coerce(v, c->fields[fi].type, {s.line, s.col},
                           "field '" + s.index->name + "'");
                const int hr = reload_value(hs, s.line);
                emit(make_inst(IR_STORE, 0, R(hr), R(v.reg),
                               static_cast<int64_t>(fi) * 8));
                break;
            }
            case StmtKind::Cout: {
                // `cout << e;` writes the value with no extra newline: the
                // literal carries its own '\n'.
                Val v = eval(*s.expr, temp_base_);
                emit_print(v, false, s.line);
                break;
            }
            case StmtKind::Block:
                gen_scoped(s.body);
                break;
            case StmtKind::Return: {
                if (ret_type_ == JType::Void) {
                    if (s.expr) err({s.line, s.col}, ec::kReturn, "void function cannot return a value");
                    emit(make_inst(IR_RET_VOID));
                } else {
                    if (!s.expr) err({s.line, s.col}, ec::kReturn, "non-void function must return a value");
                    Val v = eval_want(s.expr, ret_type_, temp_base_);
                    v = coerce(v, ret_type_, {s.line, s.col}, "return");
                    if (ret_type_ == JType::Full) {
                        // 128-bit register-pair return: hi in src1, lo in src2,
                        // flags=1. No pool box, no allocation on return.
                        auto ret = make_inst(IR_RET, 0, R(v.reg),
                                             R(v.reg + 1), 0);
                        ret.flags = 1;
                        emit(ret);
                    } else {
                        emit(make_inst(IR_RET, 0, R(v.reg), 0, 0));
                    }
                }
                break;
            }
            case StmtKind::ExprStmt:
                (void)eval(*s.expr, temp_base_);
                break;
            case StmtKind::If: {
                // A dense `==` chain becomes a jump table before anything else
                // is emitted; if the shape does not fit, fall through to the
                // ordinary compare-and-branch form.
                if (try_table_dispatch(s)) break;
                Val c = eval(*s.expr, temp_base_);
                require_type(c.type, JType::Bool, {s.line, s.col}, "if condition");
                size_t l_else = new_label();
                size_t l_done = new_label();
                emit_jump(IR_BRANCH_FALSE, R(c.reg), l_else);
                gen_scoped(s.body);        // the two branches never collide
                emit_jump(IR_JUMP, 0, l_done);
                mark(l_else);
                gen_scoped(s.else_body);
                mark(l_done);
                break;
            }
            case StmtKind::ForEach: {
                // `for (auto x : arr)`: the array is a fixed-length one whose
                // size was written at the declaration, so the loop unrolls at
                // compile time -- no loop counter, no length lookup, and the
                // element offset is a constant.
                if (s.expr->kind != ExprKind::Var)
                    err({s.line, s.col}, ec::kType,
                        "range-for needs a named array");
                auto arr = vars_.find(s.expr->name);
                if (arr == vars_.end())
                    err({s.line, s.col}, ec::kType,
                        "range-for names an unknown variable '" +
                        s.expr->name + "'");
                const bool tpl_container = [&] {
                    if (s.declared == JType::Error) return false;
                    if (arr->second.type != JType::Obj) return false;
                    auto t = templates_.find(arr->second.cls);
                    if (t == templates_.end()) return false;
                    // D4: the unified iterator protocol (@logic begin/end)
                    // always takes precedence over indexed size()/get().
                    auto cl_it = class_logic_.find(arr->second.cls);
                    if (cl_it != class_logic_.end() &&
                        cl_it->second.count("begin") &&
                        cl_it->second.count("end"))
                        return false;
                    bool has_size = false, has_get = false;
                    for (const auto& m : t->second->funcs) {
                        if (m.name == "size") has_size = true;
                        if (m.name == "get")  has_get = true;
                    }
                    return has_size && has_get;
                }();
                if (tpl_container) {
                    // `for (int x : v)` over a GENERIC container: an indexed loop
                    // over `size()` / `get(i)`. The declared element type is what
                    // binds `T`, and both calls go through the normal method
                    // path, so this needs no new IR -- just three synthesized
                    // expressions and a hand-rolled loop frame.
                    auto mk_e = [&](ExprKind k, const std::string& nm) {
                        auto e = std::make_unique<Expr>();
                        e->kind = k; e->name = nm;
                        e->line = s.line; e->col = s.col;
                        return e;
                    };
                    const std::string idx = "__ri" + std::to_string(s.line) + "_" +
                                            std::to_string(next_slot_) + "_idx";
                    // The counter lives in a real variable, so it survives the
                    // body (which may allocate its own temporaries).
                    {
                        VarInfo iv = alloc_var(JType::Int, s.line);
                        const int t0 = temp(s.line);
                        emit_mov_imm(t0, 0, false);
                        store_var(iv, {t0, JType::Int}, s.line);
                        vars_[idx] = iv;
                    }
                    const size_t l_loop = new_label(), l_end = new_label();
                    mark(l_loop);
                    // idx < v.size()
                    {
                        auto cond = std::make_unique<Expr>();
                        cond->kind = ExprKind::Binary; cond->op = "<";
                        cond->line = s.line; cond->col = s.col;
                        cond->a = mk_e(ExprKind::Var, idx);
                        auto sz = std::make_unique<Expr>();
                        sz->kind = ExprKind::MethodCall; sz->name = "size";
                        sz->line = s.line; sz->col = s.col;
                        sz->a = mk_e(ExprKind::Var, s.expr->name);
                        cond->b = std::move(sz);
                        Val c = eval(*cond, temp_base_);
                        emit_jump(IR_BRANCH_FALSE, R(c.reg), l_end);
                    }
                    // T x = v.get(idx);
                    {
                        auto decl = std::make_unique<Stmt>();
                        decl->kind = StmtKind::VarDecl;
                        decl->name = s.name; decl->declared = s.declared;
                        decl->type_name = s.type_name;
                        decl->line = s.line; decl->col = s.col;
                        auto getc = std::make_unique<Expr>();
                        getc->kind = ExprKind::MethodCall; getc->name = "get";
                        getc->line = s.line; getc->col = s.col;
                        getc->a = mk_e(ExprKind::Var, s.expr->name);
                        getc->args.push_back(mk_e(ExprKind::Var, idx));
                        decl->expr = std::move(getc);
                        gen_stmt(*decl);
                    }
                    gen_scoped(s.body);
                    // idx = idx + 1
                    {
                        auto upd = std::make_unique<Stmt>();
                        upd->kind = StmtKind::Assign; upd->name = idx;
                        upd->line = s.line; upd->col = s.col;
                        auto add = std::make_unique<Expr>();
                        add->kind = ExprKind::Binary; add->op = "+";
                        add->line = s.line; add->col = s.col;
                        add->a = mk_e(ExprKind::Var, idx);
                        add->b = mk_e(ExprKind::IntLit, "");
                        add->b->ival = 1;
                        upd->expr = std::move(add);
                        gen_stmt(*upd);
                    }
                    emit_jump(IR_JUMP, 0, l_loop);
                    mark(l_end);
                    break;
                }
                if (arr->second.type == JType::Obj) {
                    // Iterator protocol first: `begin`/`end` (function
                    // operators) plus `!=`/`++`/`*` (symbol operators). Every
                    // piece is a compile-time @logic binding, so the loop is a
                    // sequence of direct CALLs.
                    const JClass* cc0 = class_of(arr->second.cls);
                    const auto cl_it = class_logic_.find(arr->second.cls);
                    // The container supplies begin/end; the iterator it
                    // returns supplies !=, ++ and *. Only the first pair is
                    // knowable at this point.
                    const bool has_iter =
                        cc0 && cl_it != class_logic_.end() &&
                        cl_it->second.count("begin") && cl_it->second.count("end");
                    if (has_iter) {
                        Val cont = eval(*s.expr, temp_base_);
                        const uint32_t cont_park = spill_value(cont.reg);
                        auto call1 = [&](const char* op, uint32_t park) {
                            const int arg = reload_value(park, s.line);
                            return emit_logic_call1(cl_it->second.at(op),
                                                    {arg, JType::Obj}, s.line);
                        };
                        // The iterator type is whatever `begin` returns; the
                        // remaining operators are bound on THAT class.
                        std::string it_cls;
                        for (const auto& mf : m_.funcs)
                            if (mf.name == cl_it->second.at("begin")) {
                                it_cls = mf.ret_type_name;
                                break;
                            }
                        const auto it_tab = class_logic_.find(it_cls);
                        if (it_cls.empty() || it_tab == class_logic_.end() ||
                            !it_tab->second.count("!=") ||
                            !it_tab->second.count("++") ||
                            !it_tab->second.count("*"))
                            err({s.line, s.col}, ec::kType,
                                "range-for: iterator '" + it_cls +
                                "' needs @logic bindings for '!=', '++' and '*'");
                        Val iv0 = call1("begin", cont_park);
                        const uint32_t it_slot = slots(1);
                        emit(make_inst(IR_SPILL, 0, R(iv0.reg), 0, it_slot));
                        Val ev = call1("end", cont_park);
                        const uint32_t end_slot = slots(1);
                        emit(make_inst(IR_SPILL, 0, R(ev.reg), 0, end_slot));

                        VarInfo iv;
                        iv.type = JType::Int;
                        iv.frame = true;
                        iv.slot = slots(1);
                        vars_[s.name] = iv;

                        const size_t l_loop = new_label(), l_end = new_label();
                        mark(l_loop);
                        // Each CALL marshals through r0.., so the window is
                        // reset between phases; the iterator and the end value
                        // live in frame slots, never in registers.
                        next_temp_ = temp_base_;
                        const int il = reload_value(it_slot, s.line);
                        const int el = reload_value(end_slot, s.line);
                        Val ne = emit_logic_call(it_tab->second.at("!="),
                                                 {il, JType::Obj},
                                                 {el, JType::Obj}, s.line);
                        emit_jump(IR_BRANCH_FALSE, R(ne.reg), l_end);
                        next_temp_ = temp_base_;
                        const int il2 = reload_value(it_slot, s.line);
                        Val dv = emit_logic_call1(it_tab->second.at("*"),
                                                  {il2, JType::Obj}, s.line);
                        store_var(iv, dv, s.line);
                        gen_scoped(s.body);
                        next_temp_ = temp_base_;
                        const int il3 = reload_value(it_slot, s.line);
                        Val nv2 = emit_logic_call1(it_tab->second.at("++"),
                                                   {il3, JType::Obj}, s.line);
                        emit(make_inst(IR_SPILL, 0, R(nv2.reg), 0, it_slot));
                        emit_jump(IR_JUMP, 0, l_loop);
                        mark(l_end);
                        break;
                    }
                    // Fallback: a class with `__len()` and `__get(int)`.
                    const JClass* cc = class_of(arr->second.cls);
                    if (!cc || !sigs_.count(cc->name + "$__len") ||
                        !sigs_.count(cc->name + "$__get"))
                        err({s.line, s.col}, ec::kType,
                            "range-for needs a container: '" + arr->second.cls +
                            "' has no __len()/__get(int) pair");
                    Val obj = eval(*s.expr, temp_base_);
                    const uint32_t obj_park = spill_value(obj.reg);
                    Val nv = call_with_this(cc->name + "$__len",
                                            reload_value(obj_park, s.line),
                                            {}, s.line, temp_base_);
                    const uint32_t n_park = spill_value(nv.reg);
                    const std::string iname = "__idx@" + std::to_string(s.line);
                    VarInfo ix;
                    ix.type = JType::Int;
                    ix.frame = true;
                    ix.slot = slots(1);
                    vars_[iname] = ix;
                    const int z = temp(s.line);
                    emit_mov_imm(z, 0, false);
                    emit(make_inst(IR_SPILL, 0, R(z), 0, ix.slot));
                    // The element type is whatever `__get` returns: for a map
                    // that is an entry object, so the loop variable must keep
                    // that class name.
                    JType elem_ty = JType::Int;
                    std::string elem_cls;
                    // Method names are stored bare in the class; the
                    // "Class$name" form only exists after codegen prefixes it.
                    for (const auto& mf : cc->methods) {
                        if (mf.name == "__get") {
                            elem_ty = mf.ret;
                            elem_cls = mf.ret_type_name;
                            break;
                        }
                    }
                    VarInfo iv;
                    iv.type = elem_ty;
                    iv.cls = (elem_ty == JType::Obj) ? elem_cls : std::string();
                    iv.frame = true;
                    iv.slot = slots(1);
                    vars_[s.name] = iv;

                    const size_t l_loop = new_label(), l_end = new_label();
                    mark(l_loop);
                    emit(make_inst(IR_RELOAD, R(0), 0, 0, ix.slot));
                    emit(make_inst(IR_RELOAD, R(1), 0, 0, n_park));
                    auto cmp = make_inst(IR_ICMP, R(2), R(0), R(1), 0);
                    cmp.flags = cmp_flag("<");
                    emit(cmp);
                    emit_jump(IR_BRANCH_FALSE, R(2), l_end);
                    auto idx = std::make_unique<Expr>();
                    idx->kind = ExprKind::Var;
                    idx->name = iname;
                    idx->line = s.line;
                    std::vector<ExprPtr> idx_args;
                    idx_args.push_back(std::move(idx));
                    Val gv = call_with_this(cc->name + "$__get",
                                            reload_value(obj_park, s.line),
                                            idx_args, s.line, temp_base_);
                    store_var(iv, gv, s.line);
                    gen_scoped(s.body);
                    emit(make_inst(IR_RELOAD, R(0), 0, 0, ix.slot));
                    auto inc = make_inst(IR_ADD, R(1), R(0), 0, 1);
                    inc.flags = 1;
                    emit(inc);
                    emit(make_inst(IR_SPILL, 0, R(1), 0, ix.slot));
                    emit_jump(IR_JUMP, 0, l_loop);
                    mark(l_end);
                    vars_.erase(iname);
                    break;
                }

                if (arr->second.array_len == 0 &&
                    arr->second.type != JType::Valt)
                    err({s.line, s.col}, ec::kType,
                        "range-for needs an array: '" + s.expr->name +
                        "' is neither fixed-length nor a pool block");
                if (arr->second.array_len == 0) {
                    // Run-time length: a real loop. Variables live in the holder
                    // slots (r8/r9) while temporaries use r0..r7, so the skeleton
                    // below pins exactly three registers and lets the body work
                    // in the rest.
                    Val arrv = eval(*s.expr, temp_base_);
                    const uint32_t h_slot = spill_value(arrv.reg);
                    emit(make_inst(IR_RELOAD, R(0), 0, 0, h_slot));
                    emit(make_inst(IR_ALEN, R(1), R(0), 0, 0));
                    const uint32_t n_slot = spill_value(1);
                    VarInfo iv;
                    iv.type = JType::Int;
                    iv.frame = true;
                    iv.slot = slots(1);
                    vars_[s.name] = iv;
                    const uint32_t i_slot = slots(1);
                    const int z = temp(s.line);
                    emit_mov_imm(z, 0, false);
                    emit(make_inst(IR_SPILL, 0, R(z), 0, i_slot));

                    const size_t l_loop = new_label(), l_end = new_label();
                    mark(l_loop);
                    emit(make_inst(IR_RELOAD, R(0), 0, 0, i_slot));
                    emit(make_inst(IR_RELOAD, R(1), 0, 0, n_slot));
                    // Both operands are registers: bit 3 means "right operand
                    // is the immediate", so it must stay clear here.
                    auto ci = make_inst(IR_ICMP, R(2), R(0), R(1), 0);
                    ci.flags = cmp_flag("<");
                    emit(ci);
                    emit_jump(IR_BRANCH_FALSE, R(2), l_end);

                    emit(make_inst(IR_RELOAD, R(0), 0, 0, i_slot));
                    auto shl = make_inst(IR_SHL, R(1), R(0), 0, 3);   // i * 8
                    shl.flags = 1;
                    emit(shl);
                    emit(make_inst(IR_RELOAD, R(0), 0, 0, h_slot));
                    // imm = -1 marks "the offset lives in src2", matching the
                    // dynamic-subscript form (); imm = 0 would read a[0].
                    emit(make_inst(IR_LOAD, R(2), R(0), R(1), -1));
                    store_var(iv, {2, JType::Int}, s.line);

                    next_temp_ = 3;                  // the body owns r3..r7
                    gen_scoped(s.body);

                    emit(make_inst(IR_RELOAD, R(0), 0, 0, i_slot));
                    auto inc = make_inst(IR_ADD, R(1), R(0), 0, 1);
                    inc.flags = 1;
                    emit(inc);
                    emit(make_inst(IR_SPILL, 0, R(1), 0, i_slot));
                    emit_jump(IR_JUMP, 0, l_loop);
                    mark(l_end);
                    next_temp_ = temp_base_;
                    break;
                }
                const size_t n = arr->second.array_len;
                VarInfo iv = alloc_var(JType::Int, s.line);
                vars_[s.name] = iv;
                // Read the handle through the normal variable path (it may live
                // in a register or a frame slot), then park it: the body can
                // reuse every temporary.
                Val arrv = eval(*s.expr, temp_base_);
                const uint32_t arr_park = spill_value(arrv.reg);
                for (size_t k = 0; k < n; ++k) {
                    // Each unrolled copy starts from a clean window; without
                    // this the temporaries accumulate and hit the budget.
                    next_temp_ = temp_base_;
                    const int hh = reload_value(arr_park, s.line);
                    const int el = temp(s.line);
                    emit(make_inst(IR_LOAD, R(el), R(hh), 0,
                                   static_cast<int64_t>(k) * 8));
                    store_var(iv, {el, JType::Int}, s.line);
                    gen_scoped(s.body);
                }
                break;
            }
            case StmtKind::While: {
                size_t l_loop = new_label();
                mark(l_loop);
                Val c = eval(*s.expr, temp_base_);
                require_type(c.type, JType::Bool, {s.line, s.col}, "while condition");
                size_t l_done = new_label();
                emit_jump(IR_BRANCH_FALSE, R(c.reg), l_done);
                loops_.push_back({l_loop, l_done});
                // Proven BEFORE codegen of the body: the proof looks at the AST,
                // not at the emitted instructions.
                const bool bounded = bounded_loop(*s.expr, s.body);
                gen_scoped(s.body);
                loops_.pop_back();
                emit_jump(IR_JUMP, 0, l_loop, bounded ? 1 : 0);
                mark(l_done);
                break;
            }
            case StmtKind::For: {
                // init/cond/body/update share one scope, so `for (int i = ...)`
                // does not leak `i` after the loop.
                Scope sc(*this);
                if (s.init) {
                    sc.before_decl(*s.init);
                    gen_stmt(*s.init);
                }
                size_t l_loop = new_label();
                mark(l_loop);
                if (s.expr) {
                    Val c = eval(*s.expr, temp_base_);
                    require_type(c.type, JType::Bool, {s.line, s.col}, "for condition");
                    size_t l_done = new_label();
                    emit_jump(IR_BRANCH_FALSE, R(c.reg), l_done);
                    size_t l_cont = new_label();
                    loops_.push_back({l_cont, l_done});
                    gen_scoped(s.body);
                    loops_.pop_back();
                    mark(l_cont);
                    if (s.update) gen_stmt(*s.update);
                    emit_jump(IR_JUMP, 0, l_loop);
                    mark(l_done);
                } else {
                    size_t l_done = new_label();
                    size_t l_cont = new_label();
                    loops_.push_back({l_cont, l_done});
                    gen_scoped(s.body);
                    loops_.pop_back();
                    mark(l_cont);
                    if (s.update) gen_stmt(*s.update);
                    emit_jump(IR_JUMP, 0, l_loop);
                    mark(l_done);
                }
                break;
            }
            case StmtKind::Break: {
                const size_t depth =
                    tries_.empty() ? 0 : tries_.back().loop_depth;
                // `break` inside a switch case jumps past the switch, not to
                // an enclosing loop (C/C++ semantics).
                if (!switches_.empty() &&
                    switches_.back().loop_depth >= depth &&
                    loops_.size() <= switches_.back().loop_depth) {
                    emit_jump(IR_JUMP, 0, switches_.back().done);
                } else if (!loops_.empty() && loops_.size() > depth) {
                    emit_jump(IR_JUMP, 0, loops_.back().second);
                } else if (!tries_.empty()) {
                    // `break` inside a catch leaves the try and continues after.
                    emit(make_inst(IR_TRY_EXIT, 0, 0, 0, 0));
                    emit_jump(IR_JUMP, 0, tries_.back().exit_label);
                } else {
                    err({s.line, s.col}, ec::kControl, "break outside a loop");
                }
                break;
            }
            case StmtKind::Continue: {
                if (loops_.empty()) err({s.line, s.col}, ec::kControl, "continue outside a loop");
                emit_jump(IR_JUMP, 0, loops_.back().first);
                break;
            }
        }
    }

    // Conservative reachability: does this statement GUARANTEE a return?
    // A `while (true)` / `for (;;)` with no `break` never falls through, so it
    // counts; all other loops still do not. This can only reject a function
    // that falls off the end, never accept one that can return implicitly.
    static bool contains_break(const std::vector<StmtPtr>& body) {
        for (const auto& x : body) {
            if (!x) continue;
            if (x->kind == StmtKind::Break) return true;
            if (contains_break(x->body) || contains_break(x->else_body))
                return true;
        }
        return false;
    }
    static bool definitely_returns(const Stmt& s) {
        switch (s.kind) {
            case StmtKind::Return: return true;
            case StmtKind::If: {
                if (s.else_body.empty()) return false;
                auto block_returns = [](const std::vector<StmtPtr>& b) {
                    for (const auto& x : b)
                        if (definitely_returns(*x)) return true;
                    return false;
                };
                return block_returns(s.body) && block_returns(s.else_body);
            }
            case StmtKind::While:
                return s.expr && s.expr->kind == ExprKind::BoolLit &&
                       s.expr->bval && !contains_break(s.body);
            case StmtKind::For:
                return !s.expr && !contains_break(s.body);
            default: return false;
        }
    }
    static bool block_returns(const std::vector<StmtPtr>& body) {
        for (const auto& x : body)
            if (definitely_returns(*x)) return true;
        return false;
    }

    // Wire code for a field type. The mapping is explicit so the `.cls`
    // format does not move when JType is reordered.
    // The HandleType a pool block of this JType should carry. Only the types
    // that live in the pool map here; scalars never allocate.
    static uint8_t handle_type_of(JType t) {
        switch (t) {
            case JType::Valt: return HT_INT;
            case JType::Str:  return HT_STR;
            case JType::Obj:  return HT_OBJ;
            default:          return HT_RAW;
        }
    }

    // Encode the allocation FORM plus the block's HandleType into POOL_ALLOC's
    // src1: low 4 bits = form (4 frag / 0 nofrag), high 4 bits = HandleType.
    static uint8_t alloc_src1(uint8_t form, uint8_t htype) {
        return static_cast<uint8_t>((htype << 4) | (form & 0x0F));
    }

    static uint8_t class_code_of(JType t) {
        switch (t) {
            case JType::Int:     return CT_INT;
            case JType::Bool:    return CT_BOOL;
            case JType::Float:   return CT_FLOAT;
            case JType::Float32: return CT_FLOAT32;
            case JType::Full:    return CT_FULL;
            case JType::Valt:    return CT_MPIT;
            case JType::Str:     return CT_STR;
            case JType::Void:    return CT_VOID;
            case JType::Type:    return CT_TYPE;
            default:             return CT_OBJ;
        }
    }

    static std::string conds_text(const std::vector<JCond>& conds) {
        std::string s;
        for (size_t i = 0; i < conds.size(); ++i) {
            if (i) s += " && ";
            const JCond& c = conds[i];
            if (c.kind == JCond::Kind::Defined)
                s += "$ifdef(" + c.sym + ")";
            else
                s += "$if(" + c.sym + c.op + std::to_string(c.value) + ")";
        }
        return s;
    }

    static std::string complex_item_text(const JComplexItem& it) {
        using K = JComplexItem::Kind;
        switch (it.kind) {
            case K::Str: return "\"" + it.text + "\"";
            case K::Brace: {
                std::string s = "{";
                bool first = true;
                for (const auto& n : it.names) {
                    if (!first) s += ",";
                    s += n; first = false;
                }
                for (const auto& kv : it.binds) {
                    if (!first) s += ",";
                    s += kv.first + ":" + kv.second; first = false;
                }
                return s + "}";
            }
            case K::Angle:
                return "<" + (it.type == JType::Obj
                                  ? it.type_name
                                  : std::string(jtype_name(it.type))) + ">";
            case K::Cond: return conds_text(it.conds);
            case K::TypeParam: return "typename " + it.type_param;
            case K::Int:
                return it.text == "tag" ? "tag(" + std::to_string(it.ival) + ")"
                                        : std::to_string(it.ival);
            case K::Bool: return it.bval ? "true" : "false";
            case K::Nested: {
                std::string s = "[";
                for (size_t i = 0; i < it.nested.size(); ++i) {
                    if (i) s += ", ";
                    s += complex_item_text(it.nested[i]);
                }
                return s + "]";
            }
            case K::Ident: return it.text;
        }
        return {};
    }

    static std::string complex_text(const JComplexList& list) {
        std::string s = "[";
        for (size_t i = 0; i < list.items.size(); ++i) {
            if (i) s += ", ";
            s += complex_item_text(list.items[i]);
        }
        return s + "]";
    }

    // A sp_logic belongs to class `cls` when its owner is that class (Env /
    // Template) or its compound list explicitly references it via <ClassName>,
    // $Core::ClassName[::...] or a bare ClassName identifier.
    static bool sp_logic_for_class(const JSpLogic& sl, const std::string& cls) {
        if ((sl.owner == JSpLogic::Owner::Env ||
             sl.owner == JSpLogic::Owner::Template) &&
            sl.owner_name == cls)
            return true;
        const std::string qualified = "$Core::" + cls;
        auto item_hits = [&](const JComplexItem& it, auto& self) -> bool {
            using K = JComplexItem::Kind;
            if (it.kind == K::Angle)
                return it.type == JType::Obj && it.type_name == cls;
            if (it.kind == K::Ident)
                return it.text == cls || it.text == qualified ||
                       it.text.compare(0, qualified.size() + 2, qualified + "::") == 0;
            if (it.kind == K::Nested) {
                for (const auto& n : it.nested)
                    if (self(n, self)) return true;
            }
            return false;
        };
        for (const auto& it : sl.args.items)
            if (item_hits(it, item_hits)) return true;
        return false;
    }

    // One complete description per emitted class. Ids are assigned in name
    // order, so the same source always produces byte-identical `.cls` files.
    void build_class_descs() {
        std::vector<const JClass*> all;
        all.reserve(classes_.size());
        for (const auto& kv : classes_) all.push_back(kv.second);
        std::sort(all.begin(), all.end(),
                  [](const JClass* a, const JClass* b) { return a->name < b->name; });
        uint32_t id = 0;
        for (const JClass* c : all) {
            ClassDesc d;
            d.name  = c->name;
            d.id    = id++;
            d.align = 8;
            uint32_t off = 0;
            for (const auto& f : c->fields) {
                ClassFieldDesc fd;
                fd.name      = f.name;
                fd.type      = class_code_of(f.type);
                fd.type_name = f.type_name;
                fd.offset    = off;          // 8 bytes per slot, as the IR stores
                fd.size      = 8;
                fd.pad_before = 0;           // no holes between fields today
                off += 8;
                d.fields.push_back(std::move(fd));
            }
            d.size = (off + 7u) / 8u * 8u;
            d.tail_pad = d.size - off;
            if (templates_.count(c->name)) d.flags |= CLASS_TEMPLATE_RECORD;
            bool pad = d.tail_pad != 0;
            for (const auto& fd : d.fields) pad = pad || fd.pad_before != 0;
            if (pad) d.flags |= CLASS_HAS_PADDING;
            // JCLS v2: carry the sp_logic attributes attached to this class so
            // an external main program can compile against a library class.
            // Empty sp_logics keeps emitting JCLS v1 for old loaders.
            for (const auto& sl : m_.sp_logics) {
                if (sp_logic_for_class(sl, c->name))
                    d.sp_logics.emplace_back(sl.owner_name, complex_text(sl.args));
            }
            // JCLS v3: method table for external rebuild / introspection.
            for (const auto& meth : c->methods) {
                std::string sig = std::string(jtype_name(meth.ret)) + "(";
                for (size_t i = 0; i < meth.params.size(); ++i) {
                    if (i) sig += ",";
                    sig += jtype_name(meth.params[i].type);
                }
                sig += ")";
                d.methods.emplace_back(meth.name, std::move(sig));
            }
            out_.classes.push_back(std::move(d));
        }
    }

    static bool has_typelist_param(const JFunc& f) {
        for (const auto& p : f.params)
            if (p.is_typelist) return true;
        return false;
    }

    // One slot for a function that only exists as specialisations.
    void emit_typelist_stub(const JFunc& f) {
        Function fn;
        fn.name = f.name;
        fn.insts.push_back(make_inst(IR_MOV_IMM, R(0), 0, 0, 0));
        fn.insts.push_back(make_inst(IR_RET, R(0), 0, 0, 0));
        out_.functions.push_back(std::move(fn));
    }

    void gen_func(const JFunc& f, const std::string& as_name = std::string()) {
        fn_name_ = as_name.empty() ? f.name : as_name;
        Function fn;
        fn.name = fn_name_;
        fn_ = &fn;
        vars_.clear();
        next_slot_ = 0;
        next_temp_ = TEMP_BASE;
        labels_.clear();
        fixups_.clear();
        mod_bound_.clear();
        scan_mod_bounds(f.body_ref ? *f.body_ref : f.body);
        // v2 super-binding: prove local valt arrays are frame-local, assign
        // each a byte displacement in a shared contiguous RAM area.
        stack_vars_.clear();
        stack_total_ = 0;
        {
            std::map<std::string, int64_t> sa;
            find_stack_arrays(f, sa);
            int sid = 0;
            for (const auto& kv : sa) {
                const int64_t d = stack_total_;
                stack_vars_[kv.first] = {sid++, d};
                stack_total_ += ((kv.second + 7) & ~7LL);
            }
        }
        addr_disp_.clear();
        {
            std::unordered_set<std::string> taken;
            collect_addressed(f.body_ref ? *f.body_ref : f.body, taken);
            for (const auto& name : taken) {
                if (stack_vars_.count(name) || addr_disp_.count(name)) continue;
                addr_disp_[name] = stack_total_;
                stack_total_ += 8;
            }
        }
        ret_type_ = resolve_param(f.ret, f.ret_name, fn_name_, f.line);

        // The calling convention already put the arguments in r0..r(n-1) (a
        // `full` parameter consumes a pair), so a parameter IS its slot: no
        // prologue copies at all. The expression window starts right above
        // them and the variable holder grows down from LOCAL_TOP.
        // WIDE VARIABLE WINDOW (experimental, opt-in via JMS_WIDE_REGS=1):
        // let variables live in r5..r9 instead of only r8..r9, keeping acc
        // and r in GPRs through a dense dispatch instead of spilling per arm.
        // NOT enabled by default: automatic "call-free" detection was REJECTED
        // by the conformance suite (core_spill 8 params overlap the lent window;
        // lang_fixed_array / lang_div_live need >5 temps for nested exprs).
        holder_base_ = kHolderBase;
        // Automatic wide-window decision. The function is eligible ONLY if it
        // is call-free (no hidden CALLs from for-each / try / FFI / dispatch)
        // and has few enough parameters to leave a scratch window. The three
        // historical failures are all excluded here:
        //   core_spill (8 params), lang_iter_for (for-each CALLs),
        //   lang_div_live/lang_fixed_array (handled by speculative fallback).
        bool may_widen = wide_;
        if (may_widen && !fn_name_.empty()) {
            for (const auto& st : f.body)
                if (stmt_has_call(*st)) { may_widen = false; break; }
        }
        if (may_widen) {
            uint32_t args = 0;
            for (const auto& p : f.params)
                args += (p.type == JType::Full) ? 2u : 1u;
            if (cur_class_) args += 1;
            if (args < 5) holder_base_ = 5;
        }
        next_var_ = kHolderTop;
        // A record method receives its object handle in r0 as `this`.
        int arg_reg = 0;
        has_this_ = false;
        if (cur_class_) {
            this_vi_ = alloc_var(JType::Valt, f.line);
            store_var(this_vi_, {0, JType::Valt}, f.line);
            has_this_ = true;
            arg_reg = 1;
        }
        const bool packed = sigs_.count(fn_name_) &&
                            sigs_.at(fn_name_).packed_params;
        uint32_t extra_slot = 0;
        if (packed) extra_slot = spill_value(7);   // park extra-args block handle
        uint32_t word_off = has_this_ ? 1u : 0u;   // r0 holds implicit `this`
        for (size_t i = 0; i < f.params.size(); ++i) {
            // A `type[]` parameter is a descriptor list: it has no runtime
            // value and takes no argument register. The specialisation name
            // carries the list, and the body reads it from `tlist`.
            if (f.params[i].is_typelist) {
                VarInfo tv;
                tv.type = JType::Type;
                tv.is_typelist = true;
                tv.cls = "type[]";
                tv.tlist = typelist_binding(fn_name_, f.params[i].name);
                vars_[f.params[i].name] = tv;
                continue;
            }
            // A monomorphised instance sees its parameter types bound.
            const JType ptype = resolve_param(f.params[i].type,
                                              f.params[i].type_name,
                                              fn_name_, f.line);
            const bool pair = (ptype == JType::Full);
            const uint32_t w = pair ? 2u : 1u;
            if (!packed && word_off + w > REG_BUDGET)
                err({f.line, 1}, ec::kBudget, "parameters of '" + f.name +
                            "' need more than C=" +
                            std::to_string(REG_BUDGET) + " argument registers");
            // A parameter is a variable like any other: it takes a holder slot
            // when one is free (a MOV from its argument register) and falls
            // back to a frame slot otherwise. Holder slots are above the call
            // window, so these copies can never clobber a pending argument.
            VarInfo vi = alloc_var(ptype, f.line);
            vi.is_const_ref = f.params[i].is_const_ref;
            // An object parameter carries its class name; without it the body
            // cannot resolve `p.field`. A pointer carries its pointee name.
            if (ptype == JType::Obj || ptype == JType::Ptr)
                vi.cls = f.params[i].type_name;
            if (auto ad = addr_disp_.find(f.params[i].name);
                ad != addr_disp_.end()) {
                vi.addressed = true;
                vi.addr_disp = ad->second;
            }
            vars_[f.params[i].name] = vi;
            if (packed && word_off + w > 7) {
                next_temp_ = temp_base_;
                const int eh = reload_value(extra_slot, f.line);
                const int t0 = temp(f.line);
                emit(make_inst(IR_LOAD, R(t0), R(eh), 0,
                               static_cast<int64_t>((word_off - 7) * 8)));
                if (pair) {
                    const int t1 = temp(f.line);
                    emit(make_inst(IR_LOAD, R(t1), R(eh), 0,
                                   static_cast<int64_t>((word_off - 6) * 8)));
                    // Pair must be adjacent; allocate t1 = t0+1.
                    next_temp_ = t0 + 1;
                    emit(make_inst(IR_MOV_REG, R(t0 + 1), R(t1), 0, 0));
                }
                next_temp_ = t0 + (pair ? 2 : 1);
                store_var(vi, {t0, ptype}, f.line);
            } else {
                store_var(vi, {static_cast<int>(word_off), ptype}, f.line);
            }
            word_off += w;
        }
        temp_base_ = TEMP_BASE;
        next_temp_ = TEMP_BASE;
        if (!f.caps_from_env.empty()) {
            // Read each captured value out of the environment block. The env
            // handle arrived in r0; park it first so LOAD cannot clobber it.
            const uint32_t env_slot = spill_value(0);
            for (size_t ci = 0; ci < f.caps_from_env.size(); ++ci) {
                const int env_reg = reload_value(env_slot, f.line);
                const int tmp = temp(f.line);
                emit(make_inst(IR_LOAD, R(tmp), R(env_reg), 0,
                               static_cast<int64_t>((ci + 1) * 8)));
                const JType ctype = ci < f.caps_types.size()
                                        ? f.caps_types[ci] : JType::Int;
                const bool by_ref = ci < f.caps_is_ref.size() &&
                                    f.caps_is_ref[ci] != 0;
                if (by_ref) {
                    // tmp holds the stack pointer; keep it in a frame slot.
                    VarInfo cv;
                    cv.type = ctype;
                    cv.frame = true;
                    cv.ref_captured = true;
                    cv.ref_slot = slots(1);
                    emit(make_inst(IR_SPILL, 0, R(tmp), 0, cv.ref_slot));
                    vars_[f.caps_from_env[ci]] = cv;
                } else {
                    VarInfo cv = alloc_var(ctype, f.line);
                    store_var(cv, {tmp, ctype}, f.line);
                    vars_[f.caps_from_env[ci]] = cv;
                }
                next_temp_ = temp_base_;
            }
        }
        // Emit the stack-area hint BEFORE the body so label/inst indices are
        // stable; it is a no-op to both engines but tells the runtime how much
        // contiguous RAM this function's lowered arrays need.
        if (stack_total_ > 0)
            emit(make_inst(IR_STACK_AREA, 0, 0, 0, stack_total_));
        // Startup environment object: only emitted when the entry declared a
        // converter or the program actually uses `$Core::env::*`; ordinary
        // programs keep their exact code_hash and zero-step native path.
        if (need_env_init_ && fn_name_ == entry_name_) {
            const int d0 = temp(f.line);
            auto init = make_inst(IR_ENV, R(d0), 0, 0, 0);
            init.flags = static_cast<uint8_t>(
                (m_.env.allow_io ? 0x01 : 0) | (m_.env.encoding == "UTF-8" ? 0x02 : 0));
            emit(init);
            next_temp_ = d0 + 1;
            if (env_converter_index_ >= 0) {
                const int d1 = temp(f.line);
                emit(make_inst(IR_CALL, R(d1), 0, 0,
                               static_cast<int64_t>(env_converter_index_)));
                next_temp_ = d1 + 1;
                emit(make_inst(IR_ENV, 0, R(d1), 0, 6));   // ADOPT
            }
        }
        if (f.body_ref) gen_stmts(*f.body_ref);
        else            gen_stmts(f.body);

        // The translator appends an implicit "result 0" fall-through, which is
        // right for void but silently wrong for a value-returning function.
        // Checked AFTER codegen so statement-level diagnostics (break outside a
        // loop, etc.) are reported first.
        const auto& body_for_check = f.body_ref ? *f.body_ref : f.body;
        if (f.ret != JType::Void && !block_returns(body_for_check))
            err({f.line, 1}, ec::kDecl, "function '" + f.name + "' can reach the end without "
                        "returning a value; add a final return");

        for (const auto& fx : fixups_) {
            if (fx.label >= labels_.size() || labels_[fx.label].target < 0)
                err({f.line, 1}, ec::kInternal, "internal: unresolved label");
            fn.insts[fx.inst_index].imm = labels_[fx.label].target;
        }
        // ---- compile-time peephole (docs/FIXPLAN.md P10) ----------------
        // Everything decided HERE benefits BOTH engines: the template
        // interpreter executes one instruction instead of two, and the native
        // emitter skips a move entirely. Length never changes (labels stay
        // put), so a rewritten instruction is turned into a no-op instead of
        // being erased.
        peephole_moves(fn.insts);

        // ---- Range analysis: mark MOD dividends proven non-negative -----
        // Enables the backend's unsigned Mersenne fold (drops the signed
        // input handling). Conservative fixed-point; flag 0x40.
        mark_nonnegative_mod(fn.insts);

        // ---- SuperAllocator: CFG-based frame slot colouring -------------
        // Values live at the same time never share a slot; wide/live-heavy
        // slots get the hot low colours ("inverted overlap"). Both engines
        // read the same IR slot numbers, so the rewrite is engine-neutral.
        uint32_t sa_count = 0;
        if (!std::getenv("JMS_NO_SUPERALLOC"))
            sa_count = superalloc_frame_slots(fn.insts);
        (void)sa_count;

        fn.reg_count = PUBLIC_REG_BUDGET;   // 2.7: C resident slots
        fn.spill_count = std::max<uint32_t>(next_slot_, 8);
        out_.functions.push_back(std::move(fn));
        fn_ = nullptr;
    }
};

} // namespace

namespace {

// `MOV_IMM rA, k` followed by `MOV_REG rB, rA` is what a declaration produces
// (`int i = 0` materialises the constant then moves it). When rA is dead
// afterwards, the pair collapses into "load rB with k" plus a no-op:
//
//     MOV_IMM r0, 0        MOV_IMM r9, 0
//     MOV_REG r9, r0   ->  MOV_REG r9, r9   (self-move = no-op)
//
// The self-move is kept as an instruction on purpose: jump targets are indices
// into this vector, so removing an entry would silently move every label after
// it. The native emitter skips a self-move (zero bytes emitted) and the
// template interpreter's store is idempotent.
void peephole_moves(std::vector<IRInst>& code) {
    for (size_t i = 0; i + 1 < code.size(); ++i) {
        IRInst& a = code[i];
        IRInst& b = code[i + 1];
        if (a.opcode != IR_MOV_IMM && a.opcode != IR_MOV_IMM64) continue;
        if (b.opcode != IR_MOV_REG) continue;
        if (b.src1 != a.dst || b.dst == a.dst) continue;
        // Is the temporary still read before its NEXT definition? Scanning to
        // the end of the function is far too conservative: r0 is the scratch
        // register, so it is re-defined constantly and every fold would be
        // blocked (measured: the pass did nothing). Stopping at the next write
        // to a.dst is the standard liveness cut -- past that point the old
        // value is dead by definition.
        bool used_before_kill = false;
        for (size_t k = i + 2; k < code.size(); ++k) {
            if (code[k].src1 == a.dst || code[k].src2 == a.dst) {
                used_before_kill = true;
                break;
            }
            if (code[k].dst == a.dst) break;   // re-defined: old value is dead
        }
        if (used_before_kill) continue;
        a.dst   = b.dst;      // constant lands straight in the variable
        b.src1  = b.dst;      // becomes a self-move (no-op for both engines)
    }
}

} // namespace

namespace {

// `$include <path>`: an import library (.msh) holds declarations only, and a
// module is a set of declarations, so the included text is appended AFTER the
// main source. That keeps the main file's line numbers -- and therefore its
// diagnostics -- exactly as written; an error inside a library reports a line
// past the end of the main file rather than the library's own line, which is
// the price of one diagnostic source. Cycles are rejected by path.
void collect_include_text(const std::string& source, const std::string& file,
                          int depth, std::vector<std::string>& out,
                          std::vector<std::string>& seen);

std::string resolve_include(const std::string& want, const std::string& file) {
    namespace fs = std::filesystem;
    std::vector<fs::path> roots;
    const fs::path dir = fs::path(file).parent_path();
    if (!dir.empty()) roots.push_back(dir);
    if (!dir.empty()) roots.push_back(dir / "lib");
    // `examples/x.jms` importing `lib/mstring.msh` is the normal layout, and
    // the build must not depend on the process working directory.
    if (!dir.empty()) roots.push_back(dir / "..");
    if (!dir.empty()) roots.push_back(dir / ".." / "lib");
    roots.push_back(fs::path("lib"));
    // A library placed next to the program text (CI copies it into the work
    // directory) is also acceptable.
    roots.push_back(fs::path("."));
    if (const char* env = std::getenv("JMS_LIB"))
        roots.push_back(fs::path(env));
    std::error_code ec;
    for (const auto& r : roots) {
        const fs::path cand = r / want;
        if (fs::exists(cand, ec)) return fs::weakly_canonical(cand, ec).string();
    }
    throw JmsError("$include: cannot find '" + want + "' (searched next to " +
                   (file.empty() ? std::string(".") : file) + " and lib/)");
}

std::vector<std::string> g_imports;      // paths collected by the last compile

std::string blank_include_directives(const std::string& source,
                                     const std::string& file, int depth,
                                     std::vector<std::string>& out,
                                     std::vector<std::string>& seen) {
    std::string text = source;
    // `$import <lib.msrt>`: a compiled module, not source. The path is recorded
    // and the line blanked; the symbols are read from its signature table.
    {
        size_t ip = 0;
        while ((ip = text.find("$import", ip)) != std::string::npos) {
            size_t j = ip + 7;
            while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) ++j;
            char close = 0;
            if (j < text.size() && text[j] == '<') { close = '>'; ++j; }
            else if (j < text.size() && text[j] == '"') { close = '"'; ++j; }
            if (!close) { ip += 7; continue; }
            const size_t start = j;
            while (j < text.size() && text[j] != close && text[j] != '\n') ++j;
            if (j >= text.size() || text[j] != close) { ip += 7; continue; }
            g_imports.push_back(resolve_include(text.substr(start, j - start), file));
            for (size_t k = ip; k <= j; ++k) text[k] = ' ';
            ip = j + 1;
        }
    }
    size_t pos = 0;
    while ((pos = text.find("$include", pos)) != std::string::npos) {
        size_t j = pos + 8;
        while (j < text.size() && (text[j] == ' ' || text[j] == '\t')) ++j;
        char close = 0;
        if (j < text.size() && text[j] == '<') { close = '>'; ++j; }
        else if (j < text.size() && text[j] == '"') { close = '"'; ++j; }
        // A `$include` mention that is not a directive (inside a comment, or
        // without a path) must be skipped, not abort the whole scan.
        if (!close) { pos += 8; continue; }
        const size_t start = j;
        while (j < text.size() && text[j] != close && text[j] != '\n') ++j;
        if (j >= text.size() || text[j] != close) { pos += 8; continue; }
        const std::string want = text.substr(start, j - start);
        const std::string path = resolve_include(want, file);
        if (std::find(seen.begin(), seen.end(), path) == seen.end()) {
            seen.push_back(path);
            std::ifstream in(path, std::ios::binary);
            std::ostringstream buf;
            buf << in.rdbuf();
            collect_include_text(buf.str(), path, depth + 1, out, seen);
        }
        // Keep the line break so the caller's numbering is unchanged.
        for (size_t k = pos; k <= j; ++k) text[k] = ' ';
        pos = j + 1;
    }
    return text;
}

void collect_include_text(const std::string& source, const std::string& file,
                          int depth, std::vector<std::string>& out,
                          std::vector<std::string>& seen) {
    if (depth > 32) throw JmsError("$include nesting too deep at '" + file + "'");
    const std::string blanked =
        blank_include_directives(source, file, depth, out, seen);
    out.push_back("\n// ---- " + file + " ----\n" + blanked);
}

} // namespace

Program compile_jms(const std::string& source, const std::string& file,
                    JEnv* env_out, std::string* class_out, bool library,
                    const CompileOptions* opts) {
    const uint32_t features_allowed = opts ? opts->features : FEAT_ALL;
    // `$include <lib.msh>` is expanded before anything else; the libraries are
    // appended after the program text (declaration order is irrelevant).
    std::vector<std::string> libs;
    std::vector<std::string> seen;
    g_imports.clear();
    const std::string main_text =
        blank_include_directives(source, file, 0, libs, seen);
    std::string merged = main_text;
    for (const auto& t : libs) merged += t;

    // Diagnostics show "<file>:<line>:<col>" plus the offending source line.
    // Directives are blanked (not removed) so line numbers stay aligned.
    diag_set_source(file, merged);
    JDecls decls;
    const std::string body = strip_jms_directives(merged, decls);
    std::vector<Token> toks = lex_jms(body);
    JModule module = parse_jms(toks, features_allowed);
    // Compile-time source-to-source: rewrite the strict naive-Fibonacci
    // recurrence into an O(n) sliding-window loop. Both engines consume the
    // rewritten body; native backend is untouched. Env opt-out for A/B.
    (void)rewrite_linear_recurrence(module);
    // `#extern` / FFI declarations: the bridge is a feature like any other.
    const bool has_ffi_decls =
        !decls.externs.empty() || !decls.syms.empty() ||
        !decls.fields.empty() || !decls.structs.empty() ||
        !decls.callbacks.empty();
    if (has_ffi_decls) {
        if (!(features_allowed & FEAT_FFI))
            throw JmsError(
                "#extern / FFI needs the 'ffi' feature, which is disabled in "
                "this build (--features=...)");
        module.features_used |= FEAT_FFI;
    }
    // Library mode is known before code generation: it decides whether an entry
    // point is required at all.
    module.library_mode = library;
    module.decls = std::move(decls);
    // The environment list gates IO at build time, so it stays a compile-time
    // fact and needs no home in the image.
    // `$import`ed modules contribute symbols only: their IR stays in their own
    // image, and the CALL keeps a virtual index a linker resolves.
    std::vector<std::string> deps_out;
    // Two libraries exporting the same name is a link error; detecting it here
    // turns a mysterious "defined twice" into a compile error naming both.
    std::map<std::string, std::pair<std::string, std::string>> imported_sig;
    {
        uint32_t next_virtual = 0x1000000u;
        for (const auto& path : g_imports) {
            // The module name goes into the dependency list, so a loader knows
            // which .mdll to pull in without re-reading the source.
            namespace fs = std::filesystem;
            const std::string dep = fs::path(path).stem().string();
            if (!dep.empty()) deps_out.push_back(dep);
            for (const auto& g : read_image_signatures(path)) {
                if (!(g.flags & SigDecl::kExported)) continue;
                // A local definition wins: two modules that both $include the
                // same .msh would otherwise collide on its @logic functions.
                bool local = false;
                for (const auto& f : module.funcs)
                    if (f.name == g.name) { local = true; break; }
                if (local) continue;
                // Only functions with a body can be imported: a hole needs an
                // instantiation first, which is the mdll work still open.
                if (g.flags & SigDecl::kHoles) continue;
                // An entry point belongs to its own image; importing it would
                // collide with this module's entry.
                if (g.flags & SigDecl::kEntry) continue;
                ImportDecl im;
                im.name = g.name;
                im.ret = g.ret;
                im.params = g.params;
                im.sig = std::string(type_code_name(g.ret)) + "(";
                for (size_t i = 0; i < g.params.size(); ++i) {
                    if (i) im.sig += ",";
                    im.sig += type_code_name(g.params[i]);
                }
                im.sig += ")";
                im.virtual_index = next_virtual++;
                auto prev = imported_sig.find(im.name);
                if (prev != imported_sig.end()) {
                    // The same module imported twice is harmless; two modules
                    // offering the same name is ambiguous even when the
                    // signatures match, so it is refused here.
                    if (prev->second.first == dep) continue;
                    throw JmsError("symbol '" + im.name + "' is provided by both '" +
                                   prev->second.first + "' and '" + dep + "'" +
                                   " (link would have to pick one)");
                }
                imported_sig[im.name] = {dep, im.sig};
                module.imports.push_back(im);
            }
        }
    }
    if (env_out) *env_out = module.env;
    if (class_out) *class_out = module.class_name;
    // ---- speculative register allocation ---------------------------------
    // Try the WIDE variable window first (more locals stay in GPRs, fewer
    // RELOAD/SPILL pairs). Some bodies genuinely need the whole 8-register
    // expression window for nested index/division expressions; those throw a
    // kBudget error, and we simply recompile the whole module conservatively.
    // This is the standard "optimise, fall back on failure" pattern: the
    // conformance suite keeps its exact semantics, while hot dispatch loops
    // get the wider window automatically. JMS_NO_WIDE_REGS forces the safe
    // path (needed for byte-identical builds and debugging).
    // WIDE register window is OPT-IN only (JMS_WIDE_REGS=1). Automatic
    // speculation was REJECTED: it passed compilation but silently produced a
    // wrong result for lang_iter_for (for-loop counter overlapped the lent
    // window). Guard the optimisation behind an explicit switch.
    // Speculative register allocation: try the wide window first; if a body
    // needs the full 8-slot expression window the compile throws kBudget and
    // we recompile conservatively. Sound because (a) the eligibility check
    // excludes hidden-CALL shapes that could silently corrupt GPR locals, and
    // (b) kBudget failures are retried, not shipped.
    Program prog;
    if (std::getenv("JMS_NO_WIDE_REGS")) {
        prog = Codegen(module, /*wide=*/false).run();
    } else {
        try {
            prog = Codegen(module, /*wide=*/true).run();
        } catch (const JmsError&) {
            prog = Codegen(module, /*wide=*/false).run();
        }
    }
    // v5: every image says what it is, so a linker can report versions and the
    // loader can refuse a module built for a newer JMS.
    {
        namespace fs = std::filesystem;
        prog.module.name = fs::path(file).stem().string();
        if (prog.module.name.empty() || prog.module.name == "<source>")
            prog.module.name = "main";
        prog.module.requires_jms = MSRT_VERSION;
        prog.imports = module.imports;
        prog.module.deps = deps_out;
    }
    return prog;
}

} // namespace jms
