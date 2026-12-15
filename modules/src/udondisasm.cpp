#include "udondisasm.hpp"
#include "obf.hpp"

#include "il2cpp.hpp"
#include "log.hpp"
#include "udon.hpp"
#include "unity.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace VRCA {

namespace {

constexpr uint32_t kMaxBytes = 4u << 20;        // 4 MB of bytecode is a million instructions: plenty
constexpr uint32_t kHalt = 0xFFFFFFFCu;          // UdonSharp's "jump to the end" = stop

enum Op : uint32_t { NOP = 0, PUSH = 1, POP = 2, JUMP_IF_FALSE = 4, JUMP = 5, EXTERN = 6, ANNOTATION = 7, JUMP_INDIRECT = 8, COPY = 9 };

void* FieldUp(void* obj, char const* name) {
    for (void* k = obj ? Il2::ClassOfObject(obj) : nullptr; k; k = Il2::ClassParent(k))
        if (void* f = Il2::FindField(k, name)) return f;
    return nullptr;
}
void* RefField(void* obj, char const* name) {
    void* f = FieldUp(obj, name);
    int off = f ? Il2::FieldOffsetOf(f) : -1;
    return off > 0 ? *reinterpret_cast<void**>(static_cast<char*>(obj) + off) : nullptr;
}
void* MethodUp(void* obj, char const* name, int argc) {
    for (void* k = obj ? Il2::ClassOfObject(obj) : nullptr; k; k = Il2::ClassParent(k))
        if (void* m = Il2::FindMethodIn(k, name, argc)) return m;
    return nullptr;
}
bool IsArrayClass(void* k) {
    char const* n = k ? Il2::ClassName(k) : nullptr;
    size_t len = n ? std::strlen(n) : 0;
    return len >= 2 && n[len - 2] == '[' && n[len - 1] == ']';
}
// An ImmutableArray comes back boxed: its one field, right after the header, is the real array.
void* Unwrap(void* maybe) {
    if (!maybe) return nullptr;
    if (IsArrayClass(Il2::ClassOfObject(maybe))) return maybe;
    void* inner = *reinterpret_cast<void**>(static_cast<char*>(maybe) + 0x10);
    return inner && IsArrayClass(Il2::ClassOfObject(inner)) ? inner : nullptr;
}
std::string Clip(std::string s, size_t cap) {
    for (char& c : s) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    if (s.size() > cap) s = s.substr(0, cap) + "...";
    return s;
}
std::string Hex4(uint32_t a) {
    char b[16];
    std::snprintf(b, sizeof b, "%04X", a);
    return b;
}
std::string Float(float f) {
    char b[32];
    std::snprintf(b, sizeof b, "%g", static_cast<double>(f));
    return b;
}

// The program being read: its heap and symbol table, with what was already looked up.
struct Ctx {
    void* behaviour = nullptr;
    void* heapArr = nullptr;
    int heapLen = 0;
    void* symTable = nullptr;
    void* hasSym = nullptr;
    void* getSym = nullptr;
    std::unordered_map<uint32_t, std::string> symbols;

    std::string Symbol(uint32_t addr) {
        if (auto it = symbols.find(addr); it != symbols.end()) return it->second;
        std::string s;
        if (symTable && hasSym && getSym) {
            uint32_t a = addr;
            void* args[1] = { &a };
            void* has = Il2::Invoke(hasSym, symTable, args);
            if (has && !Il2::LastException() && *reinterpret_cast<unsigned char*>(static_cast<char*>(has) + 0x10)) {
                void* str = Il2::Invoke(getSym, symTable, args);
                if (!Il2::LastException()) s = Il2::ReadString(str);
            }
        }
        symbols[addr] = s;
        return s;
    }

    void* Box(uint32_t addr) const {
        return (heapArr && static_cast<int>(addr) < heapLen) ? Il2::ArrayAt(heapArr, static_cast<int>(addr)) : nullptr;
    }

    // A heap slot's value as text (the StrongBox<T>'s Value field, read by its declared type).
    std::string Value(uint32_t addr, bool* isExtern = nullptr) {
        void* box = Box(addr);
        if (!box) return "(empty)";
        void* f = FieldUp(box, OBF("Value"));
        int off = f ? Il2::FieldOffsetOf(f) : -1;
        void* fc = f ? Il2::FieldClass(f) : nullptr;
        if (off <= 0 || !fc) return "?";
        char const* p = static_cast<char const*>(box) + off;
        std::string tn = Il2::ClassName(fc) ? Il2::ClassName(fc) : "";
        if (Il2::ClassIsValueType(fc)) {
            if (tn == "Boolean") return *reinterpret_cast<unsigned char const*>(p) ? "true" : "false";
            if (tn == "Int32") return std::to_string(*reinterpret_cast<int32_t const*>(p));
            if (tn == "UInt32") return std::to_string(*reinterpret_cast<uint32_t const*>(p));
            if (tn == "Int64") return std::to_string(*reinterpret_cast<int64_t const*>(p));
            if (tn == "UInt64") return std::to_string(*reinterpret_cast<uint64_t const*>(p));
            if (tn == "Int16") return std::to_string(*reinterpret_cast<int16_t const*>(p));
            if (tn == "UInt16") return std::to_string(*reinterpret_cast<uint16_t const*>(p));
            if (tn == "Byte") return std::to_string(*reinterpret_cast<uint8_t const*>(p));
            if (tn == "SByte") return std::to_string(*reinterpret_cast<int8_t const*>(p));
            if (tn == "Single") return Float(*reinterpret_cast<float const*>(p));
            if (tn == "Double") { char b[40]; std::snprintf(b, sizeof b, "%g", *reinterpret_cast<double const*>(p)); return b; }
            if (tn == "Char") { char c = *reinterpret_cast<char const*>(p); return std::string("'") + (c >= 32 && c < 127 ? std::string(1, c) : "?") + "'"; }
            if (tn == "Vector2" || tn == "Vector3" || tn == "Vector4" || tn == "Quaternion" || tn == "Color") {
                int n = tn == "Vector2" ? 2 : tn == "Vector3" ? 3 : 4;
                std::string o = tn + "(";
                for (int i = 0; i < n; ++i) o += (i ? ", " : "") + Float(reinterpret_cast<float const*>(p)[i]);
                return o + ")";
            }
            void* fit = nullptr;   // an enum: its underlying int
            if (void* vf = Il2::NextField(fc, &fit); vf && Il2::FieldName(vf) && std::strcmp(Il2::FieldName(vf), "value__") == 0)
                return tn + "(" + std::to_string(*reinterpret_cast<int32_t const*>(p)) + ")";
            return tn;
        }
        void* obj = *reinterpret_cast<void* const*>(p);
        if (!obj) return "null";
        void* k = Il2::ClassOfObject(obj);
        std::string cn = k && Il2::ClassName(k) ? Il2::ClassName(k) : "?";
        if (cn == "String") return "\"" + Clip(Il2::ReadString(obj), 80) + "\"";
        if (cn == "CachedUdonExternDelegate") {
            if (isExtern) *isExtern = true;
            return Il2::ReadString(RefField(obj, OBF("externSignature")));
        }
        if (cn == "RuntimeType") {
            static auto fromSys = reinterpret_cast<void* (*)(void*)>(Il2::Export("il2cpp_class_from_system_type"));
            void* tk = fromSys ? fromSys(obj) : nullptr;
            return std::string("typeof(") + (tk && Il2::ClassName(tk) ? Il2::ClassName(tk) : "?") + ")";
        }
        if (IsArrayClass(k)) return cn.substr(0, cn.size() - 2) + "[" + std::to_string(Il2::ArrayLength(obj)) + "]";
        for (void* c = k; c; c = Il2::ClassParent(c))
            if (char const* n = Il2::ClassName(c); n && std::strcmp(n, "Object") == 0 && Il2::ClassNamespace(c) &&
                                                    std::strcmp(Il2::ClassNamespace(c), "UnityEngine") == 0)
                return Unity::IsAlive(obj) ? cn + " \"" + Clip(Unity::Name(obj), 40) + "\"" : cn + " (destroyed)";
        return cn;
    }

    // An operand as a person reads it: a constant by its value, "this" for the script's own objects, else the name.
    std::string Operand(uint32_t addr) {
        std::string s = Symbol(addr);
        if (s.empty()) return "[" + Hex4(addr) + "]";
        if (s.rfind("__const_", 0) == 0) return Value(addr);
        if (s.rfind("__this_", 0) == 0) {
            if (s.find("GameObject") != std::string::npos) return "this.gameObject";
            if (s.find("Transform") != std::string::npos) return "this.transform";
            return "this";
        }
        return s;
    }
};

// "UnityEngineGameObject.__SetActive__SystemBoolean__SystemVoid" -> type GameObject, method SetActive, returns void.
std::string PrettyType(std::string t) {
    for (char const* pre : { "UnityEngineUI", "UnityEngine", "VRCSDKBase", "VRCSDK3Components", "VRCSDK3Video", "VRCUdonCommonInterfaces",
                             "VRCUdon", "VRCEconomy", "TMPro", "System" })
        if (t.rfind(pre, 0) == 0 && t.size() > std::strlen(pre)) { t = t.substr(std::strlen(pre)); break; }
    return t;
}
struct Sig { std::string type, method, ret; bool ok = false; };
Sig ParseSig(std::string const& s) {
    Sig g;
    size_t dot = s.find(".__");
    if (dot == std::string::npos) return g;
    g.type = PrettyType(s.substr(0, dot));
    // "SetActive__SystemBoolean__SystemVoid": the method, then the parameter types, the return type last
    std::vector<std::string> parts;
    std::string rest = s.substr(dot + 3);
    for (size_t at = 0;;) {
        size_t sep = rest.find("__", at);
        parts.push_back(rest.substr(at, sep == std::string::npos ? std::string::npos : sep - at));
        if (sep == std::string::npos) break;
        at = sep + 2;
    }
    g.method = parts.front();
    if (parts.size() >= 2) g.ret = parts.back();
    g.ok = true;
    return g;
}

}   // namespace

bool UdonDisasm::Read(void* ub, Program& p) {
    p = Program{};
    if (!ub || !Unity::IsAlive(ub)) { p.error = "the script is gone"; return false; }
    void* prog = RefField(ub, OBF("_program"));
    if (!prog) { p.error = "this script has not loaded its program"; return false; }
    void* code = RefField(prog, OBF("<ByteCode>k__BackingField"));
    void* heap = RefField(prog, OBF("<Heap>k__BackingField"));
    void* syms = RefField(prog, OBF("<SymbolTable>k__BackingField"));
    void* entries = RefField(prog, OBF("<EntryPoints>k__BackingField"));
    if (!code) { p.error = "the program has no bytecode"; return false; }

    Ctx c;
    c.behaviour = ub;
    c.heapArr = heap ? RefField(heap, OBF("_heap")) : nullptr;
    c.heapLen = Il2::ArrayLength(c.heapArr);
    c.symTable = syms;
    c.hasSym = syms ? MethodUp(syms, OBF("HasSymbolForAddress"), 1) : nullptr;
    c.getSym = syms ? MethodUp(syms, OBF("GetSymbolFromAddress"), 1) : nullptr;
    p.heap = c.heapLen;

    // the program's class name, when UdonSharp left it in a symbol
    for (std::string const& s : UdonModule::ProgramSymbols(ub)) {
        ++p.symbols;
        if (p.name.empty() && (s == "__refl_typename" || s == "__refl_const_intnl_udonTypeName")) p.name = UdonModule::VariableText(ub, s);
    }

    // entry points: event -> address
    std::map<uint32_t, std::string> entryAt;
    if (entries) {
        void* getAll = MethodUp(entries, OBF("GetSymbols"), 0);
        void* addrOf = MethodUp(entries, OBF("GetAddressFromSymbol"), 1);
        void* arr = getAll ? Unwrap(Il2::Invoke(getAll, entries, nullptr)) : nullptr;
        int n = std::min(Il2::ArrayLength(arr), 4000);
        for (int i = 0; i < n && addrOf; ++i) {
            void* str = Il2::ArrayAt(arr, i);
            std::string name = Il2::ReadString(str);
            if (name.empty()) continue;
            void* a[1] = { str };
            void* r = Il2::Invoke(addrOf, entries, a);
            if (!r || Il2::LastException()) continue;
            uint32_t addr = *reinterpret_cast<uint32_t*>(static_cast<char*>(r) + 0x10);
            entryAt[addr] = entryAt.count(addr) ? entryAt[addr] + ", " + name : name;
            p.entries.emplace_back(name, addr);
        }
        std::sort(p.entries.begin(), p.entries.end(), [](auto const& a, auto const& b) { return a.second < b.second; });
    }

    uint32_t len = static_cast<uint32_t>(std::max(0, Il2::ArrayLength(code)));
    if (len > kMaxBytes) len = kMaxBytes;
    p.bytes = static_cast<int>(len);
    unsigned char const* bc = reinterpret_cast<unsigned char const*>(code) + 0x20;
    auto word = [&](uint32_t at) -> uint32_t {
        return (uint32_t(bc[at]) << 24) | (uint32_t(bc[at + 1]) << 16) | (uint32_t(bc[at + 2]) << 8) | uint32_t(bc[at + 3]);
    };

    // pass 1: the instructions and every jump target
    struct Ins { uint32_t at, op, arg; bool hasArg; };
    std::vector<Ins> ins;
    std::set<uint32_t> targets;
    for (uint32_t pc = 0; pc + 4 <= len;) {
        uint32_t op = word(pc);
        bool hasArg = op == PUSH || op == JUMP_IF_FALSE || op == JUMP || op == EXTERN || op == ANNOTATION || op == JUMP_INDIRECT;
        if (op > COPY || op == 3) { p.error = "unknown opcode " + std::to_string(op) + " at " + Hex4(pc) + ": the listing stops there"; break; }
        if (hasArg && pc + 8 > len) break;
        Ins i{ pc, op, hasArg ? word(pc + 4) : 0u, hasArg };
        if ((op == JUMP || op == JUMP_IF_FALSE) && i.arg != kHalt) targets.insert(i.arg);
        ins.push_back(i);
        pc += hasArg ? 8 : 4;
    }
    p.instructions = static_cast<int>(ins.size());

    // pass 2: the raw listing and the folded one
    std::vector<std::string> pending;          // operands pushed and not consumed yet
    uint32_t pendingAt = 0;
    auto flush = [&]() {
        for (auto const& o : pending) p.lines.push_back({ pendingAt, "push " + o, Line::Code });
        pending.clear();
    };
    auto label = [](uint32_t a) { return "L_" + Hex4(a); };
    for (auto const& i : ins) {
        if (entryAt.count(i.at) || targets.count(i.at)) {
            flush();
            if (auto e = entryAt.find(i.at); e != entryAt.end()) p.lines.push_back({ i.at, e->second + ":", Line::Entry });
            else p.lines.push_back({ i.at, label(i.at) + ":", Line::Label });
        }
        std::string raw;
        switch (i.op) {
        case NOP: raw = "NOP"; break;
        case PUSH: {
            std::string o = c.Operand(i.arg);
            raw = "PUSH " + Hex4(i.arg) + "  " + o;
            if (pending.empty()) pendingAt = i.at;
            pending.push_back(o);
            break;
        }
        case POP:
            raw = "POP";
            if (!pending.empty()) pending.pop_back();
            else p.lines.push_back({ i.at, "pop", Line::Code });
            break;
        case COPY: {
            raw = "COPY";
            if (pending.size() >= 2) {
                std::string dst = pending.back(); pending.pop_back();
                std::string src = pending.back(); pending.pop_back();
                flush();
                p.lines.push_back({ i.at, dst + " = " + src, Line::Copy });
            } else { flush(); p.lines.push_back({ i.at, "copy", Line::Copy }); }
            break;
        }
        case JUMP_IF_FALSE: {
            raw = "JUMP_IF_FALSE " + Hex4(i.arg);
            std::string cond = pending.empty() ? std::string("?") : pending.back();
            if (!pending.empty()) pending.pop_back();
            flush();
            p.lines.push_back({ i.at, "if not " + cond + "  goto " + label(i.arg), Line::Flow });
            break;
        }
        case JUMP:
            raw = "JUMP " + Hex4(i.arg);
            flush();
            p.lines.push_back({ i.at, i.arg == kHalt ? std::string("end") : "goto " + label(i.arg), Line::Flow });
            break;
        case JUMP_INDIRECT: {
            std::string o = c.Operand(i.arg);
            raw = "JUMP_INDIRECT " + Hex4(i.arg) + "  " + o;
            flush();
            p.lines.push_back({ i.at, o.find("returnJump") != std::string::npos ? std::string("return") : "goto [" + o + "]", Line::Flow });
            break;
        }
        case EXTERN: {
            bool cached = false;
            std::string sig = c.Value(i.arg, &cached);
            if (sig.size() >= 2 && sig.front() == '"' && sig.back() == '"') sig = sig.substr(1, sig.size() - 2);
            ++p.externs;
            raw = "EXTERN " + Hex4(i.arg) + "  " + sig;
            Sig g = ParseSig(sig);
            std::string call;
            std::vector<std::string> args = pending;
            pending.clear();
            std::string result;
            if (g.ok && !g.ret.empty() && g.ret != "SystemVoid" && !args.empty()) { result = args.back(); args.pop_back(); }
            std::string joined;
            for (auto const& a : args) joined += (joined.empty() ? "" : ", ") + a;
            call = (g.ok ? g.type + "." + g.method : sig) + "(" + joined + ")";
            p.lines.push_back({ i.at, result.empty() ? call : result + " = " + call, Line::Call });
            break;
        }
        case ANNOTATION:
            raw = "ANNOTATION " + Hex4(i.arg);
            break;
        default: break;
        }
        p.raw.push_back({ i.at, raw, Line::Code });
    }
    flush();
    Log::Writef("Info", OBF("[DevExplorer] Udon code of '%s': %d instructions, %d entry points, %d externs."),
                Unity::Name(Unity::GameObjectOf(ub)).c_str(), p.instructions, static_cast<int>(p.entries.size()), p.externs);
    return true;
}

std::string UdonDisasm::Text(Program const& p, void* ub) {
    std::string o = "=== UDON PROGRAM: " + (p.name.empty() ? std::string("(no class name)") : p.name) + " on " +
                    (ub && Unity::IsAlive(ub) ? Unity::Name(Unity::GameObjectOf(ub)) : std::string("?")) + " ===\n";
    o += std::to_string(p.instructions) + " instructions, " + std::to_string(p.bytes) + " bytes, " + std::to_string(p.heap) + " heap slots, " +
         std::to_string(p.symbols) + " symbols, " + std::to_string(p.externs) + " extern calls\n";
    if (!p.error.empty()) o += "note: " + p.error + "\n";
    o += "\n--- ENTRY POINTS ---\n";
    for (auto const& e : p.entries) o += "  " + Hex4(e.second) + "  " + e.first + "\n";
    o += "\n--- CODE (pushes folded into the instruction that uses them) ---\n";
    for (auto const& l : p.lines) {
        bool head = l.kind == Line::Entry || l.kind == Line::Label;
        o += (head ? "\n" : "  ") + Hex4(l.addr) + (head ? "  " : "    ") + l.text + "\n";
    }
    o += "\n--- RAW INSTRUCTIONS ---\n";
    for (auto const& l : p.raw) o += "  " + Hex4(l.addr) + "  " + l.text + "\n";
    return o;
}

}   // namespace VRCA
