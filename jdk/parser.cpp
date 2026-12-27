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
        module_ = &m;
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
            if (at(Tok::TildeArrow)) {
                JComplexList list = parse_complex_list();
                for (const auto& it : list.items)
                    if (it.kind == JComplexItem::Kind::Ident && handler.empty())
                        handler = it.text;
                materialise_sp_logic(JSpLogic::Owner::Label, lname, list);
            }
            eat(Tok::Semi);
            m.label_handlers[lname] = handler;
            custom_labels_.insert(lname);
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
                    if (at(Tok::Amp)) { take(); target += "&"; }
                    expect(Tok::Semi, "';' after $typename");
                    // Reject cycles at declaration time as well as use time.
                    const std::string resolved = resolve_alias(target, here());
                    (void)resolved;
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
        m.sp_logics = sp_logics_;
        m.features_used = used_;
        return m;
    }

    // `@entry class TestMain { @main int main() { ... } } ~> [null];`
    // There is no object model yet, so a class is a *declaration container*:
    // its methods are ordinary functions and the environment list on the class
    // is the program's environment specification.
    void parse_class(JModule& m) {
        std::vector<std::pair<std::string, std::string>> class_ann_args;
        while (at(Tok::At) || at(Tok::Dollar)) {
            if (eat(Tok::Dollar)) continue;
            take();                                     // '@'
            // `valt` is a keyword type name but also the `@valt` annotation.
            if (!at(Tok::Ident) && !at(Tok::KwValt))
                fail("expected annotation name");
            const Token& ann = take();
            // `@root::change`: remember what followed the `::`.
            pending_qual_.clear();
            if (at(Tok::Colon) && p_ + 1 < t_.size() &&
                t_[p_ + 1].kind == Tok::Colon) {
                take();
                take();
                if (at(Tok::Ident)) pending_qual_ = take().text;
            }
            // An unknown logic label is a hard error: a misspelled @annotation
            // must never silently compile as if it were absent. Library-declared
            // `$label` names are registered in custom_labels_.
            if (!known_label(ann.text) && !custom_labels_.count(ann.text))
                fail_at({ann.line, ann.col},
                        "unknown logic label '@" + ann.text +
                        "' (no built-in or $label-declared handler)");
            if (custom_labels_.count(ann.text)) pending_custom_ = ann.text;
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
            if (ann.text == "valt") pending_valt_ = true;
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
                take();  // '('
                if (!at(Tok::RParen)) {
                    for (;;) {
                        const Token key = expect(Tok::Ident, "annotation argument name");
                        expect(Tok::Assign, "'=' in annotation argument");
                        const Token val = cur();
                        if (val.kind != Tok::IntLit && val.kind != Tok::StrLit &&
                            val.kind != Tok::Ident && val.kind != Tok::KwTrue &&
                            val.kind != Tok::KwFalse)
                            fail("expected a literal in annotation argument '" + key.text + "'");
                        take();
                        class_ann_args.emplace_back(ann.text, key.text + "=" + val.text);
                        if (!eat(Tok::Comma)) break;
                    }
                }
                expect(Tok::RParen, "')' after annotation arguments");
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
        const bool valt_container = pending_valt_;
        pending_entry_ = false;
        pending_valt_ = false;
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
                JComplexList list = parse_complex_list();
                eat(Tok::Semi);
                materialise_sp_logic(JSpLogic::Owner::Template, jt.name, list);
            }
            m.templates.push_back(std::move(jt));
            return;
        }
        // Design 11: every ordinary `class` is implicitly `@valt` -- `this` is
        // the logical form of a valt handle, so methods always take that handle
        // as their implicit first argument regardless of field count. `@valt
        // class` is the explicit declaration-container spelling; its methods
        // can be called as `obj.m(args)` (valt body implicit) or `C::m(body,
        // args)` (valt body explicit). An `@entry class` is conceptually a
        // @valt container bound to the built-in "JmS标准Main入口逻辑"; that
        // logic is optimised away at compile time, so its valt body is elided
        // and its methods lower to plain entry functions.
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
            if (class_entry && !is_root_change) m.funcs.push_back(std::move(f));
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
                    jc.ann_args = class_ann_args;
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
        bool pushed_class = false;
        if (class_entry) {
            // The built-in JmS标准Main入口逻辑 binds this container to the
            // entry; because the logic folds away at compile time, no runtime
            // valt body is emitted for the entry call.
            JComplexList main_logic;
            main_logic.line = name.line;
            main_logic.col = name.col;
            JComplexItem item;
            item.kind = JComplexItem::Kind::Str;
            item.text = "JmS标准Main入口逻辑";
            main_logic.items.push_back(item);
            materialise_sp_logic(JSpLogic::Owner::Env, name.text, main_logic);
        } else {
            JClass jc;
            jc.ann_args = std::move(class_ann_args);
            jc.name = name.text;
            jc.fields = std::move(fields);
            jc.methods = std::move(methods);
            jc.valt_container = valt_container;
            m.classes.push_back(std::move(jc));
            pushed_class = true;
        }
        eat(Tok::Semi);              // `};` is the usual spelling
        if (!pending_custom_.empty()) {
            JMetaEntry me;
            me.label = pending_custom_;
            me.class_name = name.text;
            me.line = name.line;
            if (pushed_class) {
                const JClass& jc = m.classes.back();
                for (size_t i = 0; i < jc.fields.size(); ++i) {
                    if (i) me.fields_desc += ",";
                    me.fields_desc += jc.fields[i].name + ":" +
                                      jtype_name(jc.fields[i].type);
                }
            }
            m.meta_entries.push_back(std::move(me));
            pending_custom_.clear();
        }
        if (at(Tok::TildeArrow)) parse_env(m.env, m);
    }

    // `~> [null]` = documented defaults [true, "UTF-8", null]; the explicit
    // form is [allow_io, encoding, converter].
    void parse_env(JEnv& env, JModule& m) {
        JComplexList list = parse_complex_list();
        eat(Tok::Semi);
        env = JEnv{};
        env.explicit_spec = true;
        bool seen_io = false, seen_enc = false, seen_conv = false;
        for (const auto& it : list.items) {
            using K = JComplexItem::Kind;
            if (it.kind == K::Ident && it.text == "null") continue;
            else if (it.kind == K::Bool) {
                if (seen_io)
                    fail_at({it.line, it.col}, "duplicate allow_io in the entry environment list");
                env.allow_io = it.bval; seen_io = true;
            } else if (it.kind == K::Str) {
                if (seen_enc)
                    fail_at({it.line, it.col}, "duplicate encoding in the entry environment list");
                if (it.text != "UTF-8")
                    fail_at({it.line, it.col},
                            "unsupported environment encoding '" + it.text +
                            "' (only UTF-8 is supported; all entry output is UTF-8)");
                env.encoding = it.text; seen_enc = true;
            } else if (it.kind == K::Ident) {
                if (seen_conv)
                    fail_at({it.line, it.col}, "duplicate converter in the entry environment list");
                env.converter = it.text; seen_conv = true;
            } else {
                fail_at({it.line, it.col},
                        "unexpected item in the entry environment list "
                        "(expected [allow_io, encoding, converter])");
            }
        }
        materialise_sp_logic(JSpLogic::Owner::Env, m.class_name, list);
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
            if (i < t_.size() &&
                (t_[i].kind == Tok::Ident || t_[i].kind == Tok::KwValt)) ++i;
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

    // Look ahead for a function DEFINITION inside a block:
    // `[annotations] type name(...) { ... }`.
    bool func_ahead() const {
        size_t i = p_;
        while (i < t_.size() &&
               (t_[i].kind == Tok::At || t_[i].kind == Tok::Dollar)) {
            if (t_[i].kind == Tok::Dollar) { ++i; continue; }
            ++i;
            if (i < t_.size() &&
                (t_[i].kind == Tok::Ident || t_[i].kind == Tok::KwValt)) ++i;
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
        if (i >= t_.size()) return false;
        const Tok k = t_[i].kind;
        if (k != Tok::KwInt && k != Tok::KwBool && k != Tok::KwVoid &&
            k != Tok::KwF64 && k != Tok::KwF32 && k != Tok::KwFull &&
            k != Tok::KwValt && k != Tok::KwStr && k != Tok::Ident)
            return false;
        ++i;   // first token of the return type
        // Walk type modifiers / alias names until the token before '(' is the
        // function name. Stop as soon as `Ident '('` appears.
        while (i + 1 < t_.size() &&
               (t_[i].kind == Tok::Star || t_[i].kind == Tok::Amp ||
                t_[i].kind == Tok::Ident)) {
            if (t_[i].kind == Tok::Ident && t_[i + 1].kind == Tok::LParen)
                break;
            ++i;
        }
        return i + 1 < t_.size() && t_[i].kind == Tok::Ident &&
               t_[i + 1].kind == Tok::LParen;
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
        // Standard block scope: a const lives only in the current block and
        // may shadow an outer one.
        consts_[name] = v;
    }

    static JType builtin_by_name(const std::string& n) {
        if (n == "int")   return JType::Int;
        if (n == "bool")  return JType::Bool;
        if (n == "void")  return JType::Void;
        if (n == "f64" || n == "double") return JType::Float;
        if (n == "f32" || n == "float")  return JType::Float32;
        if (n == "full")  return JType::Full;
        if (n == "valt")  return JType::Valt;
        if (n == "str")   return JType::Str;
        if (n == "type")  return JType::Type;   // cit's outward handle
        if (n == "tab_valt*") return JType::TabValtPtr;
        return JType::Error;
    }
    std::string resolve_alias(std::string name, DiagPos p) const {
        std::unordered_set<std::string> seen;
        while (alias_.count(name)) {
            if (!seen.insert(name).second)
                fail_at(p, "$typename alias cycle involving '" + name + "'");
            name = alias_.at(name);
        }
        return name;
    }

    static bool known_label(const std::string& n) {
        static const char* k[] = {"entry", "main", "templete", "template",
                                  "instantiate", "edit", "add", "logic",
                                  "root", "change", "Lchange", "valt"};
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
    // Block-local function definitions: visible name -> emitted name. Frames
    // are pushed/popped by parse_block(), giving true block scope.
    JModule* module_ = nullptr;
    std::vector<std::unordered_map<std::string, std::string>> local_funcs_;
    int block_func_seq_ = 0;
    std::string resolve_local_func(const std::string& name) const {
        for (size_t i = local_funcs_.size(); i > 0; --i) {
            auto it = local_funcs_[i - 1].find(name);
            if (it != local_funcs_[i - 1].end()) return it->second;
        }
        return {};
    }
    // `using namespace logic;` seen: bare calls may name a function operator.
    bool logic_ns_ = false;
    std::string pending_custom_;      // a `$label`-declared label on this class
    std::string pending_qual_;       // "change" when written `@root::change`
    bool pending_edit_ = false;      // @edit: shadow an existing member
    bool pending_add_  = false;      // @add:  attach a new member
    bool pending_valt_ = false;      // @valt: declaration container (valt body)
    std::vector<JHook> hooks_;
    std::vector<JSpLogic> sp_logics_;
    std::unordered_set<std::string> custom_labels_;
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

    JType parse_type(bool allow_void, bool* is_const_ref = nullptr) {
        if (is_const_ref) *is_const_ref = false;
        const bool is_const = (at(Tok::Ident) && cur().text == "const");
        if (is_const) take();
        const DiagPos start = here();
        // `T x` inside a template body: the parameter stands for a type.
        if (in_template_ && at(Tok::Ident)) {
            for (const auto& tp : tparams_) {
                if (cur().text == tp) {
                    take();
                    last_type_name_ = tp;
                    const bool amp = eat(Tok::Amp);
                    if (is_const_ref) *is_const_ref = is_const && amp;
                    return JType::Param;
                }
            }
        }
        // `$typename` aliases resolve to any type spelling, including chains,
        // builtins, classes and pointer modifiers.
        std::string name;
        if (at(Tok::Ident)) {
            name = resolve_alias(cur().text, here());
            take();
        } else if (eat(Tok::KwInt))       name = "int";
        else if (eat(Tok::KwBool))        name = "bool";
        else if (eat(Tok::KwVoid))        name = "void";
        else if (eat(Tok::KwF64))         name = "f64";
        else if (eat(Tok::KwF32))         name = "f32";
        else if (eat(Tok::KwFull))        name = "full";
        else if (eat(Tok::KwValt))        name = "valt";
        else if (eat(Tok::KwStr))         name = "str";
        else fail("expected a type (int / bool / f32 / f64 / full / valt / str / void)");

        if (name == "mpit")
            fail_at(start, "'mpit' is not a type; write 'valt' and use "
                           "$Core::mpit::* for the memory manager");
        // Pointer modifier: either written after the token (`int*`) or carried
        // by an alias (`$typename ptr = full*`).
        bool star = false;
        if (at(Tok::Star)) { take(); star = true; }
        while (!name.empty() && (name.back() == '*' || name.back() == '&')) {
            if (name.back() == '*') star = true;
            name.pop_back();
        }
        bool amp = eat(Tok::Amp);
        if (is_const_ref) *is_const_ref = is_const && amp;
        if (name == "tab_valt" && star) {
            last_type_name_.clear();
            return JType::TabValtPtr;    // holds a pool handle; '*' reads first slot
        }
        const JType base = builtin_by_name(name);
        last_type_name_.clear();
        if (star) {
            // Independent pointer type: C-style &x / *p, 64-bit address.
            // `valt*` may point into a pool block; other T* point at stack slots.
            last_type_name_ = (base == JType::Error) ? name : std::string(jtype_name(base));
            if (base == JType::Void && !allow_void)
                fail_at(start, "void is only a return type");
            return JType::Ptr;
        }
        if (base != JType::Error) {
            if (base == JType::Void && !allow_void)
                fail_at(start, "void is only a return type");
            return base;
        }
        last_type_name_ = name;
        return JType::Obj;
    }

    // A node remembers where it STARTED, so diagnostics point at the
    // construct, not at whichever token happened to fail last.
    static DiagPos here_of(const Token& t) { return DiagPos{t.line, t.col}; }
    DiagPos here() const { return here_of(cur()); }

    // -----------------------------------------------------------------------
    // Unified `~>` compound list + sp_logic object instantiation
    // -----------------------------------------------------------------------
    // Every `~>` receiver has the sp_logic attribute: it accepts arguments in
    // a compound `[...]` list whose concrete protocol is defined by @logic.
    // Items first live in a compiler-internal universal temporary (the
    // "compiler-side mpit"); materialise_sp_logic resolves them to direct
    // CALLs or image metadata and the temporary is optimised away.
    JComplexItem parse_complex_item() {
        const DiagPos l = here();
        JComplexItem it;
        it.line = l.line; it.col = l.col;
        if (at(Tok::StrLit)) {
            it.kind = JComplexItem::Kind::Str;
            it.text = take().text;
            return it;
        }
        if (at(Tok::LBrace)) {
            it.kind = JComplexItem::Kind::Brace;
            take();
            while (!at(Tok::RBrace) && !at(Tok::End)) {
                const std::string bname = expect(Tok::Ident, "binding name").text;
                if (eat(Tok::Colon))
                    it.binds.emplace_back(
                        bname, expect(Tok::Ident, "slot name").text);
                else
                    it.names.push_back(bname);
                if (eat(Tok::Assign)) {
                    std::string raw;
                    while (!at(Tok::Comma) && !at(Tok::RBrace) && !at(Tok::End))
                        raw += take().text;
                    it.names.push_back(bname + "=" + raw);
                }
                if (!eat(Tok::Comma)) break;
            }
            expect(Tok::RBrace, "'}' in compound list bindings");
            return it;
        }
        if (at(Tok::Lt)) {
            it.kind = JComplexItem::Kind::Angle;
            take();
            it.type = parse_type(false);
            if (it.type == JType::Obj) it.type_name = last_type_name_;
            expect(Tok::Gt, "'>' after the compound list type");
            return it;
        }
        if (at(Tok::Hash)) {
            // Design 09: `#` is compile-time only; runtime hook conditions in
            // `~>` lists now use `$ifdef` / `$if`.
            fail("'#' is reserved for compile-time directives; write "
                 "'$ifdef(...)' / '$if(...)' for a runtime condition");
        }
        if (at(Tok::Dollar) && p_ + 1 < t_.size() &&
            (t_[p_ + 1].text == "ifdef" || t_[p_ + 1].kind == Tok::KwIf)) {
            it.kind = JComplexItem::Kind::Cond;
            it.conds = parse_conds();
            return it;
        }
        if (at(Tok::Ident) && cur().text == "typename" &&
            peek().kind == Tok::Ident) {
            it.kind = JComplexItem::Kind::TypeParam;
            take();
            it.type_param = take().text;
            return it;
        }
        if (at(Tok::IntLit)) {
            it.kind = JComplexItem::Kind::Int;
            it.ival = take().ival;
            return it;
        }
        if (at(Tok::KwTrue) || at(Tok::KwFalse)) {
            it.kind = JComplexItem::Kind::Bool;
            it.bval = take().kind == Tok::KwTrue;
            return it;
        }
        if (at(Tok::LBracket)) {
            it.kind = JComplexItem::Kind::Nested;
            take();
            while (!at(Tok::RBracket) && !at(Tok::End)) {
                it.nested.push_back(parse_complex_item());
                if (!eat(Tok::Comma)) break;
            }
            expect(Tok::RBracket, "']' in nested compound list");
            return it;
        }
        // `tag(10)` (v0.1 contract) is a compile-time dispatch sequence.
        if (at(Tok::Ident) && cur().text == "tag" &&
            peek().kind == Tok::LParen) {
            take(); take();
            it.kind = JComplexItem::Kind::Int;
            it.text = "tag";
            it.ival = expect(Tok::IntLit, "seq in tag(...)").ival;
            expect(Tok::RParen, "')' in tag(...)");
            return it;
        }
        // Identifier / keyword / qualified `$Core::Object::member` name.
        it.kind = JComplexItem::Kind::Ident;
        if (eat(Tok::Dollar)) it.text = "$";
        it.text += take().text;
        while (at(Tok::Colon) && p_ + 1 < t_.size() &&
               t_[p_ + 1].kind == Tok::Colon) {
            take(); take();
            it.text += "::";
            if (at(Tok::Ident)) it.text += take().text;
        }
        return it;
    }

    JComplexList parse_complex_list() {
        const DiagPos l = here();
        expect(Tok::TildeArrow, "'~>' cross-segment argument list");
        expect(Tok::LBracket, "'[' after ~>");
        JComplexList out;
        out.line = l.line; out.col = l.col;
        while (!at(Tok::RBracket) && !at(Tok::End)) {
            out.items.push_back(parse_complex_item());
            if (!eat(Tok::Comma)) break;
        }
        expect(Tok::RBracket, "']' after ~> compound list");
        return out;
    }

    void materialise_sp_logic(JSpLogic::Owner owner, const std::string& name,
                              const JComplexList& list,
                              const std::string& op = "",
                              JType ty = JType::Error,
                              const std::string& ty_name = "",
                              const std::vector<JCond>& conds = {}) {
        JSpLogic sl;
        sl.owner = owner;
        sl.owner_name = name;
        sl.args = list;
        sl.line = list.line;
        sl.op = op;
        sl.logic_type = ty;
        sl.logic_type_name = ty_name;
        sl.conds = conds;
        sp_logics_.push_back(std::move(sl));
    }

    static JContract contract_from_complex(const JComplexList& list) {
        JContract c;
        for (const auto& it : list.items) {
            using K = JComplexItem::Kind;
            if (it.kind == K::Brace) {
                for (const auto& kv : it.binds) c.v2_binds.push_back(kv);
                for (const auto& n : it.names) {
                    if (n.find('=') == std::string::npos) c.bindings.push_back(n);
                }
                if (!c.v2_binds.empty() && c.v2_root.empty() &&
                    !c.ret_type.empty()) {
                    c.v2_root = c.ret_type;
                    c.ret_type.clear();
                }
            } else if (it.kind == K::Str) {
                c.v2_tag = it.text;
            } else if (it.kind == K::Int) {
                if (c.seq < 0) c.seq = it.ival;
            } else if (it.kind == K::Ident) {
                const std::string& s = it.text;
                if (s == "void" || s == "int" || s == "bool") {
                    c.ret_type = s;
                } else if (c.v2_root.empty() && !c.v2_binds.empty()) {
                    c.v2_root = s;
                } else {
                    c.ret_type = s;
                }
            }
        }
        return c;
    }

    static std::pair<std::string, JType> logic_from_complex(
        const JComplexList& list, std::string* type_name = nullptr) {
        std::string op;
        JType ty = JType::Error;
        if (type_name) type_name->clear();
        for (const auto& it : list.items) {
            using K = JComplexItem::Kind;
            if (it.kind == K::Str && op.empty()) op = it.text;
            else if (it.kind == K::Angle) {
                ty = it.type;
                if (type_name && it.type == JType::Obj) *type_name = it.type_name;
            } else if (it.kind == K::Ident) {
                const JType b = builtin_by_name(it.text);
                if (b != JType::Error) ty = b;
            }
        }
        return {op, ty};
    }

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

    // All `~>` forms now go through parse_complex_list(); these adapters
    // interpret the unified sp_logic argument list into the existing IR-facing
    // structs without changing any semantics.
    JContract parse_contract() {
        return contract_from_complex(parse_complex_list());
    }

    // `~> ["<op>", {params}, <type>]` (Logic示例.jms).
    std::pair<std::string, JType> parse_logic_contract(
        std::string* type_name = nullptr) {
        JComplexList list = parse_complex_list();
        eat(Tok::Semi);
        return logic_from_complex(list, type_name);
    }

    // `~> [$Core::SystemMainWindow::init_program, $ifdef(___windows___)]`
    struct HookParts {
        JHook hook;
        JComplexList list;
    };
    HookParts parse_hook(bool is_edit, size_t line) {
        JComplexList list = parse_complex_list();
        eat(Tok::Semi);
        HookParts hp;
        hp.hook.is_edit = is_edit;
        hp.hook.line = line;
        for (const auto& it : list.items) {
            if (it.kind == JComplexItem::Kind::Cond) hp.hook.conds = it.conds;
            else if (it.kind == JComplexItem::Kind::Ident) {
                const std::string& s = it.text;
                const bool dollar = !s.empty() && s[0] == '$';
                std::vector<std::string> parts;
                size_t at0 = dollar ? 1 : 0;
                while (at0 < s.size()) {
                    const size_t sep = s.find("::", at0);
                    if (sep == std::string::npos) {
                        parts.push_back(s.substr(at0));
                        break;
                    }
                    parts.push_back(s.substr(at0, sep - at0));
                    at0 = sep + 2;
                }
                if (parts.empty()) continue;
                std::string obj;
                size_t used = 0;
                if (dollar && parts.size() >= 2) {
                    obj = "$" + parts[0] + "::" + parts[1];
                    used = 2;
                } else {
                    obj = (dollar ? "$" : "") + parts[0];
                    used = 1;
                }
                hp.hook.object = obj;
                for (size_t i = used; i < parts.size(); ++i) {
                    if (!hp.hook.member.empty()) hp.hook.member += "::";
                    hp.hook.member += parts[i];
                }
            }
        }
        hp.list = list;
        return hp;
    }

    // `$ifdef(sym)` and `$if(sym >= n)`, joined by `&&`. `$` marks a RUNTIME
    // (JER) decision inside a `~>` compound list; `#` stays compile-time.
    std::vector<JCond> parse_conds() {
        std::vector<JCond> out;
        do {
            expect(Tok::Dollar, "'$' before a runtime condition");
            // `if` lexes as a keyword, `ifdef` as an identifier.
            if (!at(Tok::Ident) && !at(Tok::KwIf))
                fail("expected 'ifdef' or 'if' after '$'");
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
        pending_valt_ = false;
        std::vector<std::pair<std::string, std::string>> ann_args_buf;
        while (at(Tok::At) || at(Tok::Dollar)) {
            if (eat(Tok::Dollar)) continue;      // runtime marker: no IR effect
            take();                              // '@'
            // `valt` is a keyword type name but also the `@valt` annotation.
            if (!at(Tok::Ident) && !at(Tok::KwValt))
                fail("expected annotation name");
            const Token& ann = take();
            if (ann.text == "root") change = JChangeKind::Root;
            else if (ann.text == "change") change = JChangeKind::Change;
            else if (ann.text == "Lchange") change = JChangeKind::LChange;
            if (at(Tok::LParen)) {
                // Annotation arguments are parsed and preserved, not silently
                // discarded. `@main(priority = N)` is the only semantic one.
                const bool is_main = (ann.text == "main");
                take();  // '('
                if (!at(Tok::RParen)) {
                    for (;;) {
                        const Token key = expect(Tok::Ident, "annotation argument name");
                        expect(Tok::Assign, "'=' in annotation argument");
                        const Token val = cur();
                        if (val.kind != Tok::IntLit && val.kind != Tok::StrLit &&
                            val.kind != Tok::Ident && val.kind != Tok::KwTrue &&
                            val.kind != Tok::KwFalse)
                            fail("expected a literal in annotation argument '" + key.text + "'");
                        take();
                        if (is_main && key.text != "priority")
                            fail("unknown @main argument '" + key.text + "' (use priority = N)");
                        if (is_main && val.kind != Tok::IntLit)
                            fail("@main(priority = N) needs an integer");
                        if (is_main) entry_priority_ = static_cast<int>(val.ival);
                        ann_args_buf.emplace_back(ann.text, key.text + "=" + val.text);
                        if (!eat(Tok::Comma)) break;
                    }
                }
                expect(Tok::RParen, "')' after annotation arguments");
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
            // An unknown logic label is a hard error, not a silent warning.
            if (!known_label(ann.text) && !custom_labels_.count(ann.text))
                fail_at({ann.line, ann.col},
                        "unknown logic label '@" + ann.text +
                        "' (no built-in or $label-declared handler)");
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
            if (ann.text == "valt") pending_valt_ = true;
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
        f.ann_args = std::move(ann_args_buf);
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
                bool cref = false;
                JType pt = parse_type(false, &cref);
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
                jp.is_const_ref = cref;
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
        if (at(Tok::TildeArrow)) {                         // @Lchange form
            JComplexList list = parse_complex_list();
            materialise_sp_logic(JSpLogic::Owner::Change, f.name, list);
            pre = contract_from_complex(list);
        }
        f.body = parse_block();
        if (at(Tok::TildeArrow) && (pending_edit_ || pending_add_)) {
            // `~> [target, conditions]`: a pre-start patch, not a contract.
            HookParts hp = parse_hook(pending_edit_, line.line);
            f.has_hook = true;
            f.hook = std::move(hp.hook);
            hooks_.push_back(f.hook);
            materialise_sp_logic(JSpLogic::Owner::Hook,
                                 f.hook.object + "::" + f.hook.member,
                                 hp.list, "", JType::Error, "", f.hook.conds);
            pending_edit_ = false;
            pending_add_ = false;
        } else if (at(Tok::TildeArrow) && f.is_logic) {      // @logic binding
            JComplexList list = parse_complex_list();
            eat(Tok::Semi);
            std::string ty_name;
            auto lc = logic_from_complex(list, &ty_name);
            f.logic_op = lc.first;
            f.logic_type = lc.second;
            f.logic_type_name = ty_name;
            materialise_sp_logic(JSpLogic::Owner::Logic, f.name, list,
                                 f.logic_op, f.logic_type, f.logic_type_name);
        } else if (at(Tok::TildeArrow)) {                  // @root/@change form
            JComplexList list = parse_complex_list();
            materialise_sp_logic(JSpLogic::Owner::Change, f.name, list);
            JContract post = contract_from_complex(list);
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
        const auto         consts_save = consts_;
        const bool         logic_save = logic_ns_;
        expect(Tok::LBrace, "'{'");
        local_funcs_.emplace_back();          // block-local function scope
        std::vector<StmtPtr> body;
        while (!at(Tok::RBrace)) {
            if (at(Tok::End)) fail("unterminated block: missing '}'");
            if (auto s = parse_stmt()) body.push_back(std::move(s));
        }
        take();  // '}'
        local_funcs_.pop_back();
        current_ns_  = ns_save;
        ns_funcs_    = funcs_save;
        consts_      = consts_save;
        logic_ns_    = logic_save;
        return body;
    }

    // `x = expr` / `x += expr` (and friends): compound assignment is sugar
    // over `x = x <op> expr`, so it folds into the same IR at compile time.
    StmtPtr finish_assign(const Token& name, const Token& op, DiagPos line) {
        auto s = ms(StmtKind::Assign, line);
        s->name = name.text;
        if (op.kind == Tok::CompoundAssign) {
            ExprPtr lhs = mk(ExprKind::Var, line);
            lhs->name = name.text;
            const std::string binop = op.text.substr(0, op.text.size() - 1);
            s->expr = binary(binop.c_str(), std::move(lhs), parse_expr(), line);
        } else {
            s->expr = parse_expr();
        }
        return s;
    }

    // A for-clause slot may be an assignment (i = i + 1, i += 2) or a bare expression.
    StmtPtr parse_simple_stmt() {
        const DiagPos line = here();
        if (at(Tok::Ident) && (t_[p_ + 1].kind == Tok::Assign ||
                               t_[p_ + 1].kind == Tok::CompoundAssign)) {
            const Token name = take();
            const Token op = take();
            return finish_assign(name, op, line);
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
        // A function definition inside a block: emitted into the module with
        // a mangled name, visible only within this block (and its nested
        // blocks) under `current_ns_::name` or `name`.
        if (func_ahead()) {
            JFunc f = parse_func();
            const std::string visible =
                (!current_ns_.empty() &&
                 f.name.rfind(current_ns_ + "::", 0) == 0)
                    ? f.name
                    : (current_ns_.empty() ? f.name : current_ns_ + "::" + f.name);
            const std::string mangled = "__blk" +
                std::to_string(++block_func_seq_) + "$" + visible;
            f.name = mangled;
            if (module_) module_->funcs.push_back(std::move(f));
            local_funcs_.back()[visible] = mangled;
            return nullptr;
        }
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
                if (at(Tok::Ident) && peek().kind == Tok::Semi) {
                    s->type_name = take().text;
                } else if (at(Tok::KwInt) || at(Tok::KwBool) || at(Tok::KwF64) ||
                           at(Tok::KwF32) || at(Tok::KwFull) || at(Tok::KwValt) ||
                           at(Tok::KwStr)) {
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
                    s->type_name = jtype_name(b);
                } else {
                    // B1: `type t = list[0];` or `type t = other_type_var;`
                    s->expr = parse_expr();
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
        if (at(Tok::Ident) && (t_[p_ + 1].kind == Tok::Assign ||
                               t_[p_ + 1].kind == Tok::CompoundAssign)) {
            const Token n = take();
            const Token op = take();
            auto s = finish_assign(n, op, line);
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
        if (at(Tok::Minus) || at(Tok::Bang) || at(Tok::Amp)) {
            DiagPos l = here();
            Tok k = take().kind;
            auto e = mk(ExprKind::Unary, l);
            e->op = k == Tok::Minus ? "-" : (k == Tok::Bang ? "!" : "&");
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
        size_t expr_idx = 0;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i % 2 == 0) {                       // literal text segment
                ExprPtr seg = mk(ExprKind::StrLit, here_of(tok));
                seg->name = parts[i];
                if (!acc) { acc = std::move(seg); continue; }
                ExprPtr cat = mk(ExprKind::Binary, here_of(tok));
                cat->op = "$cat"; cat->a = std::move(acc); cat->b = std::move(seg);
                acc = std::move(cat);
            } else {                                // ${expr} source segment
                const DiagPos pos = expr_idx < tok.interp_pos.size()
                    ? DiagPos{tok.interp_pos[expr_idx].first,
                              tok.interp_pos[expr_idx].second}
                    : DiagPos{tok.line, 1};
                ++expr_idx;
                ExprPtr val = lex_and_parse_expr(parts[i], pos);
                ExprPtr fmt = mk(ExprKind::Binary, pos);
                fmt->op = "$fmt"; fmt->a = std::move(acc); fmt->b = std::move(val);
                acc = std::move(fmt);
            }
        }
        return acc ? std::move(acc) : mk(ExprKind::StrLit, here_of(tok));
    }

    // `${expr}` is parsed in the ENCLOSING lexical scope (consts, $typename
    // aliases, $namespace, using namespace logic) with real source positions.
    ExprPtr lex_and_parse_expr(const std::string& src, DiagPos pos) {
        auto toks = lex_jms(src);
        for (auto& t : toks) {
            if (t.line == 1) t.col += pos.col - 1;
            t.line += pos.line - 1;
        }
        Parser p(toks, features_);
        p.consts_ = consts_;
        p.alias_ = alias_;
        p.current_ns_ = current_ns_;
        p.ns_funcs_ = ns_funcs_;
        p.logic_ns_ = logic_ns_;
        p.in_template_ = in_template_;
        p.tparams_ = tparams_;
        p.custom_labels_ = custom_labels_;
        p.used_ = used_;
        if (p.at(Tok::End)) fail_at(pos, "empty ${} interpolation");
        ExprPtr e = p.parse_expr();
        used_ = p.used_;
        return e;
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
            if (at(Tok::PlusPlus)) {
                DiagPos pl = here();
                take();
                auto u = mk(ExprKind::Unary, pl);
                u->op = "post++";
                u->a = std::move(e);
                e = std::move(u);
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
            auto t = take();
            e->ival  = t.ival;                 // Q64.64 integer / high half
            e->ival2 = t.ival2;                // Q64.64 fraction / low half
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
                    const bool by_ref = eat(Tok::Amp);
                    const std::string cname = expect(Tok::Ident, "captured name").text;
                    lam->caps.push_back(by_ref ? ("&" + cname) : cname);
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
            bool implicit_logic = false;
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
                // operators first (C/C++ unqualified lookup); codegen falls
                // back to an ordinary function if no binding matches.
                implicit_logic = true;
                name = "logic::" + name;
            }
            // Block-local function definitions shadow the outer/namespace ones.
            if (at(Tok::LParen) || (at(Tok::LBracket) &&
                                    p_ + 3 < t_.size() &&
                                    t_[p_ + 1].kind == Tok::IntLit)) {
                std::string loc = resolve_local_func(name);
                if (loc.empty() && !current_ns_.empty())
                    loc = resolve_local_func(current_ns_ + "::" + name);
                if (!loc.empty()) {
                    name = loc;
                    implicit_logic = false;
                }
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
                e->implicit_logic_ns = implicit_logic;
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
                if (at(Tok::TildeArrow)) {
                    JComplexList list = parse_complex_list();
                    materialise_sp_logic(JSpLogic::Owner::New, e->name, list);
                    bool seen = false;
                    for (const auto& it : list.items) {
                        if (it.kind != JComplexItem::Kind::Ident) continue;
                        if (it.text == "nofrag") { e->new_frag = false; seen = true; }
                        else if (it.text == "frag") { e->new_frag = true; seen = true; }
                    }
                    if (!seen)
                        fail_at({list.line, list.col},
                                "allocation form must be 'frag' or 'nofrag'");
                }
                return e;
            }
            if (at(Tok::LParen)) {
                take();
                auto e = mk(ExprKind::Call, l);
                e->name = name;
                e->implicit_logic_ns = implicit_logic;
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
