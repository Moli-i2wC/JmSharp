#include "jdk/jms_lang.h"

#include "jdk/diag.h"

#include <utility>
#include <unordered_map>
#include <unordered_set>
#include <cstdio>

namespace jms {
namespace {

class Parser {
public:
    explicit Parser(const std::vector<Token>& toks, uint32_t features = FEAT_ALL)
        : t_(toks), features_(features) {}

    JModule parse_module() {
        JModule m;
        m.features_allowed = features_;
        while (!at(Tok::End)) {
            // `$typename name = type;` -- a compile-time alias, no runtime entity.
            if (at(Tok::Dollar)) {
                const size_t save = p_;
                take();                                       // '$'
                if (at(Tok::Ident) && cur().text == "label") {
                    // `$label serialize ~> [on_serialize];` -- the library owns
                    // this label and supplies the handler that receives classes
                    // marked with it.
                    take();
                    const std::string lname = expect(Tok::Ident, "label name").text;
                    std::string handler;
                    if (eat(Tok::TildeArrow)) {
                        expect(Tok::LBracket, "'[' after ~>");
                        handler = expect(Tok::Ident, "label handler").text;
                        while (!at(Tok::RBracket) && !at(Tok::End)) take();
                        expect(Tok::RBracket, "']' after the handler");
                    }
                    eat(Tok::Semi);
                    m.label_handlers[lname] = handler;
                    continue;
                }
                if (at(Tok::Ident) && cur().text == "typename") {
                    take();
                    const std::string alias_name =
                        expect(Tok::Ident, "alias name").text;
                    expect(Tok::Assign, "'=' in $typename");
                    std::string target;
                    if (at(Tok::KwInt) || at(Tok::KwBool) || at(Tok::KwStr) ||
                        at(Tok::KwF64) || at(Tok::KwF32) || at(Tok::KwFull) ||
                        at(Tok::KwValt) || at(Tok::KwVoid) || at(Tok::Ident))
                        target = take().text;
                    else
                        fail("expected a type in $typename");
                    while (at(Tok::Star)) { take(); target += "*"; }
                    expect(Tok::Semi, "';' after $typename");
                    alias_[alias_name] = target;
                    continue;
                }
                p_ = save;
            }
            if (at(Tok::Dollar) && p_ + 2 < t_.size() &&
                t_[p_ + 1].kind == Tok::Ident && t_[p_ + 1].text == "namespace") {
                take(); take();                       // '$' 'namespace'
                current_ns_ = expect(Tok::Ident, "namespace name").text;
                eat(Tok::Semi);
                continue;
            }
            if (const_ahead()) { parse_const(); continue; }
            if (class_ahead()) { parse_class(m); continue; }
            m.funcs.push_back(parse_func());
        }
        if (m.funcs.empty()) throw JmsError("no functions defined");
        m.hooks = hooks_;
        m.features_used = used_;
        return m;
    }

    // `@entry class TestMain { @main int main() { ... } } ~> [null];`
    // There is no object model yet, so a class is a *declaration container*:
    // its methods are ordinary functions and the environment list on the class
    // is the program's environment specification.
    void parse_class(JModule& m) {
        while (at(Tok::At) || at(Tok::Dollar)) {
            if (eat(Tok::Dollar)) continue;
            take();                                     // '@'
            const Token& ann = expect(Tok::Ident, "annotation name");
            // `@root::change`: remember what followed the `::`.
            pending_qual_.clear();
            if (at(Tok::Colon) && p_ + 1 < t_.size() &&
                t_[p_ + 1].kind == Tok::Colon) {
                take();
                take();
                if (at(Tok::Ident)) pending_qual_ = take().text;
            }
            // A label the compiler does not know is reported and then ignored,
            // unless a library declared it with `$label`.
            if (!known_label(ann.text) && !m.label_handlers.count(ann.text))
                std::fprintf(stderr,
                             "warning: unknown logic label '@%s' at line %zu "
                             "(ignored)\n",
                             ann.text.c_str(), ann.line);
            if (m.label_handlers.count(ann.text)) pending_custom_ = ann.text;
            if (ann.text == "templete" || ann.text == "template") {
                if (ann.text == "templete")
                    std::fprintf(stderr,
                                 "warning: '@templete' is a misspelling; write "
                                 "'@template' (line %zu)\n", ann.line);
                use_feature(FEAT_GEN, "@template", DiagPos{ann.line, ann.col});
                pending_template_ = true;
            }
            if (ann.text == "edit") pending_edit_ = true;
            if (ann.text == "add")  pending_add_  = true;
            if (ann.text == "instantiate" && at(Tok::LParen)) {
                // `@instantiate(int, str, ...)`: one binding per comma-separated
                // list; types are the same names the language already uses.
                take();                                  // '('
                while (!at(Tok::RParen) && !at(Tok::End)) {
                    if (at(Tok::Comma)) { take(); continue; }
                    if (at(Tok::Ident) || at(Tok::KwInt) || at(Tok::KwBool) ||
                        at(Tok::KwStr) || at(Tok::KwF64) || at(Tok::KwF32) ||
                        at(Tok::KwFull) || at(Tok::KwValt)) {
                        pending_inst_.push_back(take().text);
                        continue;
                    }
                    fail("expected a type name in @instantiate");
                }
                expect(Tok::RParen, "')' after @instantiate");
                continue;
            }
            if (at(Tok::LParen)) {
                int depth = 0;
                do {
                    if (at(Tok::LParen)) ++depth;
                    if (at(Tok::RParen)) --depth;
                    take();
                } while (depth > 0 && !at(Tok::End));
            }
        }
        const Token& kw = expect(Tok::Ident, "class");
        if (kw.text != "class") fail("expected 'class'");
        const Token& name = expect(Tok::Ident, "class name");
        m.class_name = name.text;
        // Base clause: `class X : $Core::SystemMainWindow`. `::` is two
        // Colons; the leading `$` marks a first-class (platform) class.
        std::string base;
        if (eat(Tok::Colon)) {
            const bool dollar = eat(Tok::Dollar);
            if (at(Tok::Ident)) {
                base = take().text;
                while (eat(Tok::Colon)) {
                    eat(Tok::Colon);
                    if (at(Tok::Ident)) base += "::" + take().text;
                }
            }
            if (dollar) base = "$" + base;
        }
        expect(Tok::LBrace, "'{' after the class name");
        const bool class_entry = pending_entry_;
        pending_entry_ = false;
        if (pending_template_) {
            // `@templete class N { ... } ~> [typename T];`: the methods are
            // collected into a JTemplate; nothing is compiled until a call
            // site fixes T (monomorphisation).
            pending_template_ = false;
            JTemplate jt;
            jt.name = name.text;
            jt.params = scan_type_params();
            jt.pre_types = std::move(pending_inst_);
            pending_inst_.clear();
            in_template_ = true;
            tparams_ = jt.params;
            while (!at(Tok::RBrace) && !at(Tok::End)) {
                // `int n;` / `mpit data;`: template fields (concrete types).
                if (at_type_start() && peek().kind == Tok::Ident &&
                    peek(2).kind == Tok::Semi) {
                    JClassField fl;
                    fl.type = parse_type(false);
                    fl.type_name = (fl.type == JType::Obj) ? last_type_name_
                                                           : std::string();
                    fl.line = here().line;
                    fl.name = expect(Tok::Ident, "field name").text;
                    expect(Tok::Semi, "';' after a field declaration");
                    jt.fields.push_back(std::move(fl));
                    continue;
                }
                JFunc f = parse_func();
                f.owner = jt.name;
                jt.funcs.push_back(std::move(f));
            }
            in_template_ = false;
            tparams_.clear();
            expect(Tok::RBrace, "'}' after the template body");
            if (at(Tok::TildeArrow)) {
                take();
                while (!at(Tok::Semi) && !at(Tok::End)) take();
                eat(Tok::Semi);
            }
            m.templates.push_back(std::move(jt));
            return;
        }
        // A class that declares fields is a RECORD: its methods take `this`
        // implicitly and are called as `p.m(...)`. A class without fields is a
        // declaration container (the `@entry class X { @main ... }` form), and
        // its methods stay plain functions.
        std::vector<JClassField> fields;
        std::vector<JFunc> methods;
        const bool is_root_change = (pending_qual_ == "change");
        pending_qual_.clear();
        while (!at(Tok::RBrace) && !at(Tok::End)) {
            // `slot:` marks the slot declarations of a @root::change body.
            if (at(Tok::Ident) && cur().text == "slot" && p_ + 1 < t_.size() &&
                t_[p_ + 1].kind == Tok::Colon) {
                take(); take();                       // slot :
                continue;
            }
            if (at_type_start() && peek().kind == Tok::Ident &&
                peek(2).kind == Tok::Semi) {          // `int x;`
                JClassField fl;
                fl.type = parse_type(false);
                fl.type_name = (fl.type == JType::Obj) ? last_type_name_
                                                        : std::string();
                fl.line = here().line;
                fl.name = expect(Tok::Ident, "field name").text;
                expect(Tok::Semi, "';' after a field declaration");
                fields.push_back(std::move(fl));
                continue;
            }
            JFunc f = parse_func();
            // `@entry` on the class makes its `main` the entry even without
            // an explicit `@main` on the method.
            if (class_entry && !f.is_entry && f.name == "main") f.is_entry = true;
            if (fields.empty() && !is_root_change) m.funcs.push_back(std::move(f));
            else methods.push_back(std::move(f));
        }
        expect(Tok::RBrace, "'}' after the class body");
        if (is_root_change) {
            JRootChange rc;
            rc.name = name.text;
            rc.line = name.line;
            for (auto& f : methods) {
                if (f.is_entry || f.name == "main") {
                    rc.main_name = f.name;
                    rc.ret = f.ret;
                    f.is_entry = true;
                    // A root is also a class: its slots are fields, and the
                    // dispatcher becomes a method of it.
                    JClass jc;
                    jc.name = rc.name;
                    jc.fields = fields;
                    JClassField errf;
                    errf.type = JType::Int;
                    errf.name = "__cerr";       // last slot, holds error()
                    errf.line = name.line;
                    jc.fields.push_back(errf);
                    // `this` is added by codegen for every class method, so the
                    // parser must not inject it here as well.
                    jc.methods.push_back(std::move(f));
                    for (const auto& sl : fields) rc.slot_names.push_back(sl.name);
                    m.classes.push_back(std::move(jc));
                    break;
                }
            }
            if (rc.main_name.empty())
                diag_throw(DiagPos{name.line, name.col}, ec::kDecl,
                           "@root::change '" + name.text +
                           "' must declare a @main function (its dispatcher)");
            m.change_roots.push_back(std::move(rc));
            eat(Tok::Semi);          // `};`
            return;
        }
        if (base == "$Core::SystemMainWindow")
            // A window entry is bound to the platform by the JDK (the class is
            // mapped to extended IR that JER drives). There is no JDK binding
            // here, so say so instead of compiling a class that cannot open a
            // window; console programs are plain `@entry` classes.
            diag_throw(DiagPos{name.line, name.col}, ec::kEntry,
                       "class '" + name.text + "' derives from "
                       "$Core::SystemMainWindow: platform window entries need "
                       "the JDK binding, which is not implemented; console "
                       "programs use an @entry class");
        if (!base.empty() && base != "$Core::SystemMainWindow")
            diag_throw(DiagPos{name.line, name.col}, ec::kDecl,
                       "unknown base class '" + base + "'");
        if (!fields.empty()) {
            JClass jc;
            jc.name = name.text;
            jc.fields = std::move(fields);
            jc.methods = std::move(methods);
            m.classes.push_back(std::move(jc));
        }
        eat(Tok::Semi);              // `};` is the usual spelling
        if (!pending_custom_.empty()) {
            JMetaEntry me;
            me.label = pending_custom_;
            me.class_name = name.text;
            me.line = name.line;
            // `fields` was moved into the JClass above, so read it back from the
            // class that was just registered.
            const JClass& jc = m.classes.back();
            for (size_t i = 0; i < jc.fields.size(); ++i) {
                if (i) me.fields_desc += ",";
                me.fields_desc += jc.fields[i].name + ":" +
                                  jtype_name(jc.fields[i].type);
            }
            m.meta_entries.push_back(std::move(me));
            pending_custom_.clear();
        }
        if (at(Tok::TildeArrow)) parse_env(m.env);
    }

    // `~> [null]` = documented defaults [true, "UTF-8", null]; the explicit
    // form is [allow_io, encoding, converter].
    void parse_env(JEnv& env) {
        expect(Tok::TildeArrow, "'~>' environment list");
        expect(Tok::LBracket, "'[' after ~>");
        if (at(Tok::Ident) && cur().text == "null") {
            take();
            env = JEnv{};                    // all defaults
            env.explicit_spec = true;
        } else {
            if (at(Tok::KwTrue))       { take(); env.allow_io = true; }
            else if (at(Tok::KwFalse)) { take(); env.allow_io = false; }
            if (eat(Tok::Comma) && at(Tok::StrLit)) env.encoding = take().text;
            if (eat(Tok::Comma) && at(Tok::Ident)) {
                if (cur().text != "null") env.converter = take().text;
                else take();
            }
            env.explicit_spec = true;
        }
        expect(Tok::RBracket, "']' after the environment list");
        eat(Tok::Semi);
    }

    // The `~> [typename T, ...]` list comes AFTER the body, so the names are
    // collected by scanning ahead before the body is parsed.
    std::vector<std::string> scan_type_params() const {
        size_t i = p_;
        int depth = 1;
        while (i < t_.size() && depth > 0) {
            if (t_[i].kind == Tok::LBrace) ++depth;
            else if (t_[i].kind == Tok::RBrace) --depth;
            ++i;
        }
        std::vector<std::string> out;
        while (i < t_.size() && t_[i].kind != Tok::TildeArrow &&
               t_[i].kind != Tok::End) ++i;
        if (i >= t_.size() || t_[i].kind != Tok::TildeArrow) return out;
        ++i;
        if (i < t_.size() && t_[i].kind == Tok::LBracket) ++i;
        while (i < t_.size() && t_[i].kind != Tok::RBracket &&
               t_[i].kind != Tok::End) {
            if (t_[i].kind == Tok::Ident && t_[i].text == "typename") {
                ++i;
                if (i < t_.size() && t_[i].kind == Tok::Ident)
                    out.push_back(t_[i].text);
            }
            ++i;
        }
        return out;
    }

    // Look ahead past annotations to see whether a class declaration follows.
    bool class_ahead() const {
        size_t i = p_;
        while (i < t_.size() &&
               (t_[i].kind == Tok::At || t_[i].kind == Tok::Dollar)) {
            if (t_[i].kind == Tok::Dollar) { ++i; continue; }
            ++i;                                        // '@'
            if (i < t_.size() && t_[i].kind == Tok::Ident) ++i;
            // `@root::change`: a qualified logic label, not a class.
            if (i + 1 < t_.size() && t_[i].kind == Tok::Colon &&
                t_[i + 1].kind == Tok::Colon) {
                i += 2;
                if (i < t_.size() && t_[i].kind == Tok::Ident) ++i;
            }
            if (i < t_.size() && t_[i].kind == Tok::LParen) {
                int depth = 0;
                do {
                    if (t_[i].kind == Tok::LParen) ++depth;
                    if (t_[i].kind == Tok::RParen) --depth;
                    ++i;
                } while (depth > 0 && i < t_.size());
            }
        }
        return i < t_.size() && t_[i].kind == Tok::Ident && t_[i].text == "class";
    }

private:
    const std::vector<Token>& t_;
    size_t p_ = 0;
    uint32_t features_ = FEAT_ALL;   // subspaces this build allows
    uint32_t used_ = 0;              // subspaces this module actually uses

    const Token& cur() const { return t_[p_]; }
    const Token& peek(size_t n = 1) const { return t_[p_ + n]; }
    bool at(Tok k) const { return cur().kind == k; }
    // Annotations that apply to the next function declaration.
    bool pending_entry_ = false;
    int  entry_priority_ = 0;
    bool pending_logic_ = false;
    bool pending_template_ = false;
    // `const NAME = <int>;` at module or block level.
    bool const_ahead() const {
        return at(Tok::Ident) && cur().text == "const" && p_ + 2 < t_.size() &&
               t_[p_ + 1].kind == Tok::Ident && t_[p_ + 2].kind == Tok::Assign;
    }
    void parse_const() {
        take();                                   // 'const'
        const Token name_tok = expect(Tok::Ident, "const name");
        const std::string name = name_tok.text;
        expect(Tok::Assign, "'=' in a const declaration");
        const bool neg = eat(Tok::Minus);
        if (!at(Tok::IntLit)) fail("const needs an integer literal");
        int64_t v = take().ival;
        if (neg) v = -v;
        expect(Tok::Semi, "';' after a const declaration");
        if (!consts_.emplace(name, v).second)
            fail_at({name_tok.line, name_tok.col},
                    "const '" + name + "' is already defined");
    }

    static JType builtin_by_name(const std::string& n) {
        if (n == "int")   return JType::Int;
        if (n == "bool")  return JType::Bool;
        if (n == "void")  return JType::Void;
        if (n == "f64" || n == "double") return JType::Float;
        if (n == "f32" || n == "float")  return JType::Float32;
        if (n == "full")  return JType::Full;
        if (n == "mpit")  return JType::Valt;
        if (n == "str")   return JType::Str;
        if (n == "type")  return JType::Type;   // cit's outward handle
        return JType::Error;
    }

    static bool known_label(const std::string& n) {
        static const char* k[] = {"entry", "main", "templete", "template",
                                  "instantiate", "edit", "add", "logic",
                                  "root", "change", "Lchange"};
        for (const char* s : k) if (n == s) return true;
        return false;
    }
    std::unordered_map<std::string, std::string> alias_;   // $typename
    // `const name = <int literal>;` -- folded at parse time, so a const costs
    // nothing at runtime and works in array lengths and case labels.
    std::unordered_map<std::string, int64_t> consts_;
    // `$namespace game;` prefixes every top-level function defined after it.
    // Bare calls resolve against names already defined in that namespace, so
    // the rule stays simple: define before you call, qualify from elsewhere.
    std::string current_ns_;
    std::unordered_set<std::string> ns_funcs_;
    // `using namespace logic;` seen: bare calls may name a function operator.
    bool logic_ns_ = false;
    std::string pending_custom_;      // a `$label`-declared label on this class
    std::string pending_qual_;       // "change" when written `@root::change`
    bool pending_edit_ = false;      // @edit: shadow an existing member
    bool pending_add_  = false;      // @add:  attach a new member
    std::vector<JHook> hooks_;
    // `@instantiate(int, str)` collected for the template class being parsed.
    std::vector<std::string> pending_inst_;
    // While a `@templete` body is being parsed these name its type parameters.
    bool in_template_ = false;
    std::vector<std::string> tparams_;
    std::string last_type_name_;
    const Token& take() { return t_[p_++]; }
    bool eat(Tok k) { if (!at(k)) return false; ++p_; return true; }

    [[noreturn]] void fail_at(DiagPos p, const std::string& msg) const {
        diag_throw(p, ec::kSyntax, msg);
    }
    // Record that a construct needs a subsystem, and refuse it if this build
    // switched that subsystem off. A disabled feature is a hard error: silently
    // compiling a call that has no runtime is exactly the failure mode gating
    // exists to prevent.
    void use_feature(uint32_t bit, const std::string& what, DiagPos p) {
        if (features_ & bit) { used_ |= bit; return; }
        std::string msg = what + " needs the '" + feature_name(bit) +
                          "' feature, which is disabled in this build";
        diag_throw(p, ec::kFeature, msg);
    }

    [[noreturn]] void fail(const std::string& msg) const {
        const Token& x = cur();
        diag_throw(DiagPos{x.line, x.col}, ec::kSyntax,
                   msg + " (near '" + x.text + "')");
    }
    const Token& expect(Tok k, const std::string& what) {
        if (!at(k)) fail("expected " + what);
        return take();
    }

    JType parse_type(bool allow_void) {
        JType ty = JType::Error;
        // `const T&` is accepted and treated as `T`: there is no reference
        // machinery yet, so a reference parameter is a copy. Recording the
        // qualifier would be pointless until assignment semantics differ.
        if (at(Tok::Ident) && cur().text == "const") take();
        // `T x` inside a template body: the parameter stands for a type.
        if (in_template_ && at(Tok::Ident)) {
            for (const auto& tp : tparams_) {
                if (cur().text == tp) {
                    take();
                    last_type_name_ = tp;
                    (void)eat(Tok::Amp);
                    return JType::Param;
                }
            }
        }
        // A class name used as a type: `Point p`. `$typename` aliases are
        // resolved first, following chains up to a sane depth.
        if (at(Tok::Ident) && !in_template_) {
            std::string name = cur().text;
            int hops = 0;
            while (alias_.count(name)) {
                if (++hops > 32) fail("$typename alias cycle");
                name = alias_[name];
            }
            if (name.find('*') != std::string::npos)
                fail("pointer aliases are not supported yet");
            const JType builtin = builtin_by_name(name);
            if (builtin != JType::Error) {
                take();
                last_type_name_.clear();
                (void)eat(Tok::Amp);
                if (builtin == JType::Void && !allow_void)
                    fail("void is only a return type");
                return builtin;
            }
            last_type_name_ = name;
            take();
            (void)eat(Tok::Amp);
            return JType::Obj;
        }
        if (eat(Tok::KwInt))       ty = JType::Int;
        else if (eat(Tok::KwBool)) ty = JType::Bool;
        else if (eat(Tok::KwVoid)) ty = JType::Void;
        else if (eat(Tok::KwF64))  ty = JType::Float;
        else if (eat(Tok::KwF32))  ty = JType::Float32;
        else if (eat(Tok::KwFull)) ty = JType::Full;
        else if (eat(Tok::KwValt)) ty = JType::Valt;

        else if (eat(Tok::KwStr))  ty = JType::Str;
        else fail("expected a type (int / bool / float / double / full / mpit / str / void)");
        (void)eat(Tok::Amp);        // `T&` reference marker (treated as a copy)
        if (ty == JType::Void && !allow_void) fail("void is only a return type");
        return ty;
    }

    // A node remembers where it STARTED, so diagnostics point at the
    // construct, not at whichever token happened to fail last.
    static DiagPos here_of(const Token& t) { return DiagPos{t.line, t.col}; }
    DiagPos here() const { return here_of(cur()); }

    static ExprPtr mk(ExprKind k, DiagPos p) {
        auto e = std::make_unique<Expr>();
        e->kind = k; e->line = p.line; e->col = p.col;
        return e;
    }
    static StmtPtr ms(StmtKind k, DiagPos p) {
        auto s = std::make_unique<Stmt>();
        s->kind = k; s->line = p.line; s->col = p.col;
        return s;
    }
    // A Var node used as a TYPE NAME carrier (type lists, descriptor arrays).
    static ExprPtr mk_var_name(const Token& t) {
        auto e = mk(ExprKind::Var, DiagPos{t.line, t.col});
        e->name = t.text;
        return e;
    }

    static ExprPtr binary(const char* op, ExprPtr a, ExprPtr b, DiagPos p) {
        auto e = mk(ExprKind::Binary, p);
        e->op = op; e->a = std::move(a); e->b = std::move(b);
        return e;
    }

    // v0.1.0 符号篇 6: `~> [ ... ]` is a CONTRACT list, not a function body.
    // Items are a declared return type, tag(seq), or {bindings}.
    JContract parse_contract() {
        JContract c;
        expect(Tok::TildeArrow, "'~>' contract");
        expect(Tok::LBracket, "'[' after ~>");
        while (!at(Tok::RBracket)) {
            if (at(Tok::LBrace)) {
                take();
                while (!at(Tok::RBrace) && !at(Tok::End)) {
                    const std::string bname = expect(Tok::Ident, "binding name").text;
                    if (eat(Tok::Colon)) {
                        // change v2: `{param: slot}` — this parameter reads that
                        // slot of the root object.
                        c.v2_binds.emplace_back(
                            bname, expect(Tok::Ident, "slot name").text);
                    } else {
                        c.bindings.push_back(bname);
                    }
                    if (eat(Tok::Assign)) {
                        // Skip the binding expression (e.g. input[0]).
                        while (!at(Tok::Comma) && !at(Tok::RBrace) &&
                               !at(Tok::End)) take();
                    }
                    if (!eat(Tok::Comma)) break;
                }
                expect(Tok::RBrace, "'}' in contract bindings");
                // `[Root, {param: slot}, "tag"]`: the first item was Root, not a
                // return type -- move it once a `:` binding proves the form.
                if (!c.v2_binds.empty() && c.v2_root.empty() &&
                    !c.ret_type.empty()) {
                    c.v2_root = c.ret_type;
                    c.ret_type.clear();
                }
            } else if (at(Tok::StrLit)) {
                c.v2_tag = take().text;               // change v2 tag
            } else if (at(Tok::IntLit)) {
                if (c.seq < 0) c.seq = take().ival;   // bare seq in a contract
                else take();
            } else if (at(Tok::KwVoid) || at(Tok::KwInt) || at(Tok::KwBool)) {
                c.ret_type = take().text;
            } else {
                const Token& id = expect(Tok::Ident, "contract item");
                if (id.text == "tag" && eat(Tok::LParen)) {
                    c.seq = expect(Tok::IntLit, "seq in tag(...)").ival;
                    expect(Tok::RParen, "')' in tag(...)");
                } else if (c.v2_root.empty() && !c.v2_binds.empty()) {
                    c.v2_root = id.text;    // `~> [Root, {..}, "tag"]` has no ret type
                } else {
                    c.ret_type = id.text;   // e.g. `t` (dynamic tag parameter)
                }
            }
            if (!eat(Tok::Comma)) break;
        }
        expect(Tok::RBracket, "']' after contract");
        return c;
    }

    // `~> [">", {a, b}, <str>];` -- the @logic binding form (see Logic示例).
    std::pair<std::string, JType> parse_logic_contract() {
        expect(Tok::TildeArrow, "'~>' logic binding");
        expect(Tok::LBracket, "'[' after ~>");
        const Token& op = expect(Tok::StrLit, "operator name");
        std::string name = op.text;
        JType ty = JType::Error;
        if (eat(Tok::Comma)) {
            if (at(Tok::LBrace)) {
                take();
                while (!at(Tok::RBrace) && !at(Tok::End)) take();
                expect(Tok::RBrace, "'}' in logic bindings");
            }
            if (eat(Tok::Comma)) {
                if (eat(Tok::Lt)) {              // <str>
                    ty = parse_type(false);
                    expect(Tok::Gt, "'>' after the logic type");
                } else if (at(Tok::KwInt) || at(Tok::KwBool) ||
                           at(Tok::KwValt) || at(Tok::KwStr) ||
                           at(Tok::KwF64) || at(Tok::KwF32) || at(Tok::KwFull)) {
                    ty = parse_type(false);
                }
            }
        }
        expect(Tok::RBracket, "']' after the logic binding");
        eat(Tok::Semi);
        return {name, ty};
    }

    // `~> [$Core::SystemMainWindow::init_program, #ifdef(___windows___)]`
    // The target's LAST `::` segment is the member; everything before it names
    // the object. A bare object (no member) is the `@add` form.
    JHook parse_hook(bool is_edit, size_t line) {
        JHook h;
        h.is_edit = is_edit;
        h.line = line;
        expect(Tok::TildeArrow, "'~>' hook");
        expect(Tok::LBracket, "'[' after '~>'");
        const bool dollar = eat(Tok::Dollar);
        std::vector<std::string> parts;
        parts.push_back(expect(Tok::Ident, "object name").text);
        while (eat(Tok::Colon)) {
            eat(Tok::Colon);
            if (at(Tok::Ident)) parts.push_back(take().text);
        }
        // `$Namespace::Object[::member]`: the object is ALWAYS the first two
        // segments, so `$Core::SystemMainWindow` is an object and
        // `$Core::SystemMainWindow::init_program` is one of its members.
        std::string obj;
        size_t used = 0;
        if (dollar && parts.size() >= 2) {
            obj = "$" + parts[0] + "::" + parts[1];
            used = 2;
        } else {
            obj = (dollar ? "$" : "") + parts[0];
            used = 1;
        }
        for (size_t i = used; i < parts.size(); ++i) {
            if (!h.member.empty()) h.member += "::";
            h.member += parts[i];
        }
        h.object = obj;
        if (eat(Tok::Comma) && at(Tok::Hash)) h.conds = parse_conds();
        expect(Tok::RBracket, "']' after the hook target");
        eat(Tok::Semi);
        return h;
    }

    // `#ifdef(sym)` and `#if(sym >= n)`, joined by `&&`. `#` marks a RUNTIME
    // (JER) decision here, matching the example file's note.
    std::vector<JCond> parse_conds() {
        std::vector<JCond> out;
        do {
            expect(Tok::Hash, "'#' before a condition");
            // `if` lexes as a keyword, `ifdef` as an identifier.
            if (!at(Tok::Ident) && !at(Tok::KwIf))
                fail("expected 'ifdef' or 'if' after '#'");
            const Token kw = take();
            const bool is_if = (kw.kind == Tok::KwIf) || kw.text == "if";
            expect(Tok::LParen, "'(' after the condition");
            JCond c;
            if (!is_if) {
                c.kind = JCond::Kind::Defined;
                c.sym = expect(Tok::Ident, "symbol").text;
            } else if (is_if) {
                c.kind = JCond::Kind::Compare;
                c.sym = expect(Tok::Ident, "symbol").text;
                if (at(Tok::Ge)) c.op = ">=";
                else if (at(Tok::Gt)) c.op = ">";
                else if (at(Tok::Le)) c.op = "<=";
                else if (at(Tok::Lt)) c.op = "<";
                else if (at(Tok::Eq)) c.op = "==";
                else if (at(Tok::Ne)) c.op = "!=";
                else fail("expected a comparison after the symbol");
                take();
                c.value = expect(Tok::IntLit, "value").ival;
            }
            expect(Tok::RParen, "')' after the condition");
            out.push_back(c);
        } while (eat(Tok::AndAnd));
        if (at(Tok::OrOr)) fail("'||' between hook conditions is not supported");
        return out;
    }

    JFunc parse_func() {
        DiagPos line = here();
        JChangeKind change = JChangeKind::None;
        while (at(Tok::At) || at(Tok::Dollar)) {
            if (eat(Tok::Dollar)) continue;      // runtime marker: no IR effect
            take();                              // '@'
            const Token& ann = expect(Tok::Ident, "annotation name");
            if (ann.text == "root") change = JChangeKind::Root;
            else if (ann.text == "change") change = JChangeKind::Change;
            else if (ann.text == "Lchange") change = JChangeKind::LChange;
            if (at(Tok::LParen)) {
                // `@main(priority = 10)` orders entry points; every other
                // annotation argument list is skipped but must still parse.
                int depth = 0;
                const bool is_main = (ann.text == "main");
                bool want_priority = false;
                do {
                    if (at(Tok::LParen)) ++depth;
                    if (at(Tok::RParen)) --depth;
                    if (is_main && at(Tok::Ident) && cur().text == "priority")
                        want_priority = true;
                    else if (is_main && want_priority && at(Tok::IntLit)) {
                        entry_priority_ = static_cast<int>(cur().ival);
                        want_priority = false;
                    }
                    take();
                } while (depth > 0 && !at(Tok::End));
                if (is_main) pending_entry_ = true;
            }
            // `@root::change`: remember what followed the `::`.
            pending_qual_.clear();
            if (at(Tok::Colon) && p_ + 1 < t_.size() &&
                t_[p_ + 1].kind == Tok::Colon) {
                take();
                take();
                if (at(Tok::Ident)) pending_qual_ = take().text;
            }
            // A label the compiler does not know is reported and then ignored,
            // instead of silently changing nothing.
            if (!known_label(ann.text))
                std::fprintf(stderr,
                             "warning: unknown logic label '@%s' at line %zu "
                             "(ignored)\n",
                             ann.text.c_str(), ann.line);
            if (ann.text == "entry") pending_entry_ = true;
            if (ann.text == "templete" || ann.text == "template") {
                if (ann.text == "templete")
                    std::fprintf(stderr,
                                 "warning: '@templete' is a misspelling; write "
                                 "'@template' (line %zu)\n", ann.line);
                use_feature(FEAT_GEN, "@template", DiagPos{ann.line, ann.col});
                pending_template_ = true;
            }
            if (ann.text == "edit") pending_edit_ = true;
            if (ann.text == "add")  pending_add_  = true;
            if (ann.text == "instantiate" && at(Tok::LParen)) {
                // `@instantiate(int, str, ...)`: one binding per comma-separated
                // list; types are the same names the language already uses.
                take();                                  // '('
                while (!at(Tok::RParen) && !at(Tok::End)) {
                    if (at(Tok::Comma)) { take(); continue; }
                    if (at(Tok::Ident) || at(Tok::KwInt) || at(Tok::KwBool) ||
                        at(Tok::KwStr) || at(Tok::KwF64) || at(Tok::KwF32) ||
                        at(Tok::KwFull) || at(Tok::KwValt)) {
                        pending_inst_.push_back(take().text);
                        continue;
                    }
                    fail("expected a type name in @instantiate");
                }
                expect(Tok::RParen, "')' after @instantiate");
                continue;
            }
            // The doc writes a bare `@main` on the entry method; the
            // `@main(priority = N)` form only adds an ordering.
            if (ann.text == "main")  pending_entry_ = true;
            if (ann.text == "logic") pending_logic_ = true;
        }
        const bool ret_is_param = (in_template_ && at(Tok::Ident));
        JType ret = parse_type(true);
        const std::string ret_name = ret_is_param ? last_type_name_ : std::string();
        const Token& name = expect(Tok::Ident, "function name");
        JFunc f;
        f.ret = ret;
        if (ret == JType::Obj || ret == JType::Param)
            f.ret_type_name = last_type_name_;
        // `main` stays global: it is the entry point and must be findable.
        if (!current_ns_.empty() && name.text != "main") {
            f.name = current_ns_ + "::" + name.text;
            ns_funcs_.insert(name.text);
        } else {
            f.name = name.text;
        }
        f.line = line.line;
        f.ret_name = ret_name;
        f.is_entry = pending_entry_;
        f.priority = entry_priority_;
        pending_entry_ = false;
        entry_priority_ = 0;
        f.is_logic = pending_logic_;
        pending_logic_ = false;
        expect(Tok::LParen, "'('");
        if (!at(Tok::RParen)) {
            for (;;) {
                DiagPos pl = here();
                JType pt = parse_type(false);
                // `type[] ts`: the brackets come BEFORE the name, because the
                // list has no length of its own (unlike `int a[3]`).
                bool is_typelist = false;
                if (pt == JType::Type && at(Tok::LBracket)) {
                    take();
                    expect(Tok::RBracket, "']' in a 'type[]' parameter");
                    is_typelist = true;
                    use_feature(FEAT_CIT, "type[] parameters",
                                DiagPos{pl.line, pl.col});
                }
                const Token& pn = expect(Tok::Ident, "parameter name");
                JParam jp;
                jp.type = pt;
                jp.name = pn.text;
                jp.line = pl.line;
                jp.is_typelist = is_typelist;
                // Object parameters carry their class name too: without it a
                // method body cannot resolve `x.field`.
                if (pt == JType::Param || pt == JType::Obj)
                    jp.type_name = last_type_name_;
                f.params.push_back(jp);
                if (!eat(Tok::Comma)) break;
            }
        }
        expect(Tok::RParen, "')'");
        JContract pre;
        if (at(Tok::TildeArrow)) pre = parse_contract();   // @Lchange form
        f.body = parse_block();
        if (at(Tok::TildeArrow) && (pending_edit_ || pending_add_)) {
            // `~> [target, conditions]`: a pre-start patch, not a contract.
            f.has_hook = true;
            f.hook = parse_hook(pending_edit_, line.line);
            hooks_.push_back(f.hook);
            pending_edit_ = false;
            pending_add_ = false;
        } else if (at(Tok::TildeArrow) && f.is_logic) {      // @logic binding
            auto lc = parse_logic_contract();
            if (lc.second == JType::Obj) f.logic_type_name = last_type_name_;
            f.logic_op = lc.first;
            f.logic_type = lc.second;
        } else if (at(Tok::TildeArrow)) {                  // @root/@change form
            JContract post = parse_contract();
            if (pre.seq < 0) pre.seq = post.seq;
            if (pre.ret_type.empty()) pre.ret_type = post.ret_type;
            if (pre.bindings.empty()) pre.bindings = post.bindings;
            if (pre.v2_root.empty()) pre.v2_root = post.v2_root;
            if (pre.v2_tag.empty()) pre.v2_tag = post.v2_tag;
            if (pre.v2_binds.empty()) pre.v2_binds = post.v2_binds;
        }
        f.change = change;
        f.contract = std::move(pre);
        eat(Tok::Semi);          // `... ~> [..];`  (Logic示例 uses this spelling)
        return f;
    }

    std::vector<StmtPtr> parse_block() {
        // `$namespace` is block-scoped: a block that sets it leaves the outer
        // scope's namespace untouched when it returns.
        const std::string  ns_save    = current_ns_;
        const auto         funcs_save = ns_funcs_;
        expect(Tok::LBrace, "'{'");
        std::vector<StmtPtr> body;
        while (!at(Tok::RBrace)) {
            if (at(Tok::End)) fail("unterminated block: missing '}'");
            body.push_back(parse_stmt());
        }
        take();  // '}'
        current_ns_  = ns_save;
        ns_funcs_    = funcs_save;
        return body;
    }

    // A for-clause slot may be an assignment (i = i + 1) or a bare expression.
    StmtPtr parse_simple_stmt() {
        const DiagPos line = here();
        if (at(Tok::Ident) && t_[p_ + 1].kind == Tok::Assign) {
            auto s = ms(StmtKind::Assign, line);
            s->name = take().text;
            take();  // '='
            s->expr = parse_expr();
            return s;
        }
        auto s = ms(StmtKind::ExprStmt, line);
        s->expr = parse_expr();
        return s;
    }

    bool at_type_start() const {
        if (at(Tok::KwInt) || at(Tok::KwBool) || at(Tok::KwF64) ||
            at(Tok::KwF32) || at(Tok::KwFull) || at(Tok::KwValt) ||
            at(Tok::KwStr))
            return true;
        if (in_template_ && at(Tok::Ident)) {
            for (const auto& tp : tparams_)
                if (cur().text == tp) return true;
        }
        // `type t = Point;` / `type[] ts = {...}`: the descriptor keyword is
        // not a builtin token, so it is recognised by spelling.
        if (at(Tok::Ident) && cur().text == "type")
            return t_[p_ + 1].kind == Tok::Ident ||
                   t_[p_ + 1].kind == Tok::LBracket;
        // `Point p` -- a class name used as a type.
        if (at(Tok::Ident) && t_[p_ + 1].kind == Tok::Ident) return true;
        return false;
    }

    StmtPtr parse_stmt() {
        DiagPos line = here();
        // `mpit` is NOT a keyword: it is the runtime kernel's name (JER's
        // memory manager). Using it where a TYPE belongs is the one mistake
        // worth a dedicated message, since a bare identifier there would
        // otherwise fail with "expected ';'".
        if (at(Tok::Ident) && cur().text == "mpit" &&
            (peek().kind == Tok::Ident || peek().kind == Tok::LBracket))
            fail("'mpit' is the runtime kernel's memory manager (JER), not a "
                 "type; write 'valt' for a value handle and call "
                 "$Core::mpit::alloc/free/alen");
        // `cout << a << b;` / `cout(a, b)`: the stream form of output. Each
        // term becomes its own Cout statement, wrapped in a block so the
        // caller sees one statement.
        // switch (subject) { case <expr>: { ... }, else: { ... } }
        // Each case is stored as a Block whose `expr` holds the case value and
        // whose body holds the statements, so no new AST fields are needed.
        if (at(Tok::Ident) && cur().text == "switch" && peek().kind == Tok::LParen) {
            take();
            expect(Tok::LParen, "'(' after switch");
            auto s = ms(StmtKind::Switch, line);
            s->expr = parse_expr();
            expect(Tok::RParen, "')' after the switch subject");
            expect(Tok::LBrace, "'{' after switch (...)");
            while (!at(Tok::RBrace) && !at(Tok::End)) {
                if (eat(Tok::KwElse)) {
                    expect(Tok::Colon, "':' after else");
                    s->else_body = parse_block();
                } else if (at(Tok::Ident) && cur().text == "case") {
                    take();
                    auto c = ms(StmtKind::Block, here());
                    c->expr = parse_expr();
                    expect(Tok::Colon, "':' after case");
                    c->body = parse_block();
                    s->body.push_back(std::move(c));
                } else {
                    fail("expected 'case' or 'else' in a switch body");
                }
                eat(Tok::Comma);
            }
            expect(Tok::RBrace, "'}' after the switch body");
            return s;
        }
        // `cin >> x;`: read one value into an existing variable.
        if (at(Tok::Ident) && cur().text == "cin" && peek().kind == Tok::Shr) {
            take();
            expect(Tok::Shr, "'>>' after cin");
            const Token& v = expect(Tok::Ident, "variable name");
            expect(Tok::Semi, "';' after cin >>");
            auto s = ms(StmtKind::Read, line);
            s->name = v.text;
            s->declared = JType::Error;      // existing variable
            return s;
        }
        if (at(Tok::Ident) && cur().text == "cout" &&
            (peek().kind == Tok::Shl || peek().kind == Tok::LParen)) {
            take();                                     // `cout`
            std::vector<ExprPtr> terms;
            if (eat(Tok::Shl)) {
                terms.push_back(parse_add());           // stops before `<<`
                while (eat(Tok::Shl)) terms.push_back(parse_add());
            } else {
                expect(Tok::LParen, "'(' after cout");
                if (!at(Tok::RParen)) {
                    terms.push_back(parse_expr());
                    while (eat(Tok::Comma)) terms.push_back(parse_expr());
                }
                expect(Tok::RParen, "')' after cout arguments");
            }
            expect(Tok::Semi, "';' after cout");
            auto block = ms(StmtKind::Block, line);
            for (auto& t : terms) {
                auto c = ms(StmtKind::Cout, line);
                c->expr = std::move(t);
                block->body.push_back(std::move(c));
            }
            return block;
        }
        if (const_ahead()) {
            parse_const();
            return ms(StmtKind::Block, line);      // no-op statement
        }
        // Block-scoped `$namespace`: only this block sees the new namespace.
        if (at(Tok::Dollar) && p_ + 2 < t_.size() &&
            t_[p_ + 1].kind == Tok::Ident && t_[p_ + 1].text == "namespace") {
            take(); take();
            current_ns_ = expect(Tok::Ident, "namespace name").text;
            eat(Tok::Semi);
            return ms(StmtKind::Block, line);
        }
        // `using namespace logic;`: the function-operator namespace becomes
        // implicit in this region.
        if (at(Tok::Ident) && cur().text == "using" &&
            p_ + 2 < t_.size() && t_[p_ + 1].kind == Tok::Ident &&
            t_[p_ + 1].text == "namespace" && t_[p_ + 2].kind == Tok::Ident &&
            t_[p_ + 2].text == "logic") {
            take(); take(); take();
            expect(Tok::Semi, "';' after using namespace logic");
            logic_ns_ = true;
            return ms(StmtKind::Block, line);
        }
        if (at_type_start()) {
            JType ty = parse_type(false);
            // `int[3] a` / `type[] ts` are not accepted forms: the length goes
            // after the name, C style -- `int a[3]`, `type ts[3]`. A `type[]`
            // is a PARAMETER spelling only (a descriptor list with no length),
            // not a variable declaration.
            if (at(Tok::LBracket))
                fail("array length goes after the name: write 'int a[3]' / "
                     "'type ts[3]', not 'int[3] a' / 'type[] ts'");
            const Token& n = expect(Tok::Ident, "variable name");
            const std::string decl_type_name =
                (ty == JType::Param || ty == JType::Obj) ? last_type_name_
                                                         : std::string();
            int64_t array_len = 0;
            if (at(Tok::LBracket)) {
                take();
                if (!at(Tok::IntLit)) fail("expected a constant length in '[...]'");
                array_len = take().ival;
                if (array_len <= 0) fail("array length must be positive");
                expect(Tok::RBracket, "']' after the array length");
                // `int a[3];`, `int a[3] = {};`, `int a[3] = {1,2,3};`
                // `type ts[2] = {Point, int};` is the same shape with type
                // names as elements: still compile-time only.
                auto s = ms(StmtKind::VarDecl, line);
                s->declared = ty;
                s->type_name = decl_type_name;
                s->name = n.text;
                s->array_len = array_len;
                if (eat(Tok::Assign)) {
                    expect(Tok::LBrace, "'{' to initialise the array");
                    if (!at(Tok::RBrace)) {
                        for (;;) {
                            // A `type ts[N] = {Point, int}` holds TYPE NAMES,
                            // not expressions -- each element is a descriptor.
                            if (ty == JType::Type) {
                                if (at(Tok::Ident) || at_type_start())
                                    s->array_init.push_back(mk_var_name(take()));
                                else
                                    fail("expected a type name in the type list");
                            } else {
                                s->array_init.push_back(parse_expr());
                            }
                            if (!eat(Tok::Comma)) break;
                        }
                    }
                    expect(Tok::RBrace, "'}' after the initialiser list");
                    if (static_cast<int64_t>(s->array_init.size()) > array_len)
                        fail("array initialiser has " +
                             std::to_string(s->array_init.size()) +
                             " elements, declaration says " +
                             std::to_string(array_len));
                }
                expect(Tok::Semi, "';'");
                return s;
            }
            // `str s << cin;` declares and fills from input in one step.
            if (at(Tok::Shl)) {
                take();
                const Token& src = expect(Tok::Ident, "'cin'");
                if (src.text != "cin") fail("expected 'cin' after '<<'");
                expect(Tok::Semi, "';' after the input declaration");
                auto s = ms(StmtKind::Read, line);
                s->name = n.text;
                s->declared = ty;
                return s;
            }
            expect(Tok::Assign, "'=' in a declaration");
            auto s = ms(StmtKind::VarDecl, line);
            s->declared = ty;
            s->type_name = decl_type_name;
            s->name = n.text;
            // `type t = Point;` / `type t = int;`: the initialiser is a TYPE
            // NAME, not an expression. cit keeps it as a descriptor handle; for
            // now only statically known names are accepted.
            if (ty == JType::Type) {
                use_feature(FEAT_CIT, "type descriptors", DiagPos{line.line, 1});
                if (at(Tok::Ident)) {
                    s->type_name = take().text;
                } else {
                    const JType b = [&] {
                        if (eat(Tok::KwInt))   return JType::Int;
                        if (eat(Tok::KwBool))  return JType::Bool;
                        if (eat(Tok::KwF64))   return JType::Float;
                        if (eat(Tok::KwF32))   return JType::Float32;
                        if (eat(Tok::KwFull))  return JType::Full;
                        if (eat(Tok::KwValt))  return JType::Valt;
                        if (eat(Tok::KwStr))   return JType::Str;
                        return JType::Error;
                    }();
                    if (b == JType::Error)
                        fail("'type' must be initialised with a class or a "
                             "builtin type name");
                    s->type_name = jtype_name(b);
                }
                expect(Tok::Semi, "';' after a type declaration");
                return s;
            }
            s->expr = parse_expr();
            expect(Tok::Semi, "';'");
            return s;
        }
        if (eat(Tok::KwReturn)) {
            auto s = ms(StmtKind::Return, line);
            if (!at(Tok::Semi)) s->expr = parse_expr();
            expect(Tok::Semi, "';'");
            return s;
        }
        if (eat(Tok::KwIf)) {
            auto s = ms(StmtKind::If, line);
            expect(Tok::LParen, "'(' after if");
            s->expr = parse_expr();
            expect(Tok::RParen, "')'");
            s->body = parse_block();
            if (eat(Tok::KwElse)) {
                // `else if` is sugar: the nested if becomes the single
                // statement of the else branch, so it needs no new IR shape.
                if (at(Tok::KwIf)) s->else_body.push_back(parse_stmt());
                else s->else_body = parse_block();
            }
            return s;
        }
        if (eat(Tok::KwWhile)) {
            auto s = ms(StmtKind::While, line);
            expect(Tok::LParen, "'(' after while");
            s->expr = parse_expr();
            expect(Tok::RParen, "')'");
            s->body = parse_block();
            return s;
        }
        // `for (init; cond; update)` is desugared by the code generator into
        // a labeled condition + body + update, using only existing IR jumps.
        if (eat(Tok::KwFor)) {
            // `for (auto x : arr) { ... }` -- range form over a fixed-length
            // array, whose size is known at compile time.
            // `for (int x : c)`: an EXPLICIT element type. It is what makes a
            // generic container iterable -- the element type gives the
            // monomorphisation something to bind (see codegen).
            if (at(Tok::LParen) && p_ + 3 < t_.size() &&
                t_[p_ + 3].kind == Tok::Colon && t_[p_ + 2].kind == Tok::Ident) {
                const bool type_start =
                    t_[p_ + 1].kind == Tok::KwInt || t_[p_ + 1].kind == Tok::KwBool ||
                    t_[p_ + 1].kind == Tok::KwF64 || t_[p_ + 1].kind == Tok::KwF32 ||
                    t_[p_ + 1].kind == Tok::KwFull || t_[p_ + 1].kind == Tok::KwValt ||
                    t_[p_ + 1].kind == Tok::KwStr ||
                    (t_[p_ + 1].kind == Tok::Ident && t_[p_ + 1].text != "auto");
                if (type_start) {
                    take();                              // '('
                    auto s = ms(StmtKind::ForEach, line);
                    s->declared = parse_type(false);
                    s->type_name = last_type_name_;
                    s->name = expect(Tok::Ident, "loop variable").text;
                    expect(Tok::Colon, "':' in a range-for");
                    s->expr = parse_expr();
                    expect(Tok::RParen, "')' after the range");
                    s->body = parse_block();
                    return s;
                }
            }
            if (at(Tok::LParen) && p_ + 3 < t_.size() &&
                t_[p_ + 1].kind == Tok::Ident && t_[p_ + 1].text == "auto" &&
                t_[p_ + 2].kind == Tok::Ident && t_[p_ + 3].kind == Tok::Colon) {
                take();                                  // '('
                take();                                  // 'auto'
                auto s = ms(StmtKind::ForEach, line);
                s->name = expect(Tok::Ident, "loop variable").text;
                expect(Tok::Colon, "':' in a range-for");
                s->expr = parse_expr();
                expect(Tok::RParen, "')' after the range");
                s->body = parse_block();
                return s;
            }
            auto s = ms(StmtKind::For, line);
            expect(Tok::LParen, "'(' after for");
            if (!at(Tok::Semi)) {
                if (at_type_start())
                    s->init = parse_stmt();          // consumes its ';'
                else {
                    s->init = ms(StmtKind::ExprStmt, here());
                    s->init->expr = parse_expr();
                    expect(Tok::Semi, "';' in for-initialiser");
                }
            } else take();
            if (!at(Tok::Semi)) s->expr = parse_expr();
            expect(Tok::Semi, "';' in for-condition");
            if (!at(Tok::RParen)) s->update = parse_simple_stmt();
            expect(Tok::RParen, "')' after for-clauses");
            s->body = parse_block();
            return s;
        }
        if (eat(Tok::KwBreak)) {
            auto s = ms(StmtKind::Break, line);
            expect(Tok::Semi, "';' after break");
            return s;
        }
        if (eat(Tok::KwContinue)) {
            auto s = ms(StmtKind::Continue, line);
            expect(Tok::Semi, "';' after continue");
            return s;
        }
        // `$load(Root, "tag");` / `$unload(Root, "tag");` -- change v2 switch.
        if (at(Tok::Dollar)) {
            const size_t save = p_;
            take();                                   // '$'
            if (at(Tok::Ident) && peek().kind == Tok::LParen &&
                (cur().text == "load" || cur().text == "unload")) {
                const std::string kw = take().text;
                take();                               // '('
                auto s = ms(StmtKind::ChangeLoad, line);
                s->name = expect(Tok::Ident, "change root name").text;
                eat(Tok::Comma);
                if (at(Tok::StrLit)) s->type_name = take().text;
                expect(Tok::RParen, "')' after $load/$unload");
                expect(Tok::Semi, "';' after $load/$unload");
                s->load_on = (kw == "load");
                return s;
            }
            p_ = save;
        }
        // `try { ... } catch (e) { ... again; / break; }`
        if (at(Tok::Ident) && cur().text == "try" && peek().kind == Tok::LBrace) {
            use_feature(FEAT_TRY, "try/catch", DiagPos{line.line, 1});
            take();
            auto s = ms(StmtKind::Try, line);
            s->body = parse_block();
            if (!(at(Tok::Ident) && cur().text == "catch"))
                fail("expected 'catch (e)' after the try block");
            take();
            expect(Tok::LParen, "'(' after catch");
            s->name = expect(Tok::Ident, "error-code variable").text;
            expect(Tok::RParen, "')' after the catch variable");
            s->else_body = parse_block();
            return s;
        }
        // `again;` / `again(wundo);` -- rerun the try body (only valid
        // inside catch). `wundo` also rolls back field/element writes made in
        // the try body (allocation rollback is always on).
        if (at(Tok::Ident) && cur().text == "again" &&
            (peek().kind == Tok::Semi || peek().kind == Tok::LParen)) {
            take();
            auto s = ms(StmtKind::Again, line);
            if (eat(Tok::LParen)) {
                const Token& k = expect(Tok::Ident, "'wundo' after 'again('");
                if (k.text != "wundo") fail("'again(' takes only 'wundo'");
                s->wundo = true;
                expect(Tok::RParen, "')' after again(wundo)");
            }
            expect(Tok::Semi, "';' after again");
            return s;
        }
        if (at(Tok::LBrace)) {
            auto s = ms(StmtKind::Block, line);
            s->body = parse_block();
            return s;
        }
        // 符号篇 7: `a[i] = v` writes a pool-backed element.
        if (at(Tok::Ident) && t_[p_ + 1].kind == Tok::LBracket) {
            const size_t save = p_;
            const std::string name = take().text;
            take();  // '['
            ExprPtr idx = parse_expr();
            expect(Tok::RBracket, "']' after index");
            if (at(Tok::Assign)) {
                take();
                auto s = ms(StmtKind::IndexAssign, line);
                s->name = name; s->index = std::move(idx);
                s->expr = parse_expr();
                expect(Tok::Semi, "';'");
                return s;
            }
            p_ = save;                 // not an assignment: reparse as expression
        }
        // `p.x = v;` -- a field assignment (speculative, restored on failure).
        if (at(Tok::Ident)) {
            const size_t save = p_;
            const Token& obj = take();
            if (eat(Tok::Dot)) {
                const Token& fn = expect(Tok::Ident, "field name");
                if (eat(Tok::Assign)) {
                    auto s = ms(StmtKind::MemberAssign, line);
                    auto m = mk(ExprKind::Member, line);
                    auto ob = mk(ExprKind::Var, line);
                    ob->name = obj.text;
                    m->a = std::move(ob);
                    m->name = fn.text;
                    s->index = std::move(m);
                    s->expr = parse_expr();
                    expect(Tok::Semi, "';' after a field assignment");
                    return s;
                }
            }
            p_ = save;
        }
        if (at(Tok::Ident) && t_[p_ + 1].kind == Tok::Assign) {
            const Token& n = take();
            take();  // '='
            auto s = ms(StmtKind::Assign, line);
            s->name = n.text; s->expr = parse_expr();
            expect(Tok::Semi, "';'");
            return s;
        }
        auto s = ms(StmtKind::ExprStmt, line);
        s->expr = parse_expr();
        expect(Tok::Semi, "';'");
        return s;
    }

    // ---- expressions: lowest precedence first ----
    ExprPtr parse_expr() {
        // `{1, 2, 3}` is an ARRAY LITERAL, only meaningful as an argument. It
        // parses here so `f({1,2,3})` works; its element type comes from the
        // callee's parameter (codegen infers it). A bare `{...}` outside an
        // argument list is a syntax error, caught by the caller.
        if (at(Tok::LBrace)) {
            DiagPos l = here();
            take();                          // '{'
            auto e = mk(ExprKind::ArrayLit, l);
            if (!at(Tok::RBrace)) {
                for (;;) {
                    e->args.push_back(parse_expr());
                    if (!eat(Tok::Comma)) break;
                }
            }
            expect(Tok::RBrace, "'}' after array literal");
            return e;
        }
        return parse_or();
    }
    ExprPtr parse_or() {
        auto a = parse_and();
        while (at(Tok::OrOr)) {
            DiagPos l = here_of(take());
            a = binary("||", std::move(a), parse_and(), l);
        }
        return a;
    }
    ExprPtr parse_and() {
        auto a = parse_cmp();
        while (at(Tok::AndAnd)) {
            DiagPos l = here_of(take());
            a = binary("&&", std::move(a), parse_cmp(), l);
        }
        return a;
    }
    ExprPtr parse_cmp() {
        auto a = parse_shift();
        for (;;) {
            const char* op = nullptr;
            switch (cur().kind) {
                case Tok::Eq:        op = "=="; break;
                case Tok::Ne:        op = "!="; break;
                case Tok::Lt:        op = "<";  break;
                case Tok::Gt:        op = ">";  break;
                case Tok::Le:        op = "<="; break;
                case Tok::Ge:        op = ">="; break;
                case Tok::Spaceship: op = "<=>";break;
                default: return a;
            }
            DiagPos l = here_of(take());
            a = binary(op, std::move(a), parse_shift(), l);
        }
    }
    // C precedence: shifts bind looser than + - and tighter than comparisons.
    ExprPtr parse_shift() {
        auto a = parse_add();
        while (at(Tok::Shl) || at(Tok::Shr)) {
            DiagPos l = here();
            const char* op = take().kind == Tok::Shl ? "<<" : ">>";
            a = binary(op, std::move(a), parse_add(), l);
        }
        return a;
    }
    ExprPtr parse_add() {
        auto a = parse_mul();
        while (at(Tok::Plus) || at(Tok::Minus)) {
            DiagPos l = here();
            const char* op = take().kind == Tok::Plus ? "+" : "-";
            a = binary(op, std::move(a), parse_mul(), l);
        }
        return a;
    }
    ExprPtr parse_mul() {
        auto a = parse_unary();
        while (at(Tok::Star) || at(Tok::Slash) || at(Tok::Percent)) {
            DiagPos l = here();
            Tok k = take().kind;
            const char* op = k == Tok::Star ? "*" : (k == Tok::Slash ? "/" : "%");
            a = binary(op, std::move(a), parse_unary(), l);
        }
        return a;
    }
    ExprPtr parse_unary() {
        // Prefix `*` (dereference) and `++` (increment): both are function
        // operators resolved through @logic when the operand is an object.
        if (at(Tok::Star) || at(Tok::PlusPlus)) {
            DiagPos l = here();
            Tok k = take().kind;
            auto e = mk(ExprKind::Unary, l);
            e->op = k == Tok::Star ? "*" : "++";
            e->a = parse_unary();
            return e;
        }
        if (at(Tok::Minus) || at(Tok::Bang)) {
            DiagPos l = here();
            Tok k = take().kind;
            auto e = mk(ExprKind::Unary, l);
            e->op = k == Tok::Minus ? "-" : "!";
            e->a = parse_unary();
            return e;
        }
        return parse_primary();
    }
    // StrInterp payload alternates TEXT <sep> EXPR <sep> ...; fold with
    // STR_APPEND / STR_FMT into one expression producing a string handle.
    ExprPtr build_interp(const Token& tok) {
        const std::string enc = tok.text;
        const char SEP = '\x1f';
        std::vector<std::string> parts;
        size_t start = 0;
        for (size_t i = 0; i <= enc.size(); ++i) {
            if (i == enc.size() || enc[i] == SEP) {
                parts.push_back(enc.substr(start, i - start));
                start = i + 1;
            }
        }
        ExprPtr acc;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i % 2 == 0) {                       // literal text segment
                ExprPtr seg = mk(ExprKind::StrLit, here_of(tok));
                seg->name = parts[i];
                if (!acc) { acc = std::move(seg); continue; }
                ExprPtr cat = mk(ExprKind::Binary, here_of(tok));
                cat->op = "$cat"; cat->a = std::move(acc); cat->b = std::move(seg);
                acc = std::move(cat);
            } else {                                // ${expr} source segment
                ExprPtr val = lex_and_parse_expr(parts[i], tok.line);
                ExprPtr fmt = mk(ExprKind::Binary, here_of(tok));
                fmt->op = "$fmt"; fmt->a = std::move(acc); fmt->b = std::move(val);
                acc = std::move(fmt);
            }
        }
        return acc ? std::move(acc) : mk(ExprKind::StrLit, here_of(tok));
    }

    // Parse a single interpolation expression (identifier / integer / f64)
    // from its source spelling using the same lexer + expression parser.
    ExprPtr lex_and_parse_expr(const std::string& src, size_t /*line*/) {
        auto toks = lex_jms(src);
        Parser p(toks);
        return p.parse_expr();
    }

    // `p.x` / `p.move(3)` / `a[i]` bind tighter than any binary operator.
    ExprPtr parse_primary() {
        ExprPtr e = parse_primary_raw();
        for (;;) {
            if (at(Tok::Dot)) {
                DiagPos dl = here();
                take();
                const Token& n = expect(Tok::Ident, "field or method name");
                if (eat(Tok::LParen)) {
                    auto m = mk(ExprKind::MethodCall, dl);
                    m->name = n.text;
                    m->a = std::move(e);
                    if (!at(Tok::RParen)) {
                        for (;;) {
                            m->args.push_back(parse_expr());
                            if (!eat(Tok::Comma)) break;
                        }
                    }
                    expect(Tok::RParen, "')' after method arguments");
                    e = std::move(m);
                } else {
                    auto m = mk(ExprKind::Member, dl);
                    m->name = n.text;
                    m->a = std::move(e);
                    e = std::move(m);
                }
                continue;
            }
            break;
        }
        return e;
    }

    ExprPtr parse_primary_raw() {
        DiagPos l = here();
        if (at(Tok::IntLit)) {
            auto e = mk(ExprKind::IntLit, l);
            e->ival = take().ival;
            return e;
        }
        if (at(Tok::StrLit)) {
            auto e = mk(ExprKind::StrLit, l);
            e->name = take().text;
            return e;
        }
        if (at(Tok::StrInterp)) {
            const Token tok = take();
            return build_interp(tok);
        }
        if (at(Tok::F64Lit)) {
            auto e = mk(ExprKind::F64Lit, l);
            e->ival = take().ival;             // IEEE-754 bit pattern
            return e;
        }
        if (at(Tok::F32Lit)) {
            auto e = mk(ExprKind::F32Lit, l);
            e->ival = take().ival;             // binary32 bit pattern
            return e;
        }
        if (at(Tok::FullLit)) {
            auto e = mk(ExprKind::FullLit, l);
            e->ival = take().ival;             // parsed as f64, converted at runtime
            return e;
        }
        if (at(Tok::KwTrue) || at(Tok::KwFalse)) {
            auto e = mk(ExprKind::BoolLit, l);
            e->bval = take().kind == Tok::KwTrue;
            return e;
        }
        // `$Core::GC::op(handle)`: the memory interface. It is an expression
        // (it returns a value), so it is parsed here rather than as a
        // statement-level directive.
        // `::` is lexed as TWO Colon tokens, so each separator costs two slots.
        if (at(Tok::Dollar) && p_ + 7 < t_.size() &&
            t_[p_ + 1].kind == Tok::Ident && t_[p_ + 1].text == "Core" &&
            t_[p_ + 2].kind == Tok::Colon && t_[p_ + 3].kind == Tok::Colon &&
            t_[p_ + 4].kind == Tok::Ident &&
            t_[p_ + 5].kind == Tok::Colon && t_[p_ + 6].kind == Tok::Colon &&
            t_[p_ + 7].kind == Tok::Ident) {
            // `$Core::<NS>::op(...)`: the namespace is part of the name, so a
            // new subsystem (GC, FS, ...) needs no parser change.
            DiagPos gl = here();
            const std::string ns = t_[p_ + 4].text;
            for (int i = 0; i < 7; ++i) take();            // $ Core : : NS : :
            auto call = mk(ExprKind::Call, gl);
            const std::string op = take().text;
            // `$Core::mpit::*` is the MEMORY MANAGER. Its operations are the
            // allocation builtins themselves, so the prefix is stripped and
            // they dispatch exactly like the bare `alloc` / `free` / `alen`.
            // Anything else under that namespace is a typo and is reported
            // here rather than as a mysterious "undeclared function".
            // The FULL name is kept: `$Core::*` entries are either folded to
            // a value by the compiler ($Core::err::*) or executed by the JER
            // kernel ($Core::mpit::*), and diagnostics must name the exact
            // package entry that failed -- never a stripped bare word.
            if (ns == "mpit" && op != "alloc" && op != "free" && op != "alen")
                fail("unknown operation '$Core::mpit::" + op +
                     "' (alloc, free, alen)");
            call->name = "$Core::" + ns + "::" + op;
            expect(Tok::LParen, "'(' after the GC operation");
            if (!at(Tok::RParen)) {
                for (;;) {
                    call->args.push_back(parse_expr());
                    if (!eat(Tok::Comma)) break;
                }
            }
            expect(Tok::RParen, "')' after the GC arguments");
            return call;
        }
        // `[x, y](int a) { ... }`: a lambda. Captures are copied by value into
        // an environment object at the call site; one source position always
        // lifts to ONE hidden function, so instances share code.
        if (at(Tok::LBracket)) {
            DiagPos ll = here();
            take();                                       // '['
            auto lam = mk(ExprKind::Lambda, ll);
            if (!at(Tok::RBracket)) {
                for (;;) {
                    lam->caps.push_back(expect(Tok::Ident, "captured name").text);
                    if (!eat(Tok::Comma)) break;
                }
            }
            expect(Tok::RBracket, "']' after the capture list");
            expect(Tok::LParen, "'(' after the capture list");
            if (!at(Tok::RParen)) {
                for (;;) {
                    JParam lp;
                    lp.line = here().line;
                    lp.type = parse_type(false);
                    if (lp.type == JType::Param || lp.type == JType::Obj)
                        lp.type_name = last_type_name_;
                    lp.name = expect(Tok::Ident, "parameter name").text;
                    lam->lparams.push_back(lp);
                    if (!eat(Tok::Comma)) break;
                }
            }
            expect(Tok::RParen, "')' after the parameters");
            lam->lbody = std::make_shared<std::vector<StmtPtr>>(parse_block());
            if (at(Tok::LParen)) {                        // immediate call
                take();
                auto call = mk(ExprKind::Call, ll);
                call->a = std::move(lam);
                if (!at(Tok::RParen)) {
                    for (;;) {
                        call->args.push_back(parse_expr());
                        if (!eat(Tok::Comma)) break;
                    }
                }
                expect(Tok::RParen, "')' after the arguments");
                return call;
            }
            return lam;
        }
        if (eat(Tok::LParen)) {
            auto e = parse_expr();
            expect(Tok::RParen, "')'");
            return e;
        }
        if (at(Tok::Ident)) {
            std::string name = take().text;
            // `game::damage(...)`: an explicit qualification.
            if (name != "auto" && at(Tok::Colon) && p_ + 1 < t_.size() &&
                t_[p_ + 1].kind == Tok::Colon) {
                take(); take();
                if (at(Tok::Ident)) name += "::" + take().text;
            } else if (!current_ns_.empty() && ns_funcs_.count(name)) {
                // Bare call inside the namespace: bind to the prefixed one.
                name = current_ns_ + "::" + name;
            } else if (logic_ns_ && at(Tok::LParen)) {
                // With `using namespace logic`, a bare CALL tries the function
                // operators first; codegen falls back to a plain function if
                // no binding matches. Variables are untouched.
                name = "logic::" + name;
            }
            // change 篇: `f[3](x)` calls the @change/@Lchange overload
            // registered under tag seq 3 (resolved to a dispatch slot).
            if (p_ + 3 < t_.size() && at(Tok::LBracket) &&
                t_[p_ + 1].kind == Tok::IntLit &&
                t_[p_ + 2].kind == Tok::RBracket &&
                t_[p_ + 3].kind == Tok::LParen) {
                take();  // '['
                const int64_t seq = take().ival;
                take();  // ']'
                take();  // '('
                auto e = mk(ExprKind::Call, l);
                e->name = name; e->dispatch_seq = seq;
                if (!at(Tok::RParen)) {
                    for (;;) {
                        e->args.push_back(parse_expr());
                        if (!eat(Tok::Comma)) break;
                    }
                }
                expect(Tok::RParen, "')' after dispatch arguments");
                return e;
            }
            if (name == "new") {                 // `new Point(1, 2)`
                const Token& cn = expect(Tok::Ident, "class name after 'new'");
                auto e = mk(ExprKind::New, l);
                e->name = cn.text;
                // `new ts[2](...)`: build from descriptor 2 of the type list
                // `ts`. Constant index only -- the choice is made at compile
                // time, so no runtime descriptor table is needed.
                if (at(Tok::LBracket)) {
                    take();
                    if (!at(Tok::IntLit))
                        fail("'new t[i]' needs a constant descriptor index");
                    e->new_indexed = true;
                    e->ival = take().ival;
                    expect(Tok::RBracket, "']' after the descriptor index");
                    if (e->ival < 0)
                        fail("descriptor index must not be negative");
                }
                expect(Tok::LParen, "'(' after the class name");
                if (!at(Tok::RParen)) {
                    for (;;) {
                        e->args.push_back(parse_expr());
                        if (!eat(Tok::Comma)) break;
                    }
                }
                expect(Tok::RParen, "')' after the constructor arguments");
                // Allocation form: `~> [frag]` (default) or `~> [nofrag]`.
                if (eat(Tok::TildeArrow)) {
                    expect(Tok::LBracket, "'[' after ~>");
                    const Token& mode =
                        expect(Tok::Ident, "frag or nofrag after 'new ... ~>'");
                    if (mode.text == "nofrag") e->new_frag = false;
                    else if (mode.text == "frag") e->new_frag = true;
                    else fail("allocation form must be 'frag' or 'nofrag'");
                    expect(Tok::RBracket, "']' after the allocation form");
                }
                return e;
            }
            if (at(Tok::LParen)) {
                take();
                auto e = mk(ExprKind::Call, l);
                e->name = name;
                if (!at(Tok::RParen)) {
                    for (;;) {
                        e->args.push_back(parse_expr());
                        if (!eat(Tok::Comma)) break;
                    }
                }
                expect(Tok::RParen, "')' after arguments");
                return e;
            }
            if (const auto ci = consts_.find(name); ci != consts_.end()) {
                ExprPtr lit = mk(ExprKind::IntLit, l);
                lit->ival = ci->second;
                return lit;
            }
            ExprPtr e = mk(ExprKind::Var, l);
            e->name = name;
            while (at(Tok::LBracket)) {
                take();
                ExprPtr idx = parse_expr();
                expect(Tok::RBracket, "']' after index");
                auto ix = mk(ExprKind::Index, l);
                ix->a = std::move(e);
                ix->b = std::move(idx);
                e = std::move(ix);
            }
            return e;
        }
        fail("expected an expression");
    }
};

} // namespace

JModule parse_jms(const std::vector<Token>& toks, uint32_t features) {
    return Parser(toks, features).parse_module();
}

} // namespace jms
