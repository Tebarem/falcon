#include "wgsl.h"

#include <algorithm>
#include <cctype>
#include <map>
#include <regex>
#include <set>

namespace fxwgsl {

const std::vector<Macro>& macros()
{
    static const std::vector<Macro> list = {
        {"FALCON_WGSL", "1"},
        {"SV_PrimitiveID", "FX_PRIMITIVE"},
        {"SV_ClipDistance0", "FX_CLIPA"},
        {"SV_ClipDistance1", "FX_CLIPB"},
        {"SV_ClipDistance2", "FX_CLIPC"},
        {"SV_ClipDistance3", "FX_CLIPD"},
        {"InterlockedAdd", "fxInterlockedAdd"},
        {"InterlockedOr", "fxInterlockedOr"},
        {"InterlockedMin", "fxInterlockedMin"},
        {"InterlockedMax", "fxInterlockedMax"},
        {"InterlockedCompareExchange", "fxInterlockedCompareExchange"},
    };
    return list;
}

const char* const kAtomicsModuleName = "fx_wgsl_atomics";
// The buffer forms are methods (counters.InterlockedAdd(address, value, old)), the others take a groupshared uint.
// A weak compare-exchange may fail for no reason, so it is tried again while the value is still the expected one.
const char* const kAtomicsModule = R"SLANG(
#define FX_BUFFER_OP(NAME, BUFFER, SHARED)                                                          \
    uint fxBuffer##NAME(RWByteAddressBuffer b, uint address, uint value)                           \
    {                                                                                              \
        __target_switch                                                                            \
        {                                                                                          \
        case wgsl: __intrinsic_asm BUFFER;                                                         \
        }                                                                                          \
    }                                                                                              \
    uint fxShared##NAME(__ref uint cell, uint value)                                               \
    {                                                                                              \
        __target_switch                                                                            \
        {                                                                                          \
        case wgsl: __intrinsic_asm SHARED;                                                         \
        }                                                                                          \
    }                                                                                              \
    public void fxInterlocked##NAME(__ref uint cell, uint value) { fxShared##NAME(cell, value); }  \
    public void fxInterlocked##NAME(__ref uint cell, uint value, out uint old) { old = fxShared##NAME(cell, value); }

FX_BUFFER_OP(Add, "atomicAdd(&($0[($1)/4u]), ($2))", "atomicAdd(FX_CELL($0), ($1))")
FX_BUFFER_OP(Or, "atomicOr(&($0[($1)/4u]), ($2))", "atomicOr(FX_CELL($0), ($1))")
FX_BUFFER_OP(Min, "atomicMin(&($0[($1)/4u]), ($2))", "atomicMin(FX_CELL($0), ($1))")
FX_BUFFER_OP(Max, "atomicMax(&($0[($1)/4u]), ($2))", "atomicMax(FX_CELL($0), ($1))")

uint fxExchanged(RWByteAddressBuffer b, uint address, uint expected, uint value)
{
    __target_switch
    {
    case wgsl: __intrinsic_asm "select(0u, 1u, atomicCompareExchangeWeak(&($0[($1)/4u]), ($2), ($3)).exchanged)";
    }
}

uint fxValueAt(RWStructuredBuffer<uint> b, uint index)
{
    __target_switch
    {
    case wgsl: __intrinsic_asm "atomicLoad(&($0[$1]))";
    }
}
uint fxExchangedAt(RWStructuredBuffer<uint> b, uint index, uint expected, uint value)
{
    __target_switch
    {
    case wgsl: __intrinsic_asm "select(0u, 1u, atomicCompareExchangeWeak(&($0[$1]), ($2), ($3)).exchanged)";
    }
}
public extension RWStructuredBuffer<uint>
{
    public void fxExchangeIf(uint index, uint expected, uint value, out uint old)
    {
        for (;;)
        {
            old = fxValueAt(this, index);
            if (old != expected || fxExchangedAt(this, index, expected, value) != 0)
                return;
        }
    }
}
// Of a groupshared variable, the same for all threads by WGSL's rules. (a barrier, as well)
public uint fxUniformLoad(__constref groupshared uint cell)
{
    __target_switch
    {
    case wgsl: __intrinsic_asm "workgroupUniformLoad(FX_CELL($0))";
    }
}

public extension RWByteAddressBuffer
{
    public void fxInterlockedAdd(uint address, uint value) { fxBufferAdd(this, address, value); }
    public void fxInterlockedAdd(uint address, uint value, out uint old) { old = fxBufferAdd(this, address, value); }
    public void fxInterlockedOr(uint address, uint value) { fxBufferOr(this, address, value); }
    public void fxInterlockedOr(uint address, uint value, out uint old) { old = fxBufferOr(this, address, value); }
    public void fxInterlockedMin(uint address, uint value) { fxBufferMin(this, address, value); }
    public void fxInterlockedMin(uint address, uint value, out uint old) { old = fxBufferMin(this, address, value); }
    public void fxInterlockedMax(uint address, uint value) { fxBufferMax(this, address, value); }
    public void fxInterlockedMax(uint address, uint value, out uint old) { old = fxBufferMax(this, address, value); }
    public void fxInterlockedCompareExchange(uint address, uint expected, uint value, out uint old)
    {
        for (;;)
        {
            old = fxBufferOr(this, address, 0);
            if (old != expected || fxExchanged(this, address, expected, value) != 0)
                return;
        }
    }
}
)SLANG";

std::string source(const std::string& text, Hints& hints, bool kernels)
{
    static const std::map<std::string, std::string> kFormats = {
        {"r8", "r8unorm"},          {"rg8", "rg8unorm"},        {"rgba8", "rgba8unorm"},     {"r16f", "r16float"},
        {"rg16f", "rg16float"},     {"rgba16f", "rgba16float"}, {"r32f", "r32float"},        {"rg32f", "rg32float"},
        {"rgba32f", "rgba32float"}, {"r32ui", "r32uint"},       {"rg32ui", "rg32uint"},      {"rgba32ui", "rgba32uint"},
    };
    static const std::regex kFormat(R"re(\[format\("(\w+)"\)\]\s*(RWTexture\w+\s*<[^>]*>\s+(\w+)))re");
    static const std::regex kPrimitive(R"(uint\s+(\w+)\s*:\s*SV_PrimitiveID)");
    static const std::regex kClip(R"(float\s+(\w+)\s*:\s*SV_ClipDistance(\d))");
    std::string out;
    size_t at = 0;
    for (std::sregex_iterator i(text.begin(), text.end(), kFormat), end; i != end; ++i) {
        const auto f = kFormats.find((*i)[1]);
        hints.formats.emplace_back((*i)[3], f == kFormats.end() ? std::string() : f->second);
        out.append(text, at, size_t(i->position()) - at);
        out += (*i)[2];  // (without the format: Slang refuses read-write ones outside WebGPU's core)
        at = size_t(i->position()) + size_t(i->length());
    }
    out.append(text, at);
    std::smatch m;
    if (std::regex_search(text, m, kPrimitive))
        hints.primitive = m[1];
    static const std::regex kDepth(R"(float\s+(\w+)\s*\([^{;]*\)\s*:\s*SV_Depth)");
    for (std::sregex_iterator i(text.begin(), text.end(), kDepth), end; i != end; ++i)
        hints.depth.push_back((*i)[1]);
    for (std::sregex_iterator i(text.begin(), text.end(), kClip), end; i != end; ++i) {
        const size_t index = size_t((*i)[2].str()[0] - '0');
        if (hints.clip.size() <= index)
            hints.clip.resize(index + 1);
        hints.clip[index] = (*i)[1];
    }
    if (kernels || out.find("Interlocked") != std::string::npos)
        out = std::string("import ") + kAtomicsModuleName + ";\n#line 1\n" + out;
    return out;
}

namespace {

bool isWord(char c)
{
    return std::isalnum((unsigned char)c) || c == '_';
}

// The index after the bracket that closes the one at `open`.
size_t closing(const std::string& s, size_t open)
{
    const char a = s[open], b = a == '[' ? ']' : a == '(' ? ')' : '}';
    int depth = 0;
    for (size_t i = open; i < s.size(); ++i) {
        depth += s[i] == a ? 1 : s[i] == b ? -1 : 0;
        if (!depth)
            return i + 1;
    }
    return std::string::npos;
}

// Slang's name for what the source calls `name`: name_0.
bool named(const std::string& emitted, const std::string& name)
{
    return emitted.size() > name.size() + 1 && emitted.compare(0, name.size(), name) == 0 && emitted[name.size()] == '_' &&
           std::all_of(emitted.begin() + std::ptrdiff_t(name.size()) + 1, emitted.end(),
                       [](unsigned char c) { return std::isdigit(c); });
}

// Every use of the atomic variable `name` that is not already an atomic's operand becomes atomicLoad or atomicStore.
bool atomicUses(std::string& s, const std::string& name, bool array)
{
    std::string out;
    size_t at = 0;
    for (;;) {
        size_t i = s.find(name, at);
        while (i != std::string::npos && ((i > 0 && isWord(s[i - 1])) || isWord(s[i + name.size()])))
            i = s.find(name, i + 1);
        if (i == std::string::npos)
            break;
        size_t end = i + name.size();
        if (s.compare(end, 2, " :") == 0) {  // its declaration
            out.append(s, at, end - at);
            at = end;
            continue;
        }
        if (array) {
            if (s[end] != '[')
                return false;  // (the whole array: passed on or measured)
            end = closing(s, end);
            if (end == std::string::npos)
                return false;
        }
        size_t before = i;
        while (before > 0 && (s[before - 1] == '(' || s[before - 1] == ' '))
            --before;
        const bool operand = before > 0 && s[before - 1] == '&' && (before < 2 || s[before - 2] != '&');
        out.append(s, at, i - at);
        std::string cell = s.substr(i, end - i);
        // (an index may use the variable itself)
        if (array) {
            std::string index = cell.substr(name.size());
            if (!atomicUses(index, name, true))
                return false;
            cell = name + index;
        }
        size_t next = end;
        while (next < s.size() && s[next] == ' ')
            ++next;
        if (operand) {
            out += cell;
            at = end;
        } else if (s[next] == '=' && s[next + 1] != '=') {
            const size_t semicolon = s.find(';', next);
            std::string value = s.substr(next + 1, semicolon - next - 1);
            if (!atomicUses(value, name, array))
                return false;
            out += "atomicStore(&" + cell + "," + value + ")";
            at = semicolon;
        } else {
            out += "atomicLoad(&" + cell + ")";
            at = end;
        }
    }
    out.append(s, at);
    s = std::move(out);
    return true;
}

void replaceAll(std::string& s, const std::string& from, const std::string& to)
{
    for (size_t i = 0; (i = s.find(from, i)) != std::string::npos; i += to.size())
        s.replace(i, from.size(), to);
}

}  // namespace

bool fix(std::string& code, const Hints& hints, unsigned resourceSet, unsigned samplers, bool fragment, std::string& why)
{
    // Slang gives a __ref argument as a pointer or as the variable itself.
    for (size_t i; (i = code.find("FX_CELL(")) != std::string::npos;) {
        const size_t end = closing(code, i + 7);
        std::string cell = code.substr(i + 8, end - i - 9);
        while (!cell.empty() && cell.front() == '(' && closing(cell, 0) == cell.size())
            cell = cell.substr(1, cell.size() - 2);
        code.replace(i, end - i, cell.front() == '&' ? cell : "&" + cell);
    }

    // Or it copies the variable in and out around the call.
    static const std::regex kCopied(
        R"( *var (\w+) : u32 = ([^\n]*);\n( *(?:var \w+ : u32 = )?\(?(?:atomic\w+|workgroupUniformLoad)\(&)\1\b([^\n]*\n)( *([^\n]*) = \1;\n)?)");
    for (std::smatch m; std::regex_search(code, m, kCopied);) {
        if (m[5].matched && m[6] != m[2]) {
            why = "atomics on a copy of '" + m[2].str() + "'";
            return false;
        }
        code = m.prefix().str() + m[3].str() + m[2].str() + m[4].str() + m.suffix().str();
    }

    // The variables atomics are used on.
    std::set<std::string> atomics;
    static const std::regex kAtomic(R"(atomic\w+\(&\(*(\w+))");
    for (std::sregex_iterator i(code.begin(), code.end(), kAtomic), end; i != end; ++i)
        atomics.insert((*i)[1]);
    for (const std::string& name : atomics)
        replaceAll(code, "(" + name + ")", name);

    std::string enables = "diagnostic(off, derivative_uniformity);\n";

    // Declarations.
    static const std::regex kBinding(R"(@binding\((\d+)\) @group\((\d+)\) var(<[^>]*>)? (\w+) : ([^;]*);)");
    std::string out;
    size_t at = 0;
    for (std::sregex_iterator i(code.begin(), code.end(), kBinding), end; i != end; ++i) {
        unsigned binding = unsigned(std::stoul((*i)[1]));
        const unsigned group = unsigned(std::stoul((*i)[2]));
        const std::string name = (*i)[4];
        std::string type = (*i)[5];
        if (group == resourceSet) {
            // (Slang numbers the halves of a combined texture and sampler as if they took two slots)
            const bool sampler = type.compare(0, 7, "sampler") == 0;
            const auto slot = std::find_if(hints.slots.begin(), hints.slots.end(), [&](const auto& s) {
                return named(name, s.first) || named(name, s.first + "_texture") || named(name, s.first + "_sampler");
            });
            if (slot == hints.slots.end()) {
                why = "'" + name + "' has no slot";
                return false;
            }
            binding = slot->second < samplers ? slot->second * 2 + (sampler ? 1 : 0) : slot->second + samplers;
        }
        if (type.compare(0, 15, "texture_storage") == 0) {
            const size_t lt = type.find('<'), comma = type.find(',');
            for (const auto& [texture, format] : hints.formats)
                if (named(name, texture)) {
                    if (format.empty()) {
                        why = "'" + texture + "' has a format without a WGSL name";
                        return false;
                    }
                    type.replace(lt + 1, comma - lt - 1, format);
                }
            const bool read = std::regex_search(code, std::regex("textureLoad\\(\\(*" + name + "\\b"));
            // (no two-channel format can be read and written: the engine makes these textures with four, and so the
            // others of a shader that reads one: the water's ripples swap theirs)
            const bool four = std::any_of(hints.formats.begin(), hints.formats.end(), [&](const auto& f) {
                return f.second.compare(0, 3, "rg1") == 0 && std::regex_search(code, std::regex("textureLoad\\(\\(*" + f.first + "_\\d"));
            });
            if (four)
                if (const size_t rg = type.find("<rg1"); rg != std::string::npos)
                    type.replace(rg, 3, "<rgba");
            type.replace(type.find(',') + 1, std::string::npos, read ? " read_write>" : " write>");
        }
        if (atomics.count(name))
            type = "array<atomic<u32>>";
        out.append(code, at, size_t(i->position()) - at);
        out += "@binding(" + std::to_string(binding) + ") @group(" + std::to_string(group) + ") var" + (*i)[3].str() + " " +
               name + " : " + type + ";";
        at = size_t(i->position()) + size_t(i->length());
    }
    out.append(code, at);
    code = std::move(out);

    for (const std::string& name : atomics) {
        std::smatch m;
        bool array = true;
        if (std::regex_search(code, m, std::regex("var<workgroup> *" + name + " : ([^;]*);"))) {
            array = m[1].str().compare(0, 5, "array") == 0;
            const std::string type = m[1];
            const size_t u32 = type.find("u32");
            if (u32 == std::string::npos) {
                why = "atomics on '" + name + "', which is not a uint";
                return false;
            }
            code.replace(size_t(m.position(1)) + u32, 3, "atomic<u32>");
        } else if (code.find(" " + name + " : array<atomic<u32>>;") == std::string::npos) {
            why = "atomics on '" + name + "', which is neither a buffer nor groupshared";
            return false;
        }
        if (!atomicUses(code, name, array)) {
            why = "'" + name + "' has atomics and is used as a whole";
            return false;
        }
    }

    if (fragment && !hints.primitive.empty()) {
        const std::regex member("@location\\(\\d+\\)(?: @interpolate\\([^)]*\\))? (" + hints.primitive + "_\\d+)");
        if (std::smatch m; std::regex_search(code, m, member)) {
            // The inputs after it move down to where the vertex shader has them.
            const size_t open = code.rfind('{', size_t(m.position(0))), close = closing(code, open);
            std::string inputs = m.prefix().str().substr(open), rest = m.suffix().str().substr(0, close - size_t(m.position(0)) - size_t(m.length(0)));
            for (int l = 1; l < 32; ++l)
                rest = std::regex_replace(rest, std::regex("@location\\(" + std::to_string(l) + "\\)"), "@location(" + std::to_string(l - 1) + ")");
            code.replace(open, close - open, inputs + "@builtin(primitive_index) " + m[1].str() + rest);
            enables = "enable primitive_index;\n" + enables;
        }
    }
    if (fragment)
        for (const std::string& entry : hints.depth)
            if (code.find("fn " + entry + "(") != std::string::npos)
                code = std::regex_replace(code, std::regex("@location\\(0\\) (output_\\d+ : f32)"), "@builtin(frag_depth) $1");
    if (fragment)  // (clip distances end at the rasterizer: an input that is a struct shared with the vertex shader has them)
        for (const std::string& clip : hints.clip)
            if (!std::regex_search(code, std::regex("\\." + clip + "_\\d+\\b")))
                code = std::regex_replace(code, std::regex(" *@location\\(\\d+\\)(?: @interpolate\\([^)]*\\))? " + clip + "_\\d+ : f32,\n"), "");

    if (!hints.clip.empty() && !fragment) {
        bool used = code.find("@builtin(position) ") != std::string::npos;
        // A struct that only passes through (another entry's output, as a function's result) is no output here.
        const std::regex first("@location\\(\\d+\\)(?: @interpolate\\([^)]*\\))? " + hints.clip[0] + "_\\d+ : f32,");
        for (std::smatch m; used && std::regex_search(code, m, first);) {
            const size_t open = code.rfind('{', size_t(m.position(0))), close = closing(code, open);
            std::string body = code.substr(open, close - open);
            if (body.find("@builtin(position)") != std::string::npos)
                break;
            code.replace(open, close - open, std::regex_replace(body, std::regex("@(location|interpolate)\\([^)]*\\) ?"), ""));
        }
        used = false;
        for (size_t c = 0; c < hints.clip.size(); ++c) {
            const std::regex member("( *)@location\\(\\d+\\)(?: @interpolate\\([^)]*\\))? " + hints.clip[c] + "_\\d+ : f32,\n");
            if (!std::regex_search(code, member))
                continue;
            used = true;
            code = std::regex_replace(code, member, c ? "" : "$1@builtin(clip_distances) fxClip : array<f32, " +
                                                                 std::to_string(hints.clip.size()) + ">,\n");
            code = std::regex_replace(code, std::regex("\\." + hints.clip[c] + "_\\d+\\b"), ".fxClip[" + std::to_string(c) + "]");
        }
        if (used)
            enables = "enable clip_distances;\n" + enables;
    }

    code = enables + code;
    return true;
}

}  // namespace fxwgsl
