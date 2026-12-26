#include "lsp/lsp_layer.h"

#include "jdk/diag.h"
#include "jdk/jms_lang.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace jms {
namespace lsp {
namespace {

struct Decl {
    SymKind     kind = SymKind::Var;
    std::string name;
    std::string detail;
    std::string parent;
    size_t      line = 1;
    size_t      col = 1;
};

bool is_type_kw(Tok k) {
    switch (k) {
        case Tok::KwInt: case Tok::KwBool: case Tok::KwVoid:
        case Tok::KwF64: case Tok::KwF32: case Tok::KwFull:
        case Tok::KwValt: case Tok::KwStr:
            return true;
        default: return false;
    }
}

bool is_keyword(Tok k) {
    if (is_type_kw(k)) return true;
    switch (k) {
        case Tok::KwTrue: case Tok::KwFalse:
        case Tok::KwIf: case Tok::KwElse: case Tok::KwWhile:
        case Tok::KwFor: case Tok::KwBreak: case Tok::KwContinue:
        case Tok::KwReturn:
            return true;
        default: return false;
    }
}

bool is_operator(Tok k) {
    switch (k) {
        case Tok::Assign: case Tok::Plus: case Tok::Minus: case Tok::Star:
        case Tok::Slash: case Tok::Percent: case Tok::Lt: case Tok::Gt:
        case Tok::Le: case Tok::Ge: case Tok::Eq: case Tok::Ne:
        case Tok::Spaceship: case Tok::Shl: case Tok::Shr:
        case Tok::AndAnd: case Tok::OrOr: case Tok::Bang:
        case Tok::PlusPlus: case Tok::TildeArrow: case Tok::Dot:
            return true;
        default: return false;
    }
}

std::string param_list(const std::vector<JParam>& ps) {
    std::string s;
    for (size_t i = 0; i < ps.size(); ++i) {
        if (i) s += ", ";
        s += std::string(jtype_name(ps[i].type)) + " " + ps[i].name;
    }
    return s;
}

std::string func_detail(const JFunc& f) {
    return std::string(jtype_name(f.ret)) + " " + f.name + "(" +
           param_list(f.params) + ")";
}

// Parse "<file>:<line>:<col>: error[EXXXX]: <message>" produced by diag_format.
Diagnostic parse_diag(const std::string& text) {
    Diagnostic d;
    d.severity = 1;
    const std::string marker = ": error[";
    const size_t m = text.find(marker);
    if (m == std::string::npos) {
        d.code = 0xFFFF;
        d.message = 0; // filled by caller
        return d;
    }
    const size_t cb = text.find(']', m + marker.size());
    const std::string code = cb == std::string::npos
                                 ? text.substr(m + marker.size())
                                 : text.substr(m + marker.size(), cb - m - marker.size());
    const std::string msg = cb == std::string::npos
                                ? std::string()
                                : (cb + 1 < text.size() && text[cb + 1] == ' '
                                       ? text.substr(cb + 2)
                                       : text.substr(cb + 1));
    // Walk backwards from ": error[" to find <line>:<col>.
    size_t c2 = m;
    while (c2 > 0 && text[c2 - 1] != ':') --c2;
    size_t c1 = c2 > 1 ? c2 - 1 : 0;
    while (c1 > 0 && text[c1 - 1] != ':') --c1;
    auto num = [&](size_t a, size_t b) {
        while (a < b && (text[a] == ' ' || text[a] == ':')) ++a;
        return static_cast<uint32_t>(a < b ? std::strtoul(text.substr(a, b - a).c_str(), nullptr, 10) : 1);
    };
    d.line = std::max<uint32_t>(1, num(c1, c2 - 1));
    d.col = std::max<uint32_t>(1, num(c2, m));
    d.end_col = d.col + 1;
    d.code = 0xFFFF; // caller interns code
    return d;
}

const std::vector<std::string>& keywords() {
    static const std::vector<std::string> k = {
        "int", "bool", "void", "double", "f64", "float", "f32", "full",
        "valt", "str", "true", "false", "if", "else", "while", "for",
        "break", "continue", "return", "new", "class", "@entry", "@main",
        "@root::change", "@change", "@Lchange", "@logic", "@templete",
        "$load", "$unload", "$include", "$import", "$Core"
    };
    return k;
}

const std::vector<std::string>& builtins() {
    static const std::vector<std::string> b = {
        "alloc", "cout", "cin", "to_int", "to_f64", "to_str", "size", "run_change"
    };
    return b;
}

} // namespace

bool analyze_jms_source(const std::string& source, const std::string& path,
                        ShortFile& out, AnalyzeOptions opts, std::string* error) {
    ShortFile sf;
    sf.source_path = path;
    sf.source_hash = fnv1a(source);

    std::vector<Token> toks;
    std::vector<Decl> decls;
    JModule mod;
    bool parsed = false;

    try {
        diag_set_source(path, source);
        toks = lex_jms(source);
        mod = parse_jms(toks);
        parsed = true;
    } catch (const JmsError& e) {
        Diagnostic d = parse_diag(e.what());
        const std::string msg = e.what();
        d.message = sf.intern(msg);
        d.code = d.code == 0xFFFF ? sf.intern("E0002")
                                  : sf.intern(msg.substr(msg.find(": error[") + 8, 5));
        sf.diagnostics.push_back(d);
    } catch (const std::exception& e) {
        Diagnostic d;
        d.severity = 1;
        d.line = 1; d.col = 1; d.end_col = 2;
        d.code = sf.intern("E0002");
        d.message = sf.intern(e.what());
        sf.diagnostics.push_back(d);
    }

    // Full compile diagnostics: catches undefined names, type errors, C=8
    // budget, missing entry, etc. -- the same errors `jms build` reports.
    if (opts.compile_diagnostics && parsed) {
        try {
            (void)compile_jms(source, path);
        } catch (const JmsError& e) {
            const std::string msg = e.what();
            Diagnostic d = parse_diag(msg);
            d.message = sf.intern(msg);
            d.code = d.code == 0xFFFF
                         ? sf.intern("E0701")
                         : sf.intern(msg.substr(msg.find(": error[") + 8, 5));
            sf.diagnostics.push_back(d);
        } catch (const std::exception& e) {
            Diagnostic d;
            d.severity = 1;
            d.line = 1; d.col = 1; d.end_col = 2;
            d.code = sf.intern("E0701");
            d.message = sf.intern(e.what());
            sf.diagnostics.push_back(d);
        }
    }

    std::unordered_set<std::string> type_names;
    if (parsed) {
        for (const auto& f : mod.funcs) {
            decls.push_back({SymKind::Function, f.name, func_detail(f), "", f.line, 1});
            for (const auto& p : f.params)
                decls.push_back({SymKind::Param, p.name,
                                 std::string(jtype_name(p.type)) + " " + p.name,
                                 f.name, p.line, 1});
        }
        for (const auto& c : mod.classes) {
            type_names.insert(c.name);
            size_t cline = 1;
            for (const auto& t : toks)
                if (t.text == "class" && t.line <= 100000) { cline = t.line; break; }
            decls.push_back({SymKind::Class, c.name, "class " + c.name, "", cline, 1});
            for (const auto& fld : c.fields)
                decls.push_back({SymKind::Field, fld.name,
                                 std::string(jtype_name(fld.type)) + " " + fld.name,
                                 c.name, fld.line, 1});
            for (const auto& m : c.methods) {
                decls.push_back({SymKind::Function, m.name, func_detail(m), c.name, m.line, 1});
                for (const auto& p : m.params)
                    decls.push_back({SymKind::Param, p.name,
                                     std::string(jtype_name(p.type)) + " " + p.name,
                                     m.name, p.line, 1});
            }
        }
        for (const auto& r : mod.change_roots) {
            type_names.insert(r.name);
            decls.push_back({SymKind::ChangeRoot, r.name,
                             "@root::change " + r.name, "", r.line, 1});
        }
        for (const auto& ci : mod.change_impls) {
            decls.push_back({SymKind::ChangeImpl, ci.func.name,
                             "@change " + func_detail(ci.func) + " ~> [" +
                                 ci.root + ", \"" + ci.tag + "\"]",
                             ci.root, ci.line, 1});
        }
        for (const auto& t : mod.templates) type_names.insert(t.name);
    }

    // Linear token pass: refine declaration columns, discover local variables,
    // collect occurrences, scopes and semantic tokens.
    std::unordered_map<std::string, std::vector<uint16_t>> by_name;
    auto add_decl = [&](const Decl& d) {
        if (d.name.empty()) return;
        Symbol s;
        s.kind = d.kind;
        s.name = sf.intern(d.name);
        s.detail = sf.intern(d.detail);
        s.parent = 0xFFFF;
        if (!d.parent.empty()) {
            auto it = by_name.find(d.parent);
            if (it != by_name.end() && !it->second.empty())
                s.parent = it->second.front();
        }
        s.line = static_cast<uint32_t>(d.line ? d.line : 1);
        s.col = static_cast<uint32_t>(d.col ? d.col : 1);
        s.end_line = s.line;
        s.end_col = s.col + static_cast<uint32_t>(d.name.size());
        const uint16_t idx = static_cast<uint16_t>(sf.symbols.size());
        sf.symbols.push_back(s);
        by_name[d.name].push_back(idx);
    };

    // First add all authoritative declarations in declaration order.
    for (const auto& d : decls) add_decl(d);

    // Refine definition columns from the token stream (definitions keep their
    // AST line; prefer the token on that exact line).
    for (auto& s : sf.symbols) {
        const std::string name = sf.str(s.name);
        if (name.empty()) continue;
        bool is_def_line = false;
        for (const auto& t : toks) {
            if (t.text == name && t.line == s.line) {
                s.col = static_cast<uint32_t>(t.col);
                s.end_col = s.col + static_cast<uint32_t>(name.size());
                is_def_line = true;
                break;
            }
        }
        if (!is_def_line) {
            // Fall back to first occurrence on any line.
            for (const auto& t : toks) {
                if (t.text != name) continue;
                s.line = static_cast<uint32_t>(t.line);
                s.end_line = s.line;
                s.col = static_cast<uint32_t>(t.col);
                s.end_col = s.col + static_cast<uint32_t>(name.size());
                break;
            }
        }
        s.end_line = s.line;
    }

    // Discover local variable declarations: `<type> <ident>` where the ident
    // has no authoritative declaration yet.
    for (size_t i = 0; i + 1 < toks.size(); ++i) {
        const auto& t = toks[i];
        const auto& n = toks[i + 1];
        if (n.kind != Tok::Ident) continue;
        bool typed = is_type_kw(t.kind) ||
                     (t.kind == Tok::Ident && type_names.count(t.text));
        if (!typed) continue;
        if (by_name.count(n.text)) continue;
        // Do not mistake `<type> <func>(` for a variable.
        if (i + 2 < toks.size() && toks[i + 2].kind == Tok::LParen) continue;
        Decl d{SymKind::Var, n.text, t.text + " " + n.text, "", n.line, n.col};
        add_decl(d);
        if (sf.symbols.size() >= 0xFF00) break;
    }

    // Keywords and builtins are completion-only symbols (kind >= 8).
    for (const auto& k : keywords())
        add_decl({SymKind::Keyword, k, k, "", 0, 1});
    for (const auto& b : builtins())
        add_decl({SymKind::Builtin, b, b + "(...)", "", 0, 1});

    // Occurrences + semantic tokens (deltaLine relative to previous token,
    // 0-based for the first token as required by LSP semanticTokens/full).
    uint32_t prev_tok_line = 1;
    for (size_t i = 0; i < toks.size(); ++i) {
        const auto& t = toks[i];
        const std::string text = t.text;
        if (text.empty()) continue;
        const uint32_t col = static_cast<uint32_t>(t.col);
        const uint32_t len = static_cast<uint32_t>(text.size());
        uint8_t stype = 6;
        if (is_keyword(t.kind)) stype = 1;
        else if (t.kind == Tok::IntLit || t.kind == Tok::F64Lit ||
                 t.kind == Tok::F32Lit || t.kind == Tok::FullLit) stype = 2;
        else if (t.kind == Tok::StrLit || t.kind == Tok::StrInterp) stype = 3;
        else if (t.kind == Tok::At || t.kind == Tok::Dollar || t.kind == Tok::Hash)
            stype = 8;
        else if (is_operator(t.kind)) stype = 7;
        else if (t.kind == Tok::Ident) {
            const bool call = i + 1 < toks.size() && toks[i + 1].kind == Tok::LParen;
            if (type_names.count(text) && !call) stype = 5;
            else if (call || by_name.count(text)) {
                auto it = by_name.find(text);
                if (it != by_name.end()) {
                    const auto& syms = it->second;
                    uint8_t k = static_cast<uint8_t>(sf.symbols[syms.front()].kind);
                    if (k == 1 || k == 7 || k == 9) stype = 4;
                    else if (k == 2 || k == 6) stype = 5;
                } else stype = 4;
            }
        }
        SemToken st;
        st.col = static_cast<uint16_t>(std::min<uint32_t>(col, 0xFFFF));
        st.length = static_cast<uint16_t>(std::min<uint32_t>(len, 0xFFFF));
        st.type = stype;
        st.mods = 0;
        st.line_delta = t.line >= prev_tok_line
                            ? static_cast<uint32_t>(t.line - prev_tok_line) : 0;
        prev_tok_line = static_cast<uint32_t>(t.line);
        sf.tokens.push_back(st);

        if (t.kind != Tok::Ident) continue;
        Occurrence o;
        o.name = sf.intern(text);
        o.symbol = 0xFFFF;
        o.line = static_cast<uint32_t>(t.line);
        o.col = col;
        o.end_col = col + len;
        auto it = by_name.find(text);
        if (it != by_name.end()) {
            uint16_t best = it->second.front();
            uint32_t best_dist = 0xFFFFFFFFu;
            for (uint16_t idx : it->second) {
                const auto& s = sf.symbols[idx];
                const uint32_t dist = s.line >= o.line ? s.line - o.line
                                                       : o.line - s.line;
                if (dist < best_dist) { best_dist = dist; best = idx; }
            }
            o.symbol = best;
            const auto& s = sf.symbols[best];
            o.kind = (o.line == s.line && o.col == s.col) ? 1
                     : (i + 1 < toks.size() && toks[i + 1].kind == Tok::LParen)
                           ? 3 : 2;
        } else {
            o.kind = 2;
        }
        sf.occurrences.push_back(o);
        if (sf.occurrences.size() >= 0xFF00) break;
    }
    // Scopes from brace nesting.
    struct Frame { uint32_t line, col; std::string name; };
    std::vector<Frame> stack;
    std::string pending_name;
    for (const auto& t : toks) {
        if (t.kind == Tok::LBrace) {
            stack.push_back({static_cast<uint32_t>(t.line),
                             static_cast<uint32_t>(t.col), pending_name});
            pending_name.clear();
        } else if (t.kind == Tok::RBrace && !stack.empty()) {
            Frame f = stack.back();
            stack.pop_back();
            Scope s;
            s.name = sf.intern(f.name);
            s.start_line = f.line; s.start_col = f.col;
            s.end_line = static_cast<uint32_t>(t.line);
            s.end_col = static_cast<uint32_t>(t.col) + 1;
            sf.scopes.push_back(s);
        } else if (t.kind == Tok::Ident && pending_name.empty() && !stack.empty()) {
            if (by_name.count(t.text))
                pending_name = t.text;
        }
    }

    sf.compute_record_count();
    out = std::move(sf);
    if (error) error->clear();
    return true;
}

bool build_short_file(const std::string& source_path, const std::string& out_path,
                      AnalyzeOptions opts, std::string* error) {
    std::ifstream in(source_path, std::ios::binary);
    if (!in) {
        if (error) *error = "cannot open: " + source_path;
        return false;
    }
    const std::string source((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
    ShortFile sf;
    if (!analyze_jms_source(source, source_path, sf, opts, error))
        return false;
    const auto bytes = serialize_short(sf);
    std::ofstream out(out_path, std::ios::binary);
    if (!out) {
        if (error) *error = "cannot write: " + out_path;
        return false;
    }
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    return out.good();
}

} // namespace lsp
} // namespace jms
