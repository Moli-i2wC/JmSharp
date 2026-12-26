#include "lsp/lsp_bridge.h"

#include "lsp/lsp_layer.h"
#include "lsp/lsp_short.h"
#include "pipe/pipe.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <thread>
#include <vector>

#ifdef _WIN32
#  include <fcntl.h>
#  include <io.h>
#endif

namespace jms {
namespace lsp {
namespace {

// ---------------------------------------------------------------------------
// Minimal JSON-RPC value / parser (no external dependency).
// ---------------------------------------------------------------------------
struct Json {
    enum Type { Null, Bool, Number, String, Array, Object };
    Type type = Null;
    bool b = false;
    double num = 0;
    std::string str;
    std::vector<Json> arr;
    std::map<std::string, Json> obj;

    const Json* get(const std::string& k) const {
        if (type != Object) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    std::string as_str() const { return type == String ? str : std::string(); }
    int as_int() const { return static_cast<int>(num); }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& s) : s_(s) {}
    bool parse(Json& out, std::string* err) {
        ws();
        if (!value(out)) { if (err) *err = "bad JSON at " + std::to_string(p_); return false; }
        ws();
        return true;
    }
private:
    const std::string& s_;
    size_t p_ = 0;
    void ws() { while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\t' ||
                                          s_[p_] == '\r' || s_[p_] == '\n')) ++p_; }
    bool lit(const char* t) {
        const size_t n = std::strlen(t);
        if (s_.compare(p_, n, t) != 0) return false;
        p_ += n;
        return true;
    }
    static void utf8_append(std::string& out, uint32_t cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }
    bool str(Json& out) {
        if (p_ >= s_.size() || s_[p_] != '"') return false;
        ++p_;
        std::string v;
        while (p_ < s_.size()) {
            char c = s_[p_++];
            if (c == '"') { out.type = Json::String; out.str = std::move(v); return true; }
            if (c != '\\') { v += c; continue; }
            if (p_ >= s_.size()) return false;
            char e = s_[p_++];
            switch (e) {
                case '"': v += '"'; break;
                case '\\': v += '\\'; break;
                case '/': v += '/'; break;
                case 'b': v += '\b'; break;
                case 'f': v += '\f'; break;
                case 'n': v += '\n'; break;
                case 'r': v += '\r'; break;
                case 't': v += '\t'; break;
                case 'u': {
                    if (p_ + 4 > s_.size()) return false;
                    uint32_t cp = 0;
                    for (int i = 0; i < 4; ++i) {
                        char h = s_[p_++];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= static_cast<uint32_t>(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= static_cast<uint32_t>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= static_cast<uint32_t>(h - 'A' + 10);
                        else return false;
                    }
                    utf8_append(v, cp);
                    break;
                }
                default: return false;
            }
        }
        return false;
    }
    bool number(Json& out) {
        size_t start = p_;
        if (p_ < s_.size() && s_[p_] == '-') ++p_;
        while (p_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[p_]))) ++p_;
        if (p_ < s_.size() && s_[p_] == '.') {
            ++p_;
            while (p_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[p_]))) ++p_;
        }
        if (start == p_) return false;
        out.type = Json::Number;
        out.num = std::strtod(s_.substr(start, p_ - start).c_str(), nullptr);
        return true;
    }
    bool value(Json& out) {
        ws();
        if (p_ >= s_.size()) return false;
        const char c = s_[p_];
        if (c == '"') return str(out);
        if (c == '{') {
            ++p_; out.type = Json::Object; ws();
            if (p_ < s_.size() && s_[p_] == '}') { ++p_; return true; }
            while (true) {
                ws();
                Json k;
                if (!str(k)) return false;
                ws();
                if (p_ >= s_.size() || s_[p_] != ':') return false;
                ++p_;
                Json v;
                if (!value(v)) return false;
                out.obj[k.str] = std::move(v);
                ws();
                if (p_ < s_.size() && s_[p_] == ',') { ++p_; continue; }
                if (p_ < s_.size() && s_[p_] == '}') { ++p_; return true; }
                return false;
            }
        }
        if (c == '[') {
            ++p_; out.type = Json::Array; ws();
            if (p_ < s_.size() && s_[p_] == ']') { ++p_; return true; }
            while (true) {
                Json v;
                if (!value(v)) return false;
                out.arr.push_back(std::move(v));
                ws();
                if (p_ < s_.size() && s_[p_] == ',') { ++p_; continue; }
                if (p_ < s_.size() && s_[p_] == ']') { ++p_; return true; }
                return false;
            }
        }
        if (lit("true"))  { out.type = Json::Bool; out.b = true; return true; }
        if (lit("false")) { out.type = Json::Bool; out.b = false; return true; }
        if (lit("null"))  { out.type = Json::Null; return true; }
        return number(out);
    }
};

std::string frame(const std::string& json) {
    return "Content-Length: " + std::to_string(json.size()) +
           "\r\nContent-Type: application/vscode-jsonrpc; charset=utf-8\r\n\r\n" + json;
}
std::string response(const std::string& id_json, const std::string& result) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + id_json + ",\"result\":" + result + "}";
}
std::string error_response(const std::string& id_json, int code,
                           const std::string& message) {
    return "{\"jsonrpc\":\"2.0\",\"id\":" + id_json +
           ",\"error\":{\"code\":" + std::to_string(code) + ",\"message\":\"" +
           json_escape(message) + "\"}}";
}
std::string notification(const std::string& method, const std::string& params) {
    return "{\"jsonrpc\":\"2.0\",\"method\":\"" + method + "\",\"params\":" +
           params + "}";
}
std::string rewrite_uri(const std::string& result, const std::string& old_uri,
                        const std::string& new_uri) {
    const std::string target = "\"uri\":\"" + json_escape(old_uri) + "\"";
    const std::string repl = "\"uri\":\"" + json_escape(new_uri) + "\"";
    if (target == repl) return result;
    std::string out = result;
    size_t pos = 0;
    while ((pos = out.find(target, pos)) != std::string::npos) {
        out.replace(pos, target.size(), repl);
        pos += repl.size();
    }
    return out;
}

const char* kCapabilities =
    "{\"textDocumentSync\":1,"
    "\"definitionProvider\":true,\"referencesProvider\":true,"
    "\"hoverProvider\":true,\"documentSymbolProvider\":true,"
    "\"completionProvider\":{\"triggerCharacters\":[\"$\",\"@\",\".\",\":\"]},"
    "\"semanticTokensProvider\":{\"legend\":{\"tokenTypes\":["
    "\"keyword\",\"number\",\"string\",\"function\",\"type\",\"variable\","
    "\"operator\",\"annotation\",\"comment\"],\"tokenModifiers\":[]},"
    "\"full\":true},"
    "\"experimental\":{\"jmsPipe\":true,\"jlsfVersion\":1,"
    "\"jlsfBinaryMethod\":\"jms/shortFile.binary\"}}";

class BridgeSession {
public:
    BridgeSession(pipe::Channel ch, BridgeConfig cfg)
        : ch_(std::move(ch)), cfg_(cfg) {}

    void serve() {
        std::string err;
        uint32_t kind = 0;
        std::string payload;
        while (ch_.recv(kind, payload, &err)) {
            if (kind == pipe::kPing) {
                ch_.send(pipe::kPong, std::string());
                continue;
            }
            if (kind == pipe::kJlsf) {
                ShortFile sf;
                std::string perr;
                const bool ok = parse_short(
                    std::vector<uint8_t>(payload.begin(), payload.end()), sf, &perr);
                send_json(response("null", ok
                    ? short_file_stats_json(sf, payload.size())
                    : ("{\"error\":\"" + json_escape(perr) + "\"}")));
                continue;
            }
            if (kind != pipe::kJsonRpc) continue;
            // Content-Length framed JSON-RPC inside the JMP1 frame.
            size_t p = 0;
            while (p < payload.size()) {
                const size_t hdr = payload.find("\r\n\r\n", p);
                if (hdr == std::string::npos) break;
                size_t len = 0;
                bool have = false;
                size_t hp = p;
                while (hp < hdr) {
                    const size_t eol = payload.find("\r\n", hp);
                    const std::string line = payload.substr(
                        hp, eol == std::string::npos ? std::string::npos : eol - hp);
                    if (line.size() >= 15) {
                        std::string k = line.substr(0, 15);
                        for (char& c : k) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        if (k == "content-length:") {
                            len = static_cast<size_t>(std::strtoul(line.substr(15).c_str(), nullptr, 10));
                            have = true;
                        }
                    }
                    if (eol == std::string::npos) break;
                    hp = eol + 2;
                }
                if (!have) { p = hdr + 4; continue; }
                const size_t total = hdr + 4 + len;
                if (total > payload.size()) break;
                if (!handle(payload.substr(hdr + 4, len))) return;
                p = total;
            }
        }
    }

private:
    pipe::Channel ch_;
    BridgeConfig cfg_;
    std::map<std::string, ShortFile> docs_;

    bool send_json(const std::string& s) {
        return ch_.send(pipe::kJsonRpc, frame(s));
    }
    bool send_jlsf(const ShortFile& sf) {
        const auto bytes = serialize_short(sf);
        return ch_.send(pipe::kJlsf, std::string(bytes.begin(), bytes.end()));
    }

    bool handle(const std::string& msg) {
        Json req;
        std::string jerr;
        if (!JsonParser(msg).parse(req, &jerr))
            return send_json(error_response("null", -32700, "parse error: " + jerr));
        const Json* id = req.get("id");
        const std::string id_json = id ? (id->type == Json::String
                                              ? "\"" + json_escape(id->str) + "\""
                                              : std::to_string(static_cast<long long>(id->num)))
                                       : "null";
        const std::string method = req.get("method") ? req.get("method")->as_str() : "";
        const Json* params = req.get("params");
        if (method == "exit") return false;
        if (method == "$/cancelRequest" || method == "initialized") return true;

        if (method == "initialize")
            return send_json(response(id_json,
                             std::string("{\"capabilities\":") + kCapabilities + "}"));
        if (method == "shutdown") return send_json(response(id_json, "null"));

        if (method == "textDocument/didOpen" || method == "textDocument/didChange") {
            if (!params) return true;
            const Json* td = params->get("textDocument");
            if (!td) return true;
            const std::string uri = td->get("uri") ? td->get("uri")->as_str() : "";
            std::string text;
            if (method == "textDocument/didOpen") {
                const Json* item = td->get("text");
                if (item) text = item->as_str();
            } else {
                const Json* changes = params->get("contentChanges");
                if (changes && !changes->arr.empty()) {
                    const Json* last = &changes->arr.back();
                    if (last->get("text")) text = last->get("text")->as_str();
                }
            }
            AnalyzeOptions opts;
            opts.compile_diagnostics = cfg_.compile_diagnostics;
            ShortFile sf;
            analyze_jms_source(text, uri, sf, opts);
            docs_[uri] = std::move(sf);
            return send_json(notification("textDocument/publishDiagnostics",
                        "{\"uri\":\"" + json_escape(uri) + "\",\"diagnostics\":" +
                        query_short_json(docs_[uri], "diagnostics") + "}"));
        }
        if (method == "textDocument/didClose") {
            if (params && params->get("textDocument"))
                docs_.erase(params->get("textDocument")->get("uri")
                                ? params->get("textDocument")->get("uri")->as_str() : "");
            return true;
        }

        auto doc_from = [&](const Json* p, ShortFile*& sf, std::string& uri) -> bool {
            if (!p || !p->get("textDocument")) return false;
            uri = p->get("textDocument")->get("uri")
                      ? p->get("textDocument")->get("uri")->as_str() : "";
            auto it = docs_.find(uri);
            if (it == docs_.end()) return false;
            sf = &it->second;
            return true;
        };
        auto pos_of = [&](const Json* p, uint32_t& line, uint32_t& col) {
            line = 1; col = 1;
            const Json* pos = p && p->get("position") ? p->get("position") : nullptr;
            if (pos) {
                if (pos->get("line"))      line = static_cast<uint32_t>(pos->get("line")->as_int()) + 1;
                if (pos->get("character")) col = static_cast<uint32_t>(pos->get("character")->as_int()) + 1;
            }
        };
        ShortFile* sf = nullptr;
        std::string uri;
        if (method == "workspace/symbol") {
            std::string o = "[";
            bool first = true;
            for (const auto& kv : docs_) {
                std::string syms = query_short_json(kv.second, "documentSymbol");
                if (syms.size() <= 2) continue;
                if (!first) o += ",";
                first = false;
                o += syms.substr(1, syms.size() - 2);
            }
            return send_json(response(id_json, o + "]"));
        }
        if (!doc_from(params, sf, uri))
            return send_json(error_response(id_json, -32002, "document not opened: " + uri));

        // Custom extension: return the JLSF short file itself as a raw pipe frame.
        if (method == "jms/shortFile.binary")
            return send_jlsf(*sf);

        std::string qkind;
        uint32_t line = 1, col = 1;
        if (method == "textDocument/definition") {
            qkind = "definition"; pos_of(params, line, col);
        } else if (method == "textDocument/references") {
            qkind = "references"; pos_of(params, line, col);
        } else if (method == "textDocument/hover") {
            qkind = "hover"; pos_of(params, line, col);
        } else if (method == "textDocument/completion") {
            qkind = "completion"; pos_of(params, line, col);
        } else if (method == "textDocument/documentSymbol") {
            qkind = "documentSymbol";
        } else if (method == "textDocument/semanticTokens/full") {
            qkind = "semanticTokens";
        } else if (method == "jms/shortFile") {
            return send_json(response(id_json, short_file_stats_json(
                                         *sf, serialize_short(*sf).size())));
        } else {
            return send_json(error_response(id_json, -32601,
                                            "method not found: " + method));
        }
        std::string result = rewrite_uri(query_short_json(*sf, qkind, line, col),
                                         sf->source_path, uri);
        if (qkind == "semanticTokens")
            result = "{\"data\":" + result + "}";
        return send_json(response(id_json, result));
    }
};

inline void put_u32(std::string& b, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        b.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}
inline uint32_t get_u32(const char* p) {
    return static_cast<uint32_t>(static_cast<unsigned char>(p[0])) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[1])) << 8) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[2])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(p[3])) << 24);
}
bool stdin_frame(uint32_t& kind, std::string& payload) {
    char head[16];
    if (std::fread(head, 1, 16, stdin) != 16) return false;
    if (std::memcmp(head, "JMP1", 4) != 0) return false;
    kind = get_u32(head + 4);
    const uint32_t size = get_u32(head + 8);
    const uint32_t crc = get_u32(head + 12);
    if (size > 64u * 1024u * 1024u) return false;
    payload.resize(size);
    if (size && std::fread(&payload[0], 1, size, stdin) != size) return false;
    return pipe::checksum(payload) == crc;
}
bool stdout_frame(uint32_t kind, const std::string& payload) {
    std::string out;
    out.append("JMP1", 4);
    put_u32(out, kind);
    put_u32(out, static_cast<uint32_t>(payload.size()));
    put_u32(out, pipe::checksum(payload));
    out.append(payload);
    return std::fwrite(out.data(), 1, out.size(), stdout) == out.size() &&
           std::fflush(stdout) == 0;
}

} // namespace

int run_lsp_bridge(const BridgeConfig& cfg, std::string* error) {
    pipe::Server srv;
    std::string err;
    if (!srv.open(cfg.name, &err)) {
        if (error) *error = err;
        return 1;
    }
    std::cerr << "[jms-lsp] pipe " << srv.endpoint() << " (JMP1 / JLSF v1)\n";
    if (cfg.once) {
        pipe::Channel ch = srv.accept(&err);
        if (!ch.valid()) {
            if (error) *error = err;
            return 1;
        }
        BridgeSession(std::move(ch), cfg).serve();
        return 0;
    }
    while (true) {
        pipe::Channel ch = srv.accept(&err);
        if (!ch.valid()) {
            if (!srv.open(cfg.name, &err)) {
                if (error) *error = err;
                return 1;
            }
            continue;
        }
        // Prepare a fresh pipe instance for the next client. Already-connected
        // channels keep their own handle (POSIX unlink does not affect them).
        if (!srv.open(cfg.name, &err)) {
            if (error) *error = err;
            return 1;
        }
        BridgeConfig c = cfg;
        std::thread([c, p = std::move(ch)]() mutable {
            BridgeSession(std::move(p), c).serve();
        }).detach();
    }
}

int run_lsp_pipe_client(const std::string& name, std::string* error) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    pipe::Channel ch;
    std::string err;
    if (!pipe::connect(name, ch, &err)) {
        if (error) *error = err;
        return 1;
    }
    // Single reader on the pipe handle: send one frame, then drain any
    // notifications before the matching reply. Avoids concurrent ReadFile /
    // WriteFile on the same Windows named-pipe HANDLE.
    uint32_t kind = 0;
    std::string payload;
    while (stdin_frame(kind, payload)) {
        if (!ch.send(kind, payload)) break;
        bool is_request = kind == pipe::kJsonRpc &&
                          payload.find("\"id\"") != std::string::npos;
        if (kind == pipe::kPing || is_request) {
            for (;;) {
                uint32_t rk = 0;
                std::string rp;
                if (!ch.recv(rk, rp)) return 0;
                if (!stdout_frame(rk, rp)) return 0;
                if (kind == pipe::kPing && rk == pipe::kPong) break;
                if (is_request && (rk != pipe::kJsonRpc ||
                                   rp.find("\"id\"") != std::string::npos))
                    break;
            }
        }
    }
    return 0;
}

} // namespace lsp
} // namespace jms
