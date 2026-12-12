#include "jdk/jms_lang.h"

#include "jdk/diag.h"

#include <cctype>
#include <cstring>
#include <regex>
#include <sstream>
#include <unordered_map>

namespace jms {
namespace {

const std::unordered_map<std::string, Tok>& keywords() {
    static const std::unordered_map<std::string, Tok> kw = {
        {"int", Tok::KwInt},       {"bool", Tok::KwBool},
        {"void", Tok::KwVoid},
        // `double`/`f64` are the same 64-bit type; `float`/`f32` the 32-bit one.
        {"double", Tok::KwF64},    {"f64", Tok::KwF64},
        {"float", Tok::KwF32},     {"f32", Tok::KwF32},
        {"full", Tok::KwFull},
        {"mpit", Tok::KwMpit},
        {"str", Tok::KwStr},
        {"str", Tok::KwStr},
        {"true", Tok::KwTrue},
        {"false", Tok::KwFalse},   {"if", Tok::KwIf},
        {"else", Tok::KwElse},     {"while", Tok::KwWhile},
        {"for", Tok::KwFor},       {"break", Tok::KwBreak},
        {"continue", Tok::KwContinue},
        {"return", Tok::KwReturn},
    };
    return kw;
}

bool ident_start(char c) {
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}
bool ident_cont(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

} // namespace

const char* jtype_name(JType t) {
    switch (t) {
        case JType::Int:   return "int";
        case JType::Bool:  return "bool";
        case JType::Void:  return "void";
        case JType::Float: return "f64";
        case JType::Float32: return "f32";
        case JType::Full:  return "full";
        case JType::Mpit:  return "mpit";
        case JType::Str:   return "str";
        case JType::Type:  return "type";
        case JType::Obj:   return "object";
        default:           return "<error>";
    }
}

std::vector<Token> lex_jms(const std::string& src) {
    std::vector<Token> out;
    size_t i = 0, line = 1, col = 1;
    auto push = [&](Tok k, const std::string& text, size_t l, size_t c,
                    int64_t v = 0) {
        Token t;
        t.kind = k; t.text = text; t.ival = v; t.line = l; t.col = c;
        out.push_back(std::move(t));
    };
    auto bump = [&](size_t n) {
        for (size_t k = 0; k < n && i < src.size(); ++k, ++i) {
            if (src[i] == '\n') { ++line; col = 1; }
            else ++col;
        }
    };

    while (i < src.size()) {
        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { bump(1); continue; }

        // Comments: // to end of line, /* ... */ (no nesting).
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '/') {
            while (i < src.size() && src[i] != '\n') bump(1);
            continue;
        }
        if (c == '/' && i + 1 < src.size() && src[i + 1] == '*') {
            size_t l = line, cc = col;
            bump(2);
            bool closed = false;
            while (i < src.size()) {
                if (src[i] == '*' && i + 1 < src.size() && src[i + 1] == '/') {
                    bump(2); closed = true; break;
                }
                bump(1);
            }
            if (!closed)
                diag_throw(DiagPos{l, cc}, ec::kLex, "unterminated block comment");
            (void)cc;
            continue;
        }

        // 符号篇 5: backquoted string literal with \ escapes and ${}
        // interpolation. Encoding: alternating TEXT <sep> EXPR <sep> TEXT ...
        // where <sep> is 0x1f; the parser splits and folds with STR_APPEND.
        // `"..."` is the second string delimiter: the symbol docs write logic
        // bindings as `~> [">", {a, b}, <str>]`, so a quoted operator name must
        // lex. It is a plain string (no ${} interpolation).
        // `L"..."` / `u"..."`: there is no wide string type. Silently dropping
        // the prefix (the old behaviour) made the syntax promise an encoding it
        // did not deliver, so it is refused instead. Use UTF-8 bytes and
        // remember `len` counts BYTES.
        if ((c == 'L' || c == 'u' || c == 'U') && i + 1 < src.size() &&
            (src[i + 1] == '"' || src[i + 1] == '`')) {
            diag_throw(DiagPos{line, col}, ec::kLex,
                       "wide/u-prefixed strings are not supported; use UTF-8 "
                       "and note that len counts bytes");
        }
        if (c == '"') {
            const size_t sl = line, sc = col;
            bump(1);
            std::string plain;
            bool closed = false;
            while (i < src.size()) {
                if (src[i] == '"') { bump(1); closed = true; break; }
                if (src[i] == '\\' && i + 1 < src.size()) {
                    const char n = src[i + 1];
                    plain += (n == 'n') ? '\n' : (n == 't') ? '\t' : n;
                    bump(2);
                    continue;
                }
                plain += src[i];
                bump(1);
            }
            if (!closed)
                diag_throw(DiagPos{sl, sc}, ec::kLex,
                           "unterminated string literal");
            push(Tok::StrLit, plain, sl, sc);
            continue;
        }
        if (c == '`') {
            const size_t sl = line, sc = col;
            bump(1);
            std::string enc;
            bool closed = false;
            while (i < src.size()) {
                if (src[i] == '`') { bump(1); closed = true; break; }
                if (src[i] == '$' && i + 1 < src.size() && src[i + 1] == '{') {
                    bump(2);
                    enc += '\x1f';
                    size_t depth = 1;
                    while (i < src.size() && depth > 0) {
                        if (src[i] == '{') ++depth;
                        else if (src[i] == '}') { --depth; if (!depth) break; }
                        enc += src[i];
                        bump(1);
                    }
                    if (depth != 0)
                        diag_throw(DiagPos{line, col}, ec::kLex,
                                   "unterminated ${} in string");
                    bump(1);                 // consume '}'
                    enc += '\x1f';
                    continue;
                }
                if (src[i] == '\\' && i + 1 < src.size()) {
                    const char n = src[i + 1];
                    enc += (n == 'n') ? '\n' : (n == 't') ? '\t' : n;
                    bump(2);
                    continue;
                }
                enc += src[i];
                bump(1);
            }
            if (!closed)
                diag_throw(DiagPos{sl, sc}, ec::kLex,
                           "unterminated string literal");
            // A plain string has no 0x1f; interpolation always introduces it.
            push(enc.find('\x1f') == std::string::npos ? Tok::StrLit
                                                       : Tok::StrInterp,
                 enc, sl, sc);
            continue;
        }

        size_t l = line, cc = col;
        if (ident_start(c)) {
            size_t b = i;
            while (i < src.size() && ident_cont(src[i])) bump(1);
            std::string s = src.substr(b, i - b);
            auto it = keywords().find(s);
            push(it == keywords().end() ? Tok::Ident : it->second, s, l, cc);
            continue;
        }
        if (std::isdigit(static_cast<unsigned char>(c))) {
            size_t b = i;
            while (i < src.size() &&
                   (std::isalnum(static_cast<unsigned char>(src[i])))) bump(1);
            // f64 literal: digits '.' digits, optionally an exponent. The VM
            // carries the IEEE-754 bit pattern in an int64 register.
            if (i < src.size() && src[i] == '.' && i + 1 < src.size() &&
                std::isdigit(static_cast<unsigned char>(src[i + 1]))) {
                bump(1);
                while (i < src.size() &&
                       std::isdigit(static_cast<unsigned char>(src[i]))) bump(1);
                if (i < src.size() && (src[i] == 'e' || src[i] == 'E')) {
                    size_t e = i + 1;
                    if (e < src.size() && (src[e] == '+' || src[e] == '-')) ++e;
                    if (e < src.size() &&
                        std::isdigit(static_cast<unsigned char>(src[e]))) {
                        bump(1);
                        while (i < src.size() &&
                               std::isdigit(static_cast<unsigned char>(src[i]))) bump(1);
                    }
                }
                std::string fs = src.substr(b, i - b);
                Tok kind = Tok::F64Lit;
                if (src.compare(i, 4, "full") == 0 &&
                    (i + 4 >= src.size() ||
                     !std::isalnum(static_cast<unsigned char>(src[i + 4])))) {
                    bump(4);
                    kind = Tok::FullLit;
                } else if ((src[i] == 'f' || src[i] == 'F') &&
                           (i + 1 >= src.size() ||
                            !ident_cont(src[i + 1]))) {
                    // `1.5f` is a single-precision literal: binary32 bits, so
                    // the rounding of f32 is visible at the language level.
                    bump(1);
                    kind = Tok::F32Lit;
                }
                double d = 0.0;
                try { d = std::stod(fs); }
                catch (...) {
                    diag_throw(DiagPos{l, cc}, ec::kLex,
                               "malformed numeric literal '" + fs + "'");
                }
                int64_t bits = 0;
                if (kind == Tok::F32Lit) {
                    const float f = static_cast<float>(d);
                    uint32_t b32 = 0;
                    std::memcpy(&b32, &f, sizeof(b32));
                    bits = static_cast<int64_t>(b32);     // zero-extended
                } else {
                    std::memcpy(&bits, &d, sizeof(bits));
                }
                push(kind, fs, l, cc, bits);
                continue;
            }
            std::string s = src.substr(b, i - b);
            int base = 10;
            if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) base = 16;
            try {
                size_t pos = 0;
                uint64_t u = std::stoull(s, &pos, base);
                if (pos != s.size())
                    diag_throw(DiagPos{l, cc}, ec::kLex,
                               "malformed integer literal '" + s + "'");
                // Store the 64-bit pattern bit-for-bit; the VM's registers are
                // int64_t but carry unsigned / IEEE-754 bit patterns as needed.
                int64_t v = 0;
                std::memcpy(&v, &u, sizeof(v));
                push(Tok::IntLit, s, l, cc, v);
            } catch (const JmsError&) {
                throw;
            } catch (...) {
                diag_throw(DiagPos{l, cc}, ec::kLex,
                           "integer literal out of 64-bit range '" + s + "'");
            }
            continue;
        }

        // Longest match first: <=> before <=, == before =, && before &, etc.
        auto match = [&](const char* s, Tok k, size_t n) -> bool {
            if (src.compare(i, n, s) != 0) return false;
            push(k, s, l, cc);
            bump(n);
            return true;
        };
        if (match("++", Tok::PlusPlus, 2))   continue;
        if (match("~>", Tok::TildeArrow, 2))   continue;
        if (match("<=>", Tok::Spaceship, 3)) continue;
        if (match("<<", Tok::Shl, 2))       continue;
        if (match(">>", Tok::Shr, 2))       continue;
        if (match("==", Tok::Eq, 2))       continue;
        if (match("!=", Tok::Ne, 2))       continue;
        if (match("<=", Tok::Le, 2))       continue;
        if (match(">=", Tok::Ge, 2))       continue;
        if (match("&&", Tok::AndAnd, 2))   continue;
        if (match("||", Tok::OrOr, 2))     continue;

        // `$include <path>`: a library path contains '.' and '/', which are
        // not tokens, so the lexer reads it raw instead of tokenising it.
        if (c == '$' && src.compare(i, 8, "$include") == 0) {
            size_t j = i + 8;
            while (j < src.size() && (src[j] == ' ' || src[j] == '\t')) ++j;
            char close = 0;
            if (j < src.size() && src[j] == '<') { close = '>'; ++j; }
            else if (j < src.size() && src[j] == '"') { close = '"'; ++j; }
            else
                diag_throw(DiagPos{l, cc}, ec::kLex,
                           "expected <path> after $include");
            const size_t start = j;
            while (j < src.size() && src[j] != close && src[j] != '\n') ++j;
            if (j >= src.size() || src[j] != close)
                diag_throw(DiagPos{l, cc}, ec::kLex,
                           "unterminated $include path");
            push(Tok::Include, src.substr(start, j - start), l, cc);
            bump(j + 1 - i);
            continue;
        }

        Tok k = Tok::Unknown;
        switch (c) {
            case '(': k = Tok::LParen; break;
            case ')': k = Tok::RParen; break;
            case '{': k = Tok::LBrace;   break;
            case '}': k = Tok::RBrace;   break;
            case '[': k = Tok::LBracket; break;
            case ']': k = Tok::RBracket; break;
            case '@': k = Tok::At;       break;
            case '$': k = Tok::Dollar;   break;
            case ',': k = Tok::Comma;  break;
            case ';': k = Tok::Semi;   break;
            case ':': k = Tok::Colon;  break;
            case '=': k = Tok::Assign; break;
            case '+': k = Tok::Plus;   break;
            case '-': k = Tok::Minus;  break;
            case '*': k = Tok::Star;   break;
            case '/': k = Tok::Slash;  break;
            case '%': k = Tok::Percent;break;
            case '<': k = Tok::Lt;     break;
            case '>': k = Tok::Gt;     break;
            case '!': k = Tok::Bang;   break;
            case '&': k = Tok::Amp;    break;
            case '.': k = Tok::Dot;    break;
            case '#': k = Tok::Hash;   break;
            default: break;
        }
        if (k == Tok::Unknown)
            diag_throw(DiagPos{l, cc}, ec::kLex,
                       "unexpected character '" + std::string(1, c) + "'");
        push(k, std::string(1, c), l, cc);
        bump(1);
    }
    push(Tok::End, "<eof>", line, col);
    return out;
}

// ---------------------------------------------------------------------------
// Whitepaper 10.1 `#useFFI` directives. They are compile-time declarations
// (ABI identifier + OPTIONAL library path, symbol/field/struct/callback
// tables), not statements, so they are consumed before the statement parser.
// ---------------------------------------------------------------------------
namespace {

// Directive diagnostics have no token position (the whole line is consumed by
// the preprocessor), so they point at the start of the directive line.
[[noreturn]] void derr(size_t line, const std::string& msg) {
    diag_throw(DiagPos{line, 1}, ec::kDir, msg);
}
std::vector<std::string> split_ws(const std::string& s) {
    std::istringstream is(s);
    std::vector<std::string> v;
    std::string w;
    while (is >> w) v.push_back(w);
    return v;
}
uint32_t abi_index(const JDecls& d, const std::string& name, size_t line) {
    for (uint32_t i = 0; i < d.abis.size(); ++i)
        if (d.abis[i].abi == name) return i;
    derr(line, "ABI '" + name + "' is not declared by #useFFI");
}
uint8_t ftype(const std::string& name, size_t line) {
    try { return parse_ffi_typeref(name, "#ffi directive").type; }
    catch (const JmsError& e) { derr(line, e.what()); }
}
std::vector<std::string> split_on(const std::string& s, char sep) {
    std::vector<std::string> v;
    size_t a = 0;
    while (a <= s.size()) {
        size_t b = s.find(sep, a);
        if (b == std::string::npos) { v.push_back(s.substr(a)); break; }
        v.push_back(s.substr(a, b - a));
        a = b + 1;
    }
    return v;
}

void parse_use_ffi(const std::string& text, JDecls& out, size_t line) {
    // Custom raw-string delimiter: the patterns contain the `)"` sequence.
    static const std::regex block_re(R"RX(\{([^{}]*)\})RX");
    static const std::regex abi_re(R"RX(abi\s*:\s*"([^"]+)")RX");
    static const std::regex lib_re(R"RX(lib\s*:\s*"([^"]+)")RX");
    for (std::sregex_iterator it(text.begin(), text.end(), block_re), end; it != end; ++it) {
        const std::string body = (*it)[1].str();
        std::smatch m;
        if (!std::regex_search(body, m, abi_re)) continue;
        std::string lib;
        std::smatch lm;
        if (std::regex_search(body, lm, lib_re)) lib = lm[1].str();
        out.abis.push_back({m[1].str(), lib});
    }
    if (out.abis.empty())
        derr(line, "#useFFI must contain at least one { abi: \"...\" } entry");
}

void parse_directive(const std::string& text, JDecls& out, size_t line) {
    const std::vector<std::string> t = split_ws(text);
    if (t.empty()) return;
    const std::string& k = t[0];
    if (k == "#ffi" || k == "#extern") {
        if (t.size() != 4)
            derr(line, k + " expects: " + k + " <abi> <name> <ret(args)>");
        uint32_t ai = abi_index(out, t[1], line);
        out.syms.push_back({ai, t[2], t[3]});
        if (k == "#extern") out.externs.push_back({ai, t[2], t[3]});
    } else if (k == "#field") {
        if (t.size() != 6)
            derr(line, "#field expects: #field <abi> <name> <offset> <width> <type>");
        out.fields.push_back({abi_index(out, t[1], line), t[2],
                              static_cast<uint32_t>(std::stoul(t[3])),
                              static_cast<uint32_t>(std::stoul(t[4])),
                              ftype(t[5], line)});
    } else if (k == "#struct") {
        if (t.size() != 6)
            derr(line, "#struct expects: #struct <abi> <name> <size> <align> f:off:type,...");
        JStruct s;
        s.abi_index = abi_index(out, t[1], line);
        s.name = t[2];
        s.size = static_cast<uint32_t>(std::stoul(t[3]));
        s.align = static_cast<uint32_t>(std::stoul(t[4]));
        for (const auto& spec : split_on(t[5], ',')) {
            const auto parts = split_on(spec, ':');
            if (parts.size() != 3)
                derr(line, "bad #struct field spec: " + spec);
            s.fields.push_back({parts[0],
                                static_cast<uint32_t>(std::stoul(parts[1])),
                                ftype(parts[2], line)});
        }
        out.structs.push_back(std::move(s));
    } else if (k == "#callback") {
        if (t.size() != 6 || t[4] != "->")
            derr(line, "#callback expects: #callback <abi> <name> <ret(args)> -> <jms_func>");
        out.callbacks.push_back({abi_index(out, t[1], line), t[2], t[3], t[5]});
    } else {
        derr(line, "unknown # directive '" + k + "'");
    }
}

} // namespace

std::string strip_jms_directives(const std::string& src, JDecls& out) {
    std::string cleaned = src;
    size_t pos = 0, line = 1;
    while (pos < src.size()) {
        const size_t eol = src.find('\n', pos);
        const size_t line_end = (eol == std::string::npos) ? src.size() : eol;
        const std::string ln = src.substr(pos, line_end - pos);
        const size_t first = ln.find_first_not_of(" \t\r");
        if (first == std::string::npos || ln[first] != '#') {
            pos = (eol == std::string::npos) ? src.size() : eol + 1;
            if (eol != std::string::npos) ++line;
            continue;
        }
        const size_t abs_start = pos + first;
        size_t abs_end = line_end;
        if (ln.compare(first, 7, "#useFFI") == 0) {
            int depth = 0;
            bool seen = false;
            size_t k = abs_start;
            for (; k < src.size(); ++k) {
                if (src[k] == '(') { ++depth; seen = true; }
                else if (src[k] == ')') {
                    --depth;
                    if (seen && depth == 0) { ++k; break; }
                }
            }
            abs_end = k;
            parse_use_ffi(src.substr(abs_start, abs_end - abs_start), out, line);
        } else {
            parse_directive(ln.substr(first), out, line);
        }
        for (size_t k = abs_start; k < abs_end && k < cleaned.size(); ++k) {
            if (src[k] == '\n') ++line;
            else cleaned[k] = ' ';
        }
        pos = abs_end;
        if (pos < src.size() && src[pos] == '\n') { ++line; ++pos; }
    }
    return cleaned;
}

} // namespace jms
