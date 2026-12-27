#pragma once
// Stage 2 front end (whitepaper 13.2): a minimal .jms source language that
// compiles into the SAME Program model / .msrt v2 image as the .msa assembler.
// This is a deliberately small subset, NOT the full language specification
// (whitepaper 13.4 lists "JMS Language Specification" as still to be written).
#include <map>
#include "common/jms_core.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace jms {

// Public facade: parse -> type check -> IR generation. Throws JmsError.
// `file` is only used for diagnostics; the default keeps existing callers and
// tests working without a path.
struct JEnv;

// Which advanced subsystems this build allows. Default: all of them. Naming a
// feature that is switched off is a compile error, not a silent omission — a
// program must never discover at run time that a call it made is not there.
struct CompileOptions {
    uint32_t features = FEAT_ALL;
    bool     features_explicit = false;
};

// The exact bytes a `.ir` / `.msrt` file holds. Exposed so the bundle writer
// can put the SAME image into a folder or an archive without a temp file.
std::vector<uint8_t> build_image(const Program& p);
void write_msrt(const Program& p, const std::string& path);

Program compile_jms(const std::string& source,
                    const std::string& file = "<source>",
                    JEnv* env_out = nullptr,
                    std::string* class_out = nullptr,
                    bool library = false,
                    const CompileOptions* opts = nullptr);

// ---------------------------------------------------------------------------
// Tokens
// ---------------------------------------------------------------------------
enum class Tok : uint8_t {
    End, Ident, IntLit, F64Lit, F32Lit, FullLit,
    KwInt, KwBool, KwVoid, KwF64, KwF32, KwFull, KwValt, KwStr, KwTrue, KwFalse,
    Dot,                                         // `p.x`
    KwIf, KwElse, KwWhile, KwFor, KwBreak, KwContinue, KwReturn,
    LParen, RParen, LBrace, RBrace, LBracket, RBracket,
    Comma, Semi, Colon,
    Assign, CompoundAssign, Plus, Minus, Star, Slash, Percent,
    Lt, Gt, Le, Ge, Eq, Ne, Spaceship, Shl, Shr,
    AndAnd, OrOr, Bang, PlusPlus,
    At, Dollar, TildeArrow, StrLit, StrInterp,   // v0.1.0 符号篇 / change 篇
    Include,                                     // `$include <path>`
    Amp,                                         // `&` in `const T&` parameters
    Hash,                                        // `#ifdef(...)` / `#if(...)`
    Unknown,
};
struct Token {
    Tok         kind = Tok::End;
    std::string text;          // identifier / raw literal spelling
    int64_t     ival = 0;      // IntLit value / FullLit hi (integer part)
    int64_t     ival2 = 0;     // FullLit lo (Q64.64 fraction bits)
    // StrInterp: source (line, col) of each `${expr}` segment, for diagnostics.
    std::vector<std::pair<size_t, size_t>> interp_pos;
    size_t      line = 1;
    size_t      col  = 1;
};
std::vector<Token> lex_jms(const std::string& source);

// ---------------------------------------------------------------------------
// AST
// ---------------------------------------------------------------------------
// `Valt` is the VALUE TYPE: a handle to one pool block (an int64 slot array).
// It used to be spelled `mpit`, which was a category error -- `mpit` is the
// memory MANAGER ($Core::mpit), not the thing it hands out.
// pool block. It is FIRST CLASS — a declared type, not an int convention — so
// `alloc(n)` yields it, `p[i]` requires it, and arithmetic on it is rejected at
// compile time. Its 64-bit carriage is that entry address.
// `Param` is a template type parameter (`T` in `@templete ... [typename T]`).
// It exists only while a template body is being parsed; instantiation replaces
// it with a concrete type before code generation.
// `Obj` is a record handle; the class name travels in JParam::type_name /
// Stmt::type_name, the same slot a template parameter uses.
// `Type` is cit's outward type: a value that names a class or a builtin type.
// It is only good for `new t(...)` and `$Core::Cit::*` queries.
enum class JType : uint8_t { Int, Bool, Void, Error, Float, Float32, Full, Valt,
                             Str, Param, Obj, Type, Ptr, TabValtPtr };
const char* jtype_name(JType t);

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;
struct Stmt;                       // lambdas hold a body of statements
using StmtPtr = std::unique_ptr<Stmt>;
enum class ExprKind : uint8_t {
    IntLit, BoolLit, StrLit, StrInterp, F64Lit, F32Lit, FullLit,
    Var, Unary, Binary, Call, Index,
    New,        // `new Point(1, 2)` -- `a` = args
    Member,     // `p.x`              -- a = object, name = field
    MethodCall, // `p.move(3)`        -- a = object, name = method, args
    Lambda,     // `[x](int a) { ... }` -- caps, params, body (closure)
    ArrayLit    // `{1, 2, 3}` as an argument -- args = elements
};
struct JParam {
    JType type = JType::Int;
    std::string name;
    size_t line = 1;
    std::string type_name;   // `T` when type == Param
    // `type[] ts`: a COMPILE-TIME list of descriptors. It has no runtime
    // representation, so the function is specialised per call-site list.
    bool is_typelist = false;
    // `const T&` parameter: no copy for pool-backed types (str/valt/Obj),
    // read-only for scalars. `T&` without const stays a copy for now.
    bool is_const_ref = false;
};

struct Expr {
    ExprKind kind = ExprKind::IntLit;
    int64_t  ival = 0;
    int64_t  ival2 = 0;              // FullLit: Q64.64 fraction bits (lo)
    bool     bval = false;
    std::string name;                 // Var / Call / StrLit (decoded text)
    std::string op;                   // Unary / Binary
    ExprPtr a, b;                     // operands; Index: a=base, b=subscript
    // Lambda only: capture names, declared parameters, body statements. The
    // same source position always lifts to ONE hidden function; instances
    // differ only by the environment object passed at the call site.
    std::vector<std::string> caps;
    bool new_frag = true;             // New only: false => `~> [nofrag]`
    // New only: `new ts[2](...)` builds from descriptor 2 of the type list
    // `ts`. The index must be compile-time constant: there is no runtime
    // descriptor table, by design (docs/CIT.md 4.1).
    bool new_indexed = false;
    std::vector<JParam>      lparams;
    // Shared so that every occurrence of the same source position uses ONE
    // body -- the basis for "same code, one copy" (docs/CLOSURE.md 7.2).
    std::shared_ptr<std::vector<StmtPtr>> lbody;
    std::vector<ExprPtr> args;        // Call
    int64_t dispatch_seq = -1;        // f[tag(n)](...): Change dispatch index
    size_t  line = 1;                 // 1-based
    size_t  col  = 1;                 // 1-based, for diagnostics
    // Set on a bare call rewritten to `logic::name` by `using namespace logic`
    // (C/C++ unqualified lookup): falls back to an ordinary function when no
    // @logic binding matches. An explicitly written `logic::name` does not.
    bool    implicit_logic_ns = false;
};

struct Stmt;
using StmtPtr = std::unique_ptr<Stmt>;
enum class StmtKind : uint8_t {
    VarDecl, Assign, IndexAssign, Return, If, While, For, ForEach,
    Break, Continue, Block, ExprStmt,
    Cout,                                    // `cout << expr;` / `cout(expr);`
    Read,                                    // `int n << cin;` / `cin >> n;`
    Switch,                                  // `switch (x) { case v: {...}, else: {...} }`
    Try,                                     // `try { } catch (e) { again; / break; }`
    Again,                                   // `again;` inside a catch block
    MemberAssign,                            // `p.x = v;` (index = the Member)
    ChangeLoad                               // `$load(Root, "tag");` / `$unload(...)`
};
struct Stmt {
    StmtKind kind = StmtKind::ExprStmt;
    std::string name;                 // VarDecl / Assign / IndexAssign (base)
    JType    declared = JType::Int;   // VarDecl / function return type marker
    std::string type_name;            // `T` when Param, class name when Obj
    ExprPtr  expr;                    // init / value / cond / return value
    ExprPtr  index;                   // IndexAssign: subscript
    StmtPtr  update;                  // For: assignment or expression
    StmtPtr  init;                    // For: initialiser statement
    std::vector<StmtPtr> body;        // If-then / While body
    std::vector<StmtPtr> else_body;   // If-else
    bool     load_on = true;          // ChangeLoad: $load / $unload
    bool     wundo = false;           // Again: `again(wundo)` also undoes writes
    // `int[3] pos = {1,2,3};` -- fixed-length array with an initialiser list.
    // array_len == 0 means a plain scalar declaration.
    int64_t  array_len = 0;
    std::vector<ExprPtr> array_init;
    size_t   line = 1;                // 1-based
    size_t   col  = 1;                // 1-based, for diagnostics
};

// `~> [$Core::SystemMainWindow::init_program, $ifdef(___windows___)]`
// A hook is a *pre-start* patch: `@edit` shadows an existing member (same
// type required), `@add` attaches a new one. Unlike @change there is no
// dispatch table involved, so a hook is usable before the change system is up.
struct JCond {
    enum class Kind : uint8_t { Defined, Compare };
    Kind        kind = Kind::Defined;
    std::string sym;      // ___windows___
    std::string op;       // ">=", ">", "==", "<=", "<", "!="
    int64_t     value = 0;
};
struct JHook {
    bool                is_edit = true;   // @edit vs @add
    std::string         object;           // "$Core::SystemMainWindow"
    std::string         member;           // "init_program" (may be empty)
    std::vector<JCond>  conds;            // all must hold (&&)
    size_t              line = 1;
};

// ---------------------------------------------------------------------------
// `~>` compound list and sp_logic object instantiation
// ---------------------------------------------------------------------------
// `~>` is ONE operator: cross-segment argument passing to any receiver with
// the sp_logic attribute. The `[...]` after it is a COMPOUND LIST (not an
// array), able to carry heterogeneous typed items. During early compilation
// items live in a compiler-internal universal temporary ("compiler-side
// mpit"); the sp_logic instantiation step resolves them to concrete bindings
// and the compiler optimises them away into direct CALLs (or image metadata
// for libraries, whose extended .cls carries the sp_logic attributes so the
// consuming main code can compile against them).
struct JComplexItem {
    enum class Kind : uint8_t {
        Str, Brace, Angle, Ident, Int, Bool, Cond, TypeParam, Nested
    };
    Kind        kind = Kind::Ident;
    std::string text;            // Str / Ident (may include `::`)
    int64_t     ival = 0;        // Int
    bool        bval = false;    // Bool
    // Brace: `{a, b}` / `{x: amount}` / `{val = input[0]}`.
    std::vector<std::string> names;
    std::vector<std::pair<std::string, std::string>> binds;
    JType       type = JType::Error;      // Angle `<type>`
    std::string type_name;                // class name when type == Obj
    std::vector<JCond> conds;             // Cond `#ifdef(...) && ...`
    std::string type_param;               // TypeParam `typename T`
    std::vector<JComplexItem> nested;     // Nested `[...]`
    size_t      line = 1, col = 1;
};
struct JComplexList {
    std::vector<JComplexItem> items;
    size_t line = 1, col = 1;
};
// One sp_logic object instance produced by a `~>` list.
struct JSpLogic {
    enum class Owner : uint8_t {
        Logic, Change, Hook, Env, Template, New, Label
    };
    Owner         owner = Owner::Logic;
    std::string   owner_name;     // function / class / $label / expression
    JComplexList  args;           // the compound list as written
    // Resolved (optimised) binding, exported for libraries via .cls.
    std::string   op;             // @logic: "+", "++", "post++", "begin" ...
    JType         logic_type = JType::Error;
    std::string   logic_type_name;
    std::vector<JCond> conds;
    size_t        line = 1;
};

// v0.1.0 change 篇 / 符号篇: @root / @change / @Lchange plus the `~>`
// contract list. A seq inside tag(seq) is resolved to a dispatch index at
// compile time (global tag assignment is the loader's job, 4.6).
enum class JChangeKind : uint8_t { None, Root, Change, LChange };
struct JContract {
    std::string ret_type;                // declared return type token
    int64_t     seq = -1;                // tag(n); -1 = dynamic/implicit
    std::vector<std::string> bindings;   // {val = input[0]} -> val
    // change v2: `~> [Root, {param: slot, ...}, "tag"]`
    std::string v2_root;                 // empty when this is a v0.1 contract
    std::string v2_tag;
    std::vector<std::pair<std::string, std::string>> v2_binds;  // param <- slot
};
struct JFunc {
    JType       ret = JType::Int;
    std::string ret_type_name;          // class name when ret == Obj
    std::string name;
    std::vector<JParam> params;
    std::vector<StmtPtr> body;
    // A lifted lambda shares its body with every occurrence of the same source
    // position; `body` stays empty in that case (docs/CLOSURE.md 7.2).
    std::shared_ptr<std::vector<StmtPtr>> body_ref;
    // Captures read out of the hidden `__env` parameter, in this order:
    // `__env[0]` holds the function index, captures start at [1].
    std::vector<std::string> caps_from_env;
    // Declared/static type of each capture in the enclosing scope, so a
    // captured closure handle keeps its `valt` type (and remains callable).
    std::vector<JType>       caps_types;
    // True when the corresponding capture in caps_from_env is by reference
    // (`&x`): the env slot holds a stack pointer, not a value.
    std::vector<uint8_t>     caps_is_ref;
    JChangeKind change = JChangeKind::None;
    JContract   contract;
    // `@entry` marks an entry method; `@main(priority = N)` orders several of
    // them (symbol reference 3.2). Several functions may carry @entry: the
    // image records the highest-priority one and the runner can pick another.
    bool        is_entry = false;
    int         priority = 0;
    // Preserved annotation arguments, e.g. `("main", "priority=10")`.
    std::vector<std::pair<std::string, std::string>> ann_args;
    // `@logic` + `~> ["<op>", {params}, <type>]`: this function implements an
    // operator for a type. The compiler resolves `a op b` to a direct call.
    bool        is_logic = false;
    std::string logic_op;
    JType       logic_type = JType::Error;
    std::string logic_type_name;        // class name when logic_type == Obj
    // Template bookkeeping: `ret_name` is `T` when the return type is a
    // parameter, and `owner` names the template class this method came from.
    std::string ret_name;
    std::string owner;
    // Set when the function carries `~> [target, conditions]`.
    bool        has_hook = false;
    JHook       hook;
    size_t line = 1;
};
// A class is a record: fields laid out in one pool block, plus methods that
// receive the object handle as an implicit first argument (`this`).
struct JClassField {
    JType       type = JType::Int;
    std::string name;
    size_t      line = 1;
    // Class name for an `Obj` field (`Point p;` inside a class). Without it a
    // `.cls` description could not say WHAT the field holds, only that it
    // holds "an object".
    std::string type_name;
};
// `@root::change` object: slots are the change's parameters, `@main` is the
// dispatcher whose return type is what a child change must return.
struct JRootChange {
    std::string              name;
    std::string              main_name;      // the @main method's name
    JType                    ret = JType::Void;   // what a child change must return
    std::vector<std::string> slot_names;     // field order (= slot order)
    size_t                   line = 1;
};

// `@change ... ~> [Root, {param: slot}, "tag"]`: one implementation.
struct JChangeImpl {
    std::string root;      // the root object it belongs to
    std::string tag;       // may be empty (the only one, or the default)
    std::vector<std::pair<std::string, std::string>> binds;  // param <- slot
    JFunc       func;
    size_t      line = 1;
};

// `$load(Root, "tag")` / `$unload(Root, "tag")`.
struct JChangeLoad {
    std::string root;
    std::string tag;
    bool        on = true;
    size_t      line = 1;
};

struct JClass {
    std::string              name;
    std::vector<JClassField> fields;
    std::vector<JFunc>       methods;
    // Preserved annotation arguments, e.g. `("main", "priority=10")`.
    std::vector<std::pair<std::string, std::string>> ann_args;
    // All classes are implicitly `@valt` (this = logical valt handle);
    // `@valt class` states this explicitly as a declaration container.
    bool                     valt_container = false;
};

// Whitepaper 10.1 `#useFFI`: ABI identifier + OPTIONAL library path. These
// directives are compile-time facts and are written into the .msrt declaration
// tables; symbol addresses are still resolved at load time (INV-2 / 10.2).
struct JAbiUse  { std::string abi; std::string lib; };
struct JFfiSym  { uint32_t abi_index = 0; std::string name; std::string signature; };
struct JField   { uint32_t abi_index = 0; std::string name;
                  uint32_t offset = 0, width = 0; uint8_t type = FFI_I64; };
struct JStructField { std::string name; uint32_t offset = 0; uint8_t type = FFI_I64; };
struct JStruct  { uint32_t abi_index = 0; std::string name;
                  uint32_t size = 0, align = 1; std::vector<JStructField> fields; };
struct JCallback { uint32_t abi_index = 0; std::string name;
                   std::string signature; std::string target; };
struct JExtern  { uint32_t abi_index = 0; std::string name; std::string signature; };
struct JDecls {
    std::vector<JAbiUse>   abis;
    std::vector<JFfiSym>   syms;
    std::vector<JField>    fields;
    std::vector<JStruct>   structs;
    std::vector<JCallback> callbacks;
    std::vector<JExtern>   externs;
};
// The environment list an entry class carries: `} ~> [null];` means "all
// defaults", which the language doc spells [true, "UTF-8", null] -- input and
// output allowed, UTF-8, and no converter for main's return value.
struct JEnv {
    bool        allow_io = true;
    std::string encoding = "UTF-8";
    std::string converter;
    bool        explicit_spec = false;
};

// `@templete class N { ... } ~> [typename T];`: the methods are kept aside,
// not compiled until a call site fixes T.
struct JTemplate {
    std::string         name;
    std::vector<std::string> params;
    // Fields make a template usable as a CONTAINER: `mpit data; int n;`.
    // Their types must be concrete (a field of type `T` would need a separate
    // class per binding, which is a later step).
    std::vector<JClassField> fields;
    std::vector<JFunc>  funcs;
    // `@instantiate(int, str)`: a flat list of type names, grouped by the
    // template's parameter count (1 param -> one binding per name; 2 params ->
    // one binding per pair). A library must list what it ships.
    std::vector<std::string> pre_types;
};

// `@label` on a class: the library that declared the label receives this.
struct JMetaEntry {
    std::string label;
    std::string class_name;
    std::string fields_desc;      // "id:int,name:str"
    size_t      line = 1;
};

struct JModule {
    std::vector<JFunc> funcs;    // Symbols pulled in by `$import <lib.msrt>`: signature only, index is a
    // virtual one a linker will replace.
    std::vector<ImportDecl> imports;
    std::vector<JTemplate> templates;
    // A library has no entry point at all: `main` is optional in this mode.
    bool                library_mode = false;
    std::vector<JClass> classes;
    std::vector<JRootChange> change_roots;
    std::vector<JChangeImpl> change_impls;
    std::vector<JChangeLoad> change_loads;
    // `$label name ~> [handler];` -- a label a library owns.
    std::map<std::string, std::string> label_handlers;
    std::vector<JMetaEntry>            meta_entries;
    std::vector<JHook>  hooks;        // collected from @edit / @add
    std::vector<JSpLogic> sp_logics;  // sp_logic object instances (all ~>)
    JDecls decls;
    JEnv   env;
    std::string class_name;      // entry class, if the program uses one
    // `@templete class ... ~> [typename T];` parses, but instantiation is not
    // implemented: the compiler refuses rather than silently ignoring T.
    std::string template_class;
    // Feature gates: `features_allowed` comes from the build, `features_used`
    // is accumulated as constructs appear and ends up in the image.
    uint32_t    features_allowed = FEAT_ALL;
    uint32_t    features_used = 0;
};

JModule parse_jms(const std::vector<Token>& toks, uint32_t features = FEAT_ALL);

// Strips '#' directives into `out` and returns source with those spans
// blanked out (newlines kept, so diagnostics keep their original line).
std::string strip_jms_directives(const std::string& source, JDecls& out);

} // namespace jms
