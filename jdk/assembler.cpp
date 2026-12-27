#include "jdk/assembler.h"
#include "common/classfile.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <unordered_map>

namespace jms {
namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> split_commas(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') { out.push_back(trim(cur)); cur.clear(); }
        else cur += c;
    }
    out.push_back(trim(cur));
    return out;
}

bool parse_i64(const std::string& s, int64_t& v) {
    if (s.empty()) return false;
    try {
        size_t pos = 0;
        long long x = std::stoll(s, &pos, 0);   // base 0: decimal / 0x / sign
        if (pos != s.size()) return false;
        v = static_cast<int64_t>(x);
        return true;
    } catch (...) {
        return false;
    }
}

bool parse_reg(const std::string& s, uint8_t& out) {
    if (s.size() < 2) return false;
    char c = static_cast<char>(std::tolower(static_cast<unsigned char>(s[0])));
    uint8_t cls;
    if (c == 'r') cls = REG_ARITH;
    else if (c == 'l') cls = REG_LOGIC;
    else return false;
    int64_t v = 0;
    if (!parse_i64(s.substr(1), v) || v < 0 || v > 15) return false;
    out = reg_code(cls, static_cast<uint8_t>(v));
    return true;
}

uint8_t ffi_type_from_name(const std::string& n, size_t line_no) {
    for (uint8_t t = FFI_VOID; t <= FFI_TYPE_MAX; ++t)
        if (n == ffi_type_name(t)) return t;
    throw JmsError("line " + std::to_string(line_no) +
                   ": unknown FFI field type '" + n + "'");
}

// .struct layout: "natural" follows C alignment, "packed" uses align 1.
// The layout rule is a compile-time fact that travels with the image.
uint32_t align_for_layout(const std::string& layout, uint8_t type, size_t line_no) {
    if (layout == "packed") return 1;
    if (layout == "natural") return std::max<uint32_t>(1, ffi_type_align(type));
    throw JmsError("line " + std::to_string(line_no) +
                   ": struct layout must be natural or packed");
}

uint8_t ph_kind_from_name(const std::string& n) {
    if (n == "PH_OFFSET")   return PH_OFFSET;
    if (n == "PH_FUNC")     return PH_FUNC;
    if (n == "PH_IMM")      return PH_IMM;
    if (n == "PH_TYPE")     return PH_TYPE;
    if (n == "PH_TAG")      return PH_TAG;
    if (n == "PH_ABI")      return PH_ABI;
    if (n == "PH_POOL_API") return PH_POOL_API;
    if (n == "PH_SLOT")     return PH_SLOT;
    return 0xFF;
}

enum class OType { REG, IMM, LABEL, FUNC, PH };
struct Operand {
    OType       type = OType::IMM;
    uint8_t     reg  = 0;
    int64_t     imm  = 0;
    std::string name;
    uint8_t     ph_kind = 0;
};

Operand parse_operand(const std::string& tok, size_t line_no) {
    auto fail = [&](const std::string& msg) -> JmsError {
        return JmsError("line " + std::to_string(line_no) + ": " + msg + " [" + tok + "]");
    };
    if (tok.empty()) throw fail("empty operand");

    Operand o;
    if (tok[0] == '?') {                       // ?PH_KIND(value)
        size_t lp = tok.find('('), rp = tok.rfind(')');
        if (lp == std::string::npos || rp == std::string::npos || rp < lp)
            throw fail("malformed placeholder");
        std::string kind = tok.substr(1, lp - 1);
        std::string val  = tok.substr(lp + 1, rp - lp - 1);
        o.type = OType::PH;
        o.ph_kind = ph_kind_from_name(kind);
        if (o.ph_kind == 0xFF) throw fail("unknown placeholder kind");
        if (!parse_i64(val, o.imm)) throw fail("placeholder value must be numeric");
        return o;
    }
    if (tok[0] == '@') {                       // @label -> instruction index
        if (tok.size() < 2) throw fail("empty label reference");
        o.type = OType::LABEL;
        o.name = tok.substr(1);
        return o;
    }
    uint8_t r = 0;
    if (parse_reg(tok, r)) { o.type = OType::REG; o.reg = r; return o; }
    int64_t v = 0;
    if (parse_i64(tok, v)) { o.type = OType::IMM; o.imm = v; return o; }
    o.type = OType::FUNC;                      // bare identifier -> function name
    o.name = tok;
    return o;
}

// Each character names the IRInst field that the corresponding operand writes:
//   D=dst  A=src1  B=src2  I=imm
struct OpInfo { const char* mnemonic; uint8_t opcode; const char* sig; };
const OpInfo OPS[] = {
    {"MOV_IMM",   IR_MOV_IMM,   "DI"},   {"MOV_IMM64", IR_MOV_IMM64, "DI"},
    {"MOV_REG",   IR_MOV_REG,   "DA"},
    {"LOAD",      IR_LOAD,      "DAI"},  {"STORE",     IR_STORE,     "ABI"},
    {"SPILL",     IR_SPILL,     "AI"},   {"RELOAD",    IR_RELOAD,    "DI"},

    {"ADD", IR_ADD, "DAB"}, {"SUB", IR_SUB, "DAB"}, {"MUL", IR_MUL, "DAB"},
    {"DIV", IR_DIV, "DAB"}, {"MOD", IR_MOD, "DAB"}, {"NEG", IR_NEG, "DA"},
    {"AND", IR_AND, "DAB"}, {"OR",  IR_OR,  "DAB"}, {"XOR", IR_XOR, "DAB"},
    {"NOT", IR_NOT, "DA"},  {"SHL", IR_SHL, "DAB"}, {"SHR", IR_SHR, "DAB"},
    {"CMP", IR_CMP, "DAB"}, {"TEST", IR_TEST, "DA"},

    {"JUMP",         IR_JUMP,         "I"},
    {"BRANCH_TRUE",  IR_BRANCH_TRUE,  "AI"},
    {"BRANCH_FALSE", IR_BRANCH_FALSE, "AI"},
    {"CALL",         IR_CALL,         "DI"},  // dst = return slot, imm = func index
    {"DISPATCH",     IR_DISPATCH,     "DIA"},  // dst, owner func -> imm, di -> src1
    {"RET",          IR_RET,          "A"},
    {"RET_VOID",     IR_RET_VOID,     ""},

    {"SC_TRUE",  IR_SHORT_CIRCUIT_TRUE,  "DI"},
    {"SC_FALSE", IR_SHORT_CIRCUIT_FALSE, "DI"},
    {"SC_VAR",   IR_SHORT_CIRCUIT_VAR,   "DA"},

    {"POOL_ALLOC", IR_POOL_ALLOC, "DAI"},
    {"POOL_FREE",  IR_POOL_FREE,  "A"},
    {"POOL_EVAL",  IR_POOL_EVAL,  "DA"},

    {"LOGIC_PUSH",       IR_LOGIC_PUSH,       "A"},
    {"LOGIC_POP",        IR_LOGIC_POP,        "D"},
    {"LOGIC_AND",        IR_LOGIC_AND,        ""},
    {"LOGIC_OR",         IR_LOGIC_OR,         ""},
    {"LOGIC_NOT",        IR_LOGIC_NOT,        ""},
    {"LOGIC_SCOPE_PUSH", IR_LOGIC_SCOPE_PUSH, ""},
    {"LOGIC_SCOPE_POP",  IR_LOGIC_SCOPE_POP,  ""},

    // C FFI / intrusive pointer. The I field names a symbol or a field;
    // numeric I operands (e.g. PTR_QUERY kind) still work as immediates.
    {"FFI_CALL",    IR_FFI_CALL,    "DAI"},
    {"PTR_BIND",    IR_PTR_BIND,    "DAI"},
    {"PTR_FIELD",   IR_PTR_FIELD,   "DAI"},
    {"PTR_STORE",   IR_PTR_STORE,   "ABI"},
    {"PTR_QUERY",   IR_PTR_QUERY,   "DAI"},
    {"PTR_RELEASE", IR_PTR_RELEASE, "A"},

    // libffi bridge extensions.
    {"FFI_CLOSURE",  IR_FFI_CLOSURE,  "DAI"},  // dst, JMS func (A), callback sig (I)
    {"FFI_CB_FREE",  IR_FFI_CB_FREE,  "A"},
    {"FFI_BOX",      IR_FFI_BOX,      "DI"},  // dst, struct decl (I)
    {"FFI_BOX_SET",  IR_FFI_BOX_SET,  "ABI"}, // box (A), value (B), field index (I)
    {"FFI_BOX_GET",  IR_FFI_BOX_GET,  "DAI"}, // dst, box (A), field index (I)
    {"FFI_BOX_FREE", IR_FFI_BOX_FREE, "A"},

    // Bit-pattern floats (f32/f64), Q64.64 and string services. 'F' is the
    // flags field: comparison relation (0..6) or STR_FMT format kind (0..4).
    {"FADD",  IR_FADD,  "DAB"},  {"FSUB",  IR_FSUB,  "DAB"},
    {"FMUL",  IR_FMUL,  "DAB"},  {"FDIV",  IR_FDIV,  "DAB"},
    {"FCMP",  IR_FCMP,  "DABF"},
    {"F32_ADD", IR_F32_ADD, "DAB"}, {"F32_SUB", IR_F32_SUB, "DAB"},
    {"F32_MUL", IR_F32_MUL, "DAB"}, {"F32_DIV", IR_F32_DIV, "DAB"},
    {"F32_CMP", IR_F32_CMP, "DABF"},
    {"F32_FROM_F64", IR_F32_FROM_F64, "DA"}, {"F32_TO_F64", IR_F32_TO_F64, "DA"},
    {"FNEG",  IR_FNEG,  "DAF"},
    {"FULL_ADD", IR_FULL_ADD, "DAB"}, {"FULL_SUB", IR_FULL_SUB, "DAB"},
    {"FULL_MUL", IR_FULL_MUL, "DAB"}, {"FULL_DIV", IR_FULL_DIV, "DAB"},
    {"FULL_CMP", IR_FULL_CMP, "DABF"},
    {"FULL_FROM_F64", IR_FULL_FROM_F64, "DA"},
    {"FULL_TO_F64",   IR_FULL_TO_F64,   "DA"},
    {"FULL_NEG", IR_FULL_NEG, "DA"},
    {"I2F64", IR_I2F64, "DA"}, {"F64_TO_I", IR_F64_TO_I, "DA"},
    {"I2FULL", IR_I2FULL, "DA"}, {"FULL_TO_I", IR_FULL_TO_I, "DA"},
    {"ICMP", IR_ICMP, "DABF"},
    {"PRINT", IR_PRINT, "ABF"}, {"STRLEN", IR_STRLEN, "DAB"},
    {"STR_CMP", IR_STR_CMP, "DAB"}, {"STR_LIT", IR_STR_LIT, "DAI"}, {"READ", IR_READ, "DF"},
    {"CHANGE_SET", IR_CHANGE_SET, "IAI"},
    {"STR_CONCAT", IR_STR_CONCAT, "DAB"},
    {"ARGC", IR_ARGC, "D"}, {"ARGV", IR_ARGV, "DA"},
    {"STR_FMT",    IR_STR_FMT,    "DABF"},
    {"STR_APPEND", IR_STR_APPEND, "DAB"},

    {"NOP",              IR_NOP,              ""},
};

const OpInfo* find_op(const std::string& name) {
    for (const auto& o : OPS) if (name == o.mnemonic) return &o;
    return nullptr;
}

// In a branch context a bare identifier means a label. Only CALL / DISPATCH
// treat bare identifiers as function references.
bool is_branch_opcode(uint8_t op) {
    switch (op) {
        case IR_JUMP:
        case IR_BRANCH_TRUE:
        case IR_BRANCH_FALSE:
        case IR_SHORT_CIRCUIT_TRUE:
        case IR_SHORT_CIRCUIT_FALSE:
            return true;
        default:
            return false;
    }
}

void set_byte(IRInst& i, char field, uint8_t v) {
    switch (field) {
        case 'D': i.dst = v;  break;
        case 'A': i.src1 = v; break;
        case 'B': i.src2 = v; break;
        case 'F': i.flags = v; break;              // comparison / format kind
        case 'I': i.imm = static_cast<int64_t>(v); break;
        default: throw JmsError("internal: bad signature field");
    }
}
void set_value(IRInst& i, char field, int64_t v) {
    if (field == 'I') { i.imm = v; return; }
    if (v < 0 || v > 255) throw JmsError("byte field out of range: " + std::to_string(v));
    set_byte(i, field, static_cast<uint8_t>(v));
}

enum class RefKind { FUNC, LABEL, SYM, FIELD, STRUCT, CALLBACK };
struct Fixup {
    uint32_t    func_index;
    uint32_t    inst_index;
    char        field;
    RefKind     kind;
    std::string name;
};
struct PendingChange {
    std::string owner, impl;
    uint32_t    dispatch_index;
};
struct PendingSym {
    std::string abi, name, signature;
};
struct PendingField {
    std::string abi, name;
    uint32_t    offset = 0, width = 0;
    uint8_t     type = FFI_I64;
};
struct PendingStructField {
    std::string name;
    uint8_t     type = FFI_I64;
    uint32_t    offset = 0;
};
struct PendingStruct {
    std::string abi, name, layout;
    uint32_t    size = 0, align = 1;
    std::vector<PendingStructField> fields;
};
struct PendingCallback {
    std::string abi, name, signature;
};

// A bare identifier in the imm field refers to different tables depending on
// the opcode. Branch operands are labels; FFI operands are symbols or fields.
RefKind imm_ref_kind(uint8_t op) {
    switch (op) {
        case IR_FFI_CALL: return RefKind::SYM;
        case IR_PTR_BIND:
        case IR_PTR_FIELD:
        case IR_PTR_STORE: return RefKind::FIELD;
        case IR_FFI_BOX:     return RefKind::STRUCT;
        case IR_FFI_CLOSURE: return RefKind::CALLBACK;
        default: return RefKind::FUNC;
    }
}

} // namespace

Program assemble(const std::string& source) {
    Program p;
    std::vector<std::unordered_map<std::string, uint32_t>> labels;
    std::unordered_map<std::string, uint32_t> func_by_name;
    std::vector<Fixup> fixups;
    std::vector<PendingChange> pending_changes;
    std::vector<PendingSym> pending_syms;
    std::vector<PendingField> pending_fields;
    std::vector<PendingStruct> pending_structs;
    std::vector<PendingCallback> pending_callbacks;

    int cur = -1;
    std::istringstream in(source);
    std::string line;
    size_t line_no = 0;

    while (std::getline(in, line)) {
        ++line_no;
        size_t comment = line.find_first_of(";#");
        if (comment != std::string::npos) line = line.substr(0, comment);
        line = trim(line);
        if (line.empty()) continue;

        auto err = [&](const std::string& msg) -> JmsError {
            return JmsError("line " + std::to_string(line_no) + ": " + msg);
        };

        if (line.rfind(".func", 0) == 0) {
            std::string name = trim(line.substr(5));
            if (name.empty()) throw err(".func needs a name");
            if (func_by_name.count(name)) throw err("duplicate function: " + name);
            uint32_t idx = static_cast<uint32_t>(p.functions.size());
            Function f; f.name = name;
            p.functions.push_back(std::move(f));
            labels.emplace_back();
            func_by_name[name] = idx;
            cur = static_cast<int>(idx);
            continue;
        }
        if (line == ".end") { cur = -1; continue; }
        if (line == "entry") {
            if (cur < 0) throw err("entry must be inside a .func block");
            p.entry_index = static_cast<uint32_t>(cur);
            continue;
        }
        if (line.rfind(".expect", 0) == 0) continue;   // metadata for the test runner
        if (line.rfind(".abi", 0) == 0) {
            std::istringstream ss(line.substr(4));
            std::string abi, lib;
            ss >> abi >> lib;
            if (abi.empty()) throw err(".abi needs a name");
            p.abis.push_back({abi, lib});
            continue;
        }
        if (line.rfind(".change", 0) == 0) {
            std::istringstream ss(line.substr(7));
            std::string owner, di_str, impl;
            ss >> owner >> di_str >> impl;
            int64_t di = 0;
            if (owner.empty() || impl.empty() || !parse_i64(di_str, di) || di < 0 || di > 255)
                throw err(".change expects: <owner> <dispatch_index> <impl>");
            pending_changes.push_back({owner, impl, static_cast<uint32_t>(di)});
            continue;
        }
        if (line.rfind(".ffi", 0) == 0) {
            std::istringstream ss(line.substr(4));
            std::string abi, name, sig;
            ss >> abi >> name;
            std::getline(ss, sig);
            sig = trim(sig);
            if (abi.empty() || name.empty() || sig.empty())
                throw err(".ffi expects: <abi> <symbol> <ret(params)>");
            (void)parse_ffi_signature(sig);      // reject bad signatures at build time
            pending_syms.push_back({abi, name, sig});
            continue;
        }
        if (line.rfind(".callback", 0) == 0) {
            std::istringstream ss(line.substr(9));
            std::string abi, name, sig;
            ss >> abi >> name;
            std::getline(ss, sig);
            sig = trim(sig);
            if (abi.empty() || name.empty() || sig.empty())
                throw err(".callback expects: <abi> <name> <ret(params)>");
            (void)parse_ffi_signature(sig);
            pending_callbacks.push_back({abi, name, sig});
            continue;
        }
        if (line.rfind(".field", 0) == 0) {
            std::istringstream ss(line.substr(6));
            std::string abi, name, type_name, off_str, width_str;
            ss >> abi >> name >> off_str >> width_str >> type_name;
            int64_t off = 0, width = 0;
            if (abi.empty() || name.empty() || !parse_i64(off_str, off) ||
                !parse_i64(width_str, width) || type_name.empty() ||
                off < 0 || (width != 1 && width != 2 && width != 4 && width != 8))
                throw err(".field expects: <abi> <name> <offset> <1|2|4|8> <type>");
            PendingField pf;
            pf.abi = abi; pf.name = name;
            pf.offset = static_cast<uint32_t>(off);
            pf.width = static_cast<uint32_t>(width);
            pf.type = ffi_type_from_name(type_name, line_no);
            if (pf.type == FFI_VOID || pf.type == FFI_STRUCT)
                throw err("field type must be a scalar, not void/struct");
            if (ffi_type_size(pf.type) != pf.width)
                throw err("field '" + name + "' width disagrees with type " + type_name);
            pending_fields.push_back(std::move(pf));
            continue;
        }
        if (line.rfind(".struct", 0) == 0) {
            std::istringstream ss(line.substr(7));
            std::string abi, name, layout, spec;
            ss >> abi >> name >> layout;
            if (abi.empty() || name.empty() || layout.empty())
                throw err(".struct expects: <abi> <name> <natural|packed> <type:field> ...");
            PendingStruct ps;
            ps.abi = abi; ps.name = name; ps.layout = layout;
            uint32_t off = 0, max_align = 1;
            while (ss >> spec) {
                size_t colon = spec.find(':');
                if (colon == std::string::npos || colon == 0 || colon + 1 == spec.size())
                    throw err("struct field must look like <type>:<name>");
                std::string type_name = spec.substr(0, colon);
                std::string field_name = spec.substr(colon + 1);
                // 10.3: `type:name@offset` gives an explicit byte offset.
                // Overlapping offsets declare a union; separated offsets can
                // express a nested struct by flattening its fields.
                uint32_t explicit_off = UINT32_MAX;
                const size_t at = field_name.find('@');
                if (at != std::string::npos) {
                    explicit_off = static_cast<uint32_t>(
                        std::stoul(field_name.substr(at + 1)));
                    field_name = field_name.substr(0, at);
                }
                uint8_t type = ffi_type_from_name(type_name, line_no);
                uint32_t fsize = ffi_type_size(type);
                if (fsize == 0)
                    throw err("struct field '" + field_name + "' must have a scalar type");
                uint32_t a = align_for_layout(layout, type, line_no);
                max_align = std::max(max_align, a);
                if (explicit_off != UINT32_MAX) {
                    off = explicit_off;
                    if (layout == "packed") max_align = 1;
                } else {
                    off = (off + a - 1) / a * a;
                }
                ps.fields.push_back({field_name, type, off});
                off += fsize;
                max_align = std::max(max_align, a);
            }
            if (ps.fields.empty()) throw err(".struct needs at least one field");
            ps.align = (layout == "packed") ? 1 : max_align;
            ps.size  = (layout == "packed") ? off : (off + ps.align - 1) / ps.align * ps.align;
            pending_structs.push_back(std::move(ps));
            continue;
        }
        if (line.back() == ':') {
            std::string lab = trim(line.substr(0, line.size() - 1));
            if (cur < 0 || lab.empty()) throw err("label outside function or empty");
            labels[cur][lab] = static_cast<uint32_t>(p.functions[cur].insts.size());
            continue;
        }

        if (cur < 0) throw err("instruction outside .func block");

        size_t sp = line.find_first_of(" \t");
        std::string mnemonic = (sp == std::string::npos) ? line : line.substr(0, sp);
        std::string rest     = (sp == std::string::npos) ? "" : trim(line.substr(sp));
        std::transform(mnemonic.begin(), mnemonic.end(), mnemonic.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

        const OpInfo* info = find_op(mnemonic);
        if (!info) throw err("unknown mnemonic: " + mnemonic);

        std::vector<std::string> toks = rest.empty() ? std::vector<std::string>{}
                                                    : split_commas(rest);
        std::string sig(info->sig);
        if (toks.size() != sig.size())
            throw err(mnemonic + " expects " + std::to_string(sig.size()) +
                      " operand(s), got " + std::to_string(toks.size()));

        uint32_t inst_index = static_cast<uint32_t>(p.functions[cur].insts.size());
        IRInst inst = make_inst(info->opcode);
        for (size_t k = 0; k < sig.size(); ++k) {
            Operand o = parse_operand(toks[k], line_no);
            char field = sig[k];
            RefKind kind = RefKind::FUNC;
            if (o.type == OType::LABEL) kind = RefKind::LABEL;
            else if (o.type == OType::FUNC) {
                if (is_branch_opcode(info->opcode)) kind = RefKind::LABEL;
                else if (field == 'I') kind = imm_ref_kind(info->opcode);
            }
            switch (o.type) {
                case OType::REG:
                    set_byte(inst, field, o.reg);
                    break;
                case OType::IMM:
                    set_value(inst, field, o.imm);
                    break;
                case OType::PH:
                    if (field != 'I') throw err("placeholder must target the imm field");
                    // 2.4 / 4.6: a Change tag is runtime state, so it binds a
                    // dispatch slot and is NEVER patched into the IR.
                    {
                        uint8_t stage = (o.ph_kind == PH_TAG) ? RS_RUNTIME : RS_LOAD;
                        p.placeholders.push_back({
                            static_cast<uint32_t>(cur), inst_index,
                            o.ph_kind, stage, o.imm});
                    }
                    break;   // imm stays 0 until RS_LOAD resolution / slot binding
                case OType::LABEL:
                case OType::FUNC:
                    fixups.push_back({static_cast<uint32_t>(cur), inst_index,
                                      field, kind, o.name});
                    break;
            }
        }
        p.functions[cur].insts.push_back(inst);
    }

    if (p.functions.empty()) throw JmsError("no functions defined");

    // Resolve FFI declarations after the whole file is parsed, so .abi / .ffi /
    // .field may appear in any order relative to the code that uses them.
    std::unordered_map<std::string, uint32_t> abi_by_name, sym_by_name, field_by_name;
    std::unordered_map<std::string, uint32_t> struct_by_name, callback_by_name;
    for (uint32_t i = 0; i < p.abis.size(); ++i) abi_by_name[p.abis[i].abi_name] = i;
    auto abi_index_of = [&](const std::string& n) -> uint32_t {
        auto it = abi_by_name.find(n);
        if (it == abi_by_name.end())
            throw JmsError("unknown ABI in FFI declaration: " + n);
        return it->second;
    };
    for (const auto& ps : pending_structs) {
        if (struct_by_name.count(ps.name)) throw JmsError("duplicate FFI struct: " + ps.name);
        struct_by_name[ps.name] = static_cast<uint32_t>(p.ffi_structs.size());
        FfiStructDecl d;
        d.abi_index = abi_index_of(ps.abi);
        d.name = ps.name; d.size = ps.size; d.align = ps.align;
        for (const auto& f : ps.fields) d.fields.push_back({f.name, f.offset, f.type});
        p.ffi_structs.push_back(std::move(d));
    }
    // A signature may reference a struct by $Name; resolve it now so a bad
    // reference is a build error, not a load-time marshalling failure.
    auto check_signature = [&](const std::string& text, const std::string& where) {
        FfiSignature sig = parse_ffi_signature(text);
        auto one = [&](const FfiTypeRef& r) {
            if (r.type == FFI_STRUCT && !struct_by_name.count(r.struct_name))
                throw JmsError("unknown struct '" + r.struct_name + "' in " + where);
        };
        one(sig.ret);
        for (uint8_t i = 0; i < sig.argc; ++i) one(sig.params[i]);
    };
    for (const auto& s : pending_syms) {
        if (sym_by_name.count(s.name)) throw JmsError("duplicate FFI symbol: " + s.name);
        check_signature(s.signature, "FFI symbol '" + s.name + "'");
        sym_by_name[s.name] = static_cast<uint32_t>(p.ffi_syms.size());
        p.ffi_syms.push_back({abi_index_of(s.abi), s.name, s.signature});
    }
    for (const auto& c : pending_callbacks) {
        if (callback_by_name.count(c.name))
            throw JmsError("duplicate FFI callback: " + c.name);
        check_signature(c.signature, "FFI callback '" + c.name + "'");
        callback_by_name[c.name] = static_cast<uint32_t>(p.ffi_callbacks.size());
        p.ffi_callbacks.push_back({abi_index_of(c.abi), c.name, c.signature});
    }
    for (const auto& f : pending_fields) {
        if (field_by_name.count(f.name)) throw JmsError("duplicate FFI field: " + f.name);
        field_by_name[f.name] = static_cast<uint32_t>(p.ffi_fields.size());
        p.ffi_fields.push_back({abi_index_of(f.abi), f.name, f.offset, f.width, f.type});
    }

    for (const auto& f : fixups) {
        int64_t val = 0;
        switch (f.kind) {
            case RefKind::FUNC: {
                auto it = func_by_name.find(f.name);
                if (it == func_by_name.end()) throw JmsError("unknown function: " + f.name);
                val = it->second;
                break;
            }
            case RefKind::LABEL: {
                auto it = labels[f.func_index].find(f.name);
                if (it == labels[f.func_index].end())
                    throw JmsError("unknown label: " + f.name + " in " +
                                   p.functions[f.func_index].name);
                val = it->second;
                break;
            }
            case RefKind::SYM: {
                auto it = sym_by_name.find(f.name);
                if (it == sym_by_name.end()) throw JmsError("unknown FFI symbol: " + f.name);
                val = it->second;
                break;
            }
            case RefKind::FIELD: {
                auto it = field_by_name.find(f.name);
                if (it == field_by_name.end()) throw JmsError("unknown FFI field: " + f.name);
                val = it->second;
                break;
            }
            case RefKind::STRUCT: {
                auto it = struct_by_name.find(f.name);
                if (it == struct_by_name.end()) throw JmsError("unknown FFI struct: " + f.name);
                val = it->second;
                break;
            }
            case RefKind::CALLBACK: {
                auto it = callback_by_name.find(f.name);
                if (it == callback_by_name.end())
                    throw JmsError("unknown FFI callback: " + f.name);
                val = it->second;
                break;
            }
        }
        set_value(p.functions[f.func_index].insts[f.inst_index], f.field, val);
    }

    for (const auto& c : pending_changes) {
        auto own = func_by_name.find(c.owner);
        auto imp = func_by_name.find(c.impl);
        if (own == func_by_name.end()) throw JmsError("unknown change owner: " + c.owner);
        if (imp == func_by_name.end()) throw JmsError("unknown change impl: " + c.impl);
        p.changes.push_back({own->second, c.dispatch_index, imp->second});
    }
    return p;
}

namespace {
uint32_t export_count(const Program& p) {
    uint32_t n = 0;
    for (const auto& g : p.sigs) if (g.flags & SigDecl::kExported) ++n;
    return n;
}
} // namespace

std::vector<uint8_t> build_image(const Program& p) {
    if (!is_little_endian()) throw JmsError("host is not little endian");

    std::vector<uint8_t> buf;
    auto put = [&](const void* data, size_t n) {
        const uint8_t* q = static_cast<const uint8_t*>(data);
        buf.insert(buf.end(), q, q + n);
    };
    auto put_u32 = [&](uint32_t v) { put(&v, sizeof(v)); };
    auto put_i64 = [&](int64_t v) { put(&v, sizeof(v)); };

    MsrtHeader h{};
    // A library and a program share the container but not the contract, and
    // the magic says which one you are holding.
    std::memcpy(h.magic, p.is_library ? "MDLL" : "MSRT", 4);
    h.version            = MSRT_VERSION;
    h.header_size        = MSRT_HEADER_SIZE;
    h.entry_index        = p.entry_index;
    h.func_count         = static_cast<uint32_t>(p.functions.size());
    h.abi_count          = static_cast<uint32_t>(p.abis.size());
    h.placeholder_count  = static_cast<uint32_t>(p.placeholders.size());
    const bool has_ffi = !p.ffi_syms.empty() || !p.ffi_fields.empty() ||
                         !p.ffi_structs.empty() || !p.ffi_callbacks.empty();
    h.flags              = (p.changes.empty() ? 0 : FLAG_CHANGE_TABLE)
                         | (has_ffi ? FLAG_FFI_TABLE : 0)
                         | (p.ffi_structs.empty() ? 0 : FLAG_STRUCT_TABLE)
                         | (p.ffi_callbacks.empty() ? 0 : FLAG_CALLBACK_TABLE)
                         | (p.hooks.empty() ? 0 : FLAG_HOOK_TABLE)
                         | (p.sigs.empty() ? 0 : FLAG_SIG_TABLE)
                         | (p.module.name.empty() ? 0 : FLAG_MODULE_TABLE)
                         | (p.imports.empty() ? 0 : FLAG_IMPORT_TABLE)
                         | (export_count(p) == 0 ? 0 : FLAG_EXPORT_TABLE)
                         | (p.data.empty() ? 0 : FLAG_DATA_SECTION)
                         | (p.change_sets.empty() ? 0 : FLAG_CHANGE_SETS)
                         | (p.runtime_slots.empty() ? 0 : FLAG_RUNTIME_SLOTS)
                         | (p.meta_init == 0xFFFFFFFF ? 0 : FLAG_META_INIT)
                         // Always written, even when empty: "needs nothing" is
                         // a fact worth stating, and it keeps dumps uniform.
                         | FLAG_FEATURE_TABLE
                         | (p.classes.empty() ? 0 : FLAG_CLASS_LAYOUT)
                         | (p.origins.empty() ? 0 : FLAG_ORIGIN_TABLE)
                         | (p.env_utf8 ? FLAG_ENV_UTF8 : 0)
                         | (p.has_platform_fp ? FLAG_PLATFORM_FP : 0);
    h.content_hash       = 0;              // patched after the whole buffer is built
    put(&h, sizeof(h));

    // Remember the absolute file offset of every IRInst.imm field.
    std::vector<std::vector<uint32_t>> imm_offsets(p.functions.size());
    for (size_t fi = 0; fi < p.functions.size(); ++fi) {
        const Function& f = p.functions[fi];
        MsrtFunctionRecord r{};
        r.name_len    = static_cast<uint32_t>(f.name.size());
        r.inst_count  = static_cast<uint32_t>(f.insts.size());
        r.reg_count   = f.reg_count;
        r.scope_count = static_cast<uint32_t>(f.scopes.size());
        r.spill_count = f.spill_count;
        put(&r, sizeof(r));
        put(f.name.data(), f.name.size());
        imm_offsets[fi].resize(f.insts.size());
        for (size_t ii = 0; ii < f.insts.size(); ++ii) {
            imm_offsets[fi][ii] = static_cast<uint32_t>(buf.size()) + 8;  // imm at +8
            put(&f.insts[ii], sizeof(IRInst));
        }
        if (!f.scopes.empty()) put(f.scopes.data(), f.scopes.size() * sizeof(Scope));
    }

    for (const auto& ph : p.placeholders) {
        if (ph.func_index >= p.functions.size() ||
            ph.inst_index >= imm_offsets[ph.func_index].size())
            throw JmsError("placeholder points outside the instruction table");
        MsrtPlaceholderRecord r{};
        r.offset        = imm_offsets[ph.func_index][ph.inst_index];
        r.kind          = ph.kind;
        r.data_size     = 8;
        r.resolve_stage = ph.stage;
        r.reserved      = 0;
        put(&r, sizeof(r));
        put_i64(ph.value);
    }

    for (const auto& a : p.abis) {
        put_u32(static_cast<uint32_t>(a.abi_name.size()));
        put_u32(static_cast<uint32_t>(a.lib_name.size()));
        put(a.abi_name.data(), a.abi_name.size());
        put(a.lib_name.data(), a.lib_name.size());
    }

    // [4] optional build-time platform fingerprint (16 bytes).
    if (p.has_platform_fp) put(p.platform_fp.data(), p.platform_fp.size());
    // FLAG_DEBUG section is not emitted by the minimal JDK.
    // ChangeDeclTable is appended last so older readers can safely ignore it.
    if (!p.changes.empty()) {
        put_u32(static_cast<uint32_t>(p.changes.size()));
        for (const auto& c : p.changes) {
            ChangeDecl d{c.owner_func, c.dispatch_index, c.impl_func};
            put(&d, sizeof(d));
        }
    }
    // FfiDeclTable: compile-time facts only. Symbol addresses are resolved at
    // load time by the bridge and never stored in the image (INV-2 / 10.2).
    if (h.flags & FLAG_FFI_TABLE) {
        put_u32(static_cast<uint32_t>(p.ffi_syms.size()));
        for (const auto& s : p.ffi_syms) {
            MsrtFfiSymRecord r{};
            r.abi_index = s.abi_index;
            r.name_len  = static_cast<uint32_t>(s.name.size());
            r.sig_len   = static_cast<uint32_t>(s.signature.size());
            put(&r, sizeof(r));
            put(s.name.data(), s.name.size());
            put(s.signature.data(), s.signature.size());
        }
        put_u32(static_cast<uint32_t>(p.ffi_fields.size()));
        for (const auto& f : p.ffi_fields) {
            MsrtFfiFieldRecord r{};
            r.abi_index = f.abi_index;
            r.name_len  = static_cast<uint32_t>(f.name.size());
            r.offset    = f.offset;
            r.width     = f.width;
            r.type      = f.type;
            put(&r, sizeof(r));
            put(f.name.data(), f.name.size());
        }
    }
    // Struct layout table and callback signature table are appended after the
    // legacy FFI section: an older reader simply stops before them.
    if (h.flags & FLAG_STRUCT_TABLE) {
        put_u32(static_cast<uint32_t>(p.ffi_structs.size()));
        for (const auto& s : p.ffi_structs) {
            MsrtFfiStructRecord r{};
            r.abi_index   = s.abi_index;
            r.name_len    = static_cast<uint32_t>(s.name.size());
            r.field_count = static_cast<uint32_t>(s.fields.size());
            r.size        = s.size;
            r.align       = s.align;
            put(&r, sizeof(r));
            put(s.name.data(), s.name.size());
            for (const auto& f : s.fields) {
                MsrtFfiStructFieldRecord fr{};
                fr.name_len = static_cast<uint32_t>(f.name.size());
                fr.offset   = f.offset;
                fr.type     = f.type;
                put(&fr, sizeof(fr));
                put(f.name.data(), f.name.size());
            }
        }
    }
    if (h.flags & FLAG_CALLBACK_TABLE) {
        put_u32(static_cast<uint32_t>(p.ffi_callbacks.size()));
        for (const auto& c : p.ffi_callbacks) {
            MsrtFfiCallbackRecord r{};
            r.abi_index = c.abi_index;
            r.name_len  = static_cast<uint32_t>(c.name.size());
            r.sig_len   = static_cast<uint32_t>(c.signature.size());
            r.target_func = c.target_func;
            put(&r, sizeof(r));
            put(c.name.data(), c.name.size());
            put(c.signature.data(), c.signature.size());
        }
    }

    // FLAG_SIG_TABLE: one record per function. Exported ones make the module
    // linkable; `kHoles` ones are template bodies a linker must instantiate.
    if (h.flags & FLAG_SIG_TABLE) {
        put_u32(static_cast<uint32_t>(p.sigs.size()));
        for (const auto& g : p.sigs) {
            put_u32(static_cast<uint32_t>(g.name.size()));
            put_u32(g.index);
            put(&g.ret, 1);
            put_u32(static_cast<uint32_t>(g.params.size()));
            put(&g.flags, 1);
            put_u32(static_cast<uint32_t>(g.param_names.size()));
            put(g.name.data(), g.name.size());
            if (!g.params.empty())
                put(g.params.data(), g.params.size());
            for (const auto& pn : g.param_names) {
                put_u32(static_cast<uint32_t>(pn.size()));
                put(pn.data(), pn.size());
            }
        }
        // Logic bindings ride with the signature table: both are contract
        // surfaces a linker has to read.
        put_u32(static_cast<uint32_t>(p.logic.size()));
        for (const auto& l : p.logic) {
            put_u32(static_cast<uint32_t>(l.op.size()));
            put_u32(static_cast<uint32_t>(l.func.size()));
            put_u32(static_cast<uint32_t>(l.owner.size()));
            put(&l.type, 1);
            put(l.op.data(), l.op.size());
            put(l.func.data(), l.func.size());
            put(l.owner.data(), l.owner.size());
        }
    }

    // FLAG_META_INIT (v6): the function the loader calls once to hand labelled
    // classes to their library.
    if (h.flags & FLAG_META_INIT) put_u32(p.meta_init);

    // FLAG_RUNTIME_SLOTS (v6): the writable slot pages and their defaults.
    if (h.flags & FLAG_RUNTIME_SLOTS) {
        put_u32(static_cast<uint32_t>(p.runtime_slots.size()));
        for (const auto& rs : p.runtime_slots) {
            put_u32(rs.owner_func);
            put_u32(rs.dispatch_index);
            put_u32(rs.default_impl);
        }
    }

    // FLAG_CHANGE_SETS (v6): `$load`/`$unload` writes to writable slots.
    if (h.flags & FLAG_CHANGE_SETS) {
        put_u32(static_cast<uint32_t>(p.change_sets.size()));
        for (const auto& cs : p.change_sets) {
            put_u32(cs.owner);
            put_u32(cs.di);
            put_u32(cs.impl);
            put(&cs.at_load, 1);
            put(&cs.kind, 1);
        }
    }

    // FLAG_DATA_SECTION (v6): read-only bytes, referenced by offset.
    if (h.flags & FLAG_DATA_SECTION) {
        put_u32(static_cast<uint32_t>(p.data.size()));
        put(p.data.data(), p.data.size());
    }

    // FLAG_EXPORT_TABLE (v6): an explicit directory, the way a PE export table
    // is explicit. The signatures live in the SIG table; this says what is
    // public and where it landed.
    if (h.flags & FLAG_EXPORT_TABLE) {
        put_u32(export_count(p));
        for (const auto& g : p.sigs) {
            if (!(g.flags & SigDecl::kExported)) continue;
            put_u32(static_cast<uint32_t>(g.name.size()));
            put_u32(g.index);
            put(g.name.data(), g.name.size());
        }
    }

    // FLAG_MODULE_TABLE / FLAG_IMPORT_TABLE (v5): what this module is, and
    // which symbols it still needs. Both are what makes it a linkable library
    // rather than a finished program.
    if (h.flags & FLAG_MODULE_TABLE) {
        const ModuleDecl& mod = p.module;
        put_u32(static_cast<uint32_t>(mod.name.size()));
        put_u32(mod.version_major);
        put_u32(mod.version_minor);
        put_u32(mod.requires_jms);
        put_u32(static_cast<uint32_t>(mod.platform.size()));
        put_u32(static_cast<uint32_t>(mod.deps.size()));
        put(mod.name.data(), mod.name.size());
        put(mod.platform.data(), mod.platform.size());
        for (const auto& d : mod.deps) {
            put_u32(static_cast<uint32_t>(d.size()));
            put(d.data(), d.size());
        }
    }
    // FLAG_FEATURE_TABLE: the subsystems this image NEEDS. Written as a mask
    // plus its textual form, so a `dump` is readable and a linker can compare.
    if (h.flags & FLAG_FEATURE_TABLE) {
        const std::string text = feature_list(p.module.features);
        put_u32(p.module.features);
        put_u32(static_cast<uint32_t>(text.size()));
        put(text.data(), text.size());
    }
    // FLAG_CLASS_LAYOUT: a 4-byte fingerprint of the `.cls` files this image
    // was built with. The loader recomputes it when class files are present,
    // so a stale or hand-edited `.cls` is caught instead of silently changing
    // what a field offset means.
    if (h.flags & FLAG_CLASS_LAYOUT)
        put_u32(class_layout_hash(p.classes));
    // FLAG_ORIGIN_TABLE: "IR + package name". Each IRInst carries a u16 origin
    // id in reserved[0..1]; this table maps the id to the qualified name and
    // line the programmer actually wrote.
    if (h.flags & FLAG_ORIGIN_TABLE) {
        put_u32(static_cast<uint32_t>(p.origins.size()));
        for (const auto& o : p.origins) {
            put_u32(static_cast<uint32_t>(o.name.size()));
            put_u32(o.line);
            put(o.name.data(), o.name.size());
        }
    }
    if (h.flags & FLAG_IMPORT_TABLE) {
        put_u32(static_cast<uint32_t>(p.imports.size()));
        for (const auto& im : p.imports) {
            put_u32(static_cast<uint32_t>(im.name.size()));
            put_u32(static_cast<uint32_t>(im.sig.size()));
            put_u32(im.virtual_index);
            put_u32(static_cast<uint32_t>(im.params.size()));
            put(&im.ret, 1);
            put(im.name.data(), im.name.size());
            put(im.sig.data(), im.sig.size());
            if (!im.params.empty()) put(im.params.data(), im.params.size());
        }
    }

    // FLAG_HOOK_TABLE: `@edit` / `@add` patches, applied by JER before entry.
    if (h.flags & FLAG_HOOK_TABLE) {
        put_u32(static_cast<uint32_t>(p.hooks.size()));
        for (const auto& k : p.hooks) {
            put_u32(static_cast<uint32_t>(k.object.size()));
            put_u32(static_cast<uint32_t>(k.member.size()));
            put_u32(static_cast<uint32_t>(k.cond.size()));
            put(&k.is_edit, sizeof(k.is_edit));
            put(k.object.data(), k.object.size());
            put(k.member.data(), k.member.size());
            put(k.cond.data(), k.cond.size());
        }
    }

    uint64_t hash = hash_msrt(buf.data(), buf.size());
    std::memcpy(buf.data() + HASH_FIELD_OFFSET, &hash, sizeof(hash));
    return buf;
}

void write_msrt(const Program& p, const std::string& path) {
    const std::vector<uint8_t> buf = build_image(p);
    std::ofstream out(path, std::ios::binary);
    if (!out) throw JmsError("cannot open for writing: " + path);
    out.write(reinterpret_cast<const char*>(buf.data()),
              static_cast<std::streamsize>(buf.size()));
    if (!out) throw JmsError("write failed: " + path);
}

// Shared invariant check for both frontends (.msa assemble and .jms compile).
bool validate_program(const Program& p, std::string* err) {
    auto bad = [&](const std::string& why) {
        if (err) *err = why;
        return false;
    };
    if (p.functions.empty() && p.placeholders.empty())
        return bad("program has no functions");
    if (p.entry_index >= p.functions.size() && !p.is_library)
        return bad("entry index out of range");
    for (size_t i = 0; i < p.functions.size(); ++i) {
        const Function& f = p.functions[i];
        for (size_t pc = 0; pc < f.insts.size(); ++pc) {
            const IRInst& in = f.insts[pc];
            if (in.opcode == IR_CALL || in.opcode == IR_DISPATCH) {
                // Imported modules use virtual call indices resolved at link
                // time, so only bound calls can be range-checked here.
                if (in.imm < 0 ||
                    (p.imports.empty() &&
                     static_cast<size_t>(in.imm) >=
                         p.functions.size() + p.placeholders.size()))
                    return bad("function " + std::to_string(i) + " inst " +
                               std::to_string(pc) + ": call target out of range");
            }
        }
    }
    return true;
}

} // namespace jms
