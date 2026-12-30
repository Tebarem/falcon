#include "kernels.h"

#include <spirv_msl.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <regex>
#include <set>
#include <sstream>

namespace fxkernels {

namespace {

constexpr unsigned kMostPerSet = 8;  // (SDL_GPU's, for either set)
constexpr unsigned kUniformSet = 1;  // in the source: 0 the step's parameters, 1 a dispatch's

// The variables a module writes to: through an access chain, or as a whole.
std::set<uint32_t> writtenVariables(const std::vector<uint32_t>& words)
{
    std::map<uint32_t, uint32_t> base;  // an access chain's result -> its variable
    std::set<uint32_t> written;
    const auto root = [&](uint32_t id) {
        for (auto i = base.find(id); i != base.end(); i = base.find(id))
            id = i->second;
        return id;
    };
    for (size_t at = 5; at < words.size();) {
        const uint32_t op = words[at] & 0xffff, count = words[at] >> 16;
        if (!count)
            break;
        switch (op) {
        case spv::OpAccessChain:
        case spv::OpInBoundsAccessChain:
        case spv::OpPtrAccessChain:
        case spv::OpCopyObject: base[words[at + 2]] = words[at + 3]; break;
        case spv::OpStore:
        case spv::OpCopyMemory:
        case spv::OpAtomicStore: written.insert(root(words[at + 1])); break;
        case spv::OpFunctionCall:  // (what a function does to a buffer it is given isn't followed)
            for (uint32_t i = 4; i < count; ++i)
                written.insert(root(words[at + i]));
            break;
        default:
            if (op >= spv::OpAtomicExchange && op <= spv::OpAtomicXor)
                written.insert(root(words[at + 3]));
            break;
        }
        at += count;
    }
    return written;
}

// Inject OpDecorate %id NoContraction on every floating-point arithmetic instruction so
// Vulkan/Metal/AMD/NVIDIA/Intel drivers cannot contract OpFMul + OpFAdd/OpFSub into FMA.
void addNoContraction(std::vector<uint32_t>& words)
{
    size_t insertAt = 5;
    std::set<uint32_t> decorated;
    std::vector<uint32_t> toDecorate;
    std::set<uint32_t> seen;
    for (size_t at = 5; at < words.size();) {
        const uint32_t op = words[at] & 0xffffu, count = words[at] >> 16;
        if (!count || at + count > words.size())
            break;
        switch (op) {
        case spv::OpCapability:
        case spv::OpExtension:
        case spv::OpExtInstImport:
        case spv::OpMemoryModel:
        case spv::OpEntryPoint:
        case spv::OpExecutionMode:
        case spv::OpExecutionModeId:
        case spv::OpString:
        case spv::OpSourceExtension:
        case spv::OpSource:
        case spv::OpSourceContinued:
        case spv::OpName:
        case spv::OpMemberName:
        case spv::OpModuleProcessed:
        case spv::OpDecorate:
        case spv::OpMemberDecorate:
        case spv::OpDecorationGroup:
        case spv::OpGroupDecorate:
        case spv::OpGroupMemberDecorate:
        case spv::OpDecorateId:
        case 5632u:  // OpDecorateString
        case 5633u:  // OpMemberDecorateString
            insertAt = at + count;
            if (op == spv::OpDecorate && count >= 3 && words[at + 2] == uint32_t(spv::DecorationNoContraction))
                decorated.insert(words[at + 1]);
            break;
        case spv::OpFAdd:
        case spv::OpFSub:
        case spv::OpFMul:
        case spv::OpFDiv:
        case spv::OpVectorTimesScalar:
        case spv::OpMatrixTimesScalar:
        case spv::OpVectorTimesMatrix:
        case spv::OpMatrixTimesVector:
        case spv::OpMatrixTimesMatrix:
        case spv::OpOuterProduct:
        case spv::OpDot:
            if (count >= 3 && seen.insert(words[at + 2]).second)
                toDecorate.push_back(words[at + 2]);
            break;
        default:
            break;
        }
        at += count;
    }
    std::vector<uint32_t> decs;
    decs.reserve(toDecorate.size() * 3);
    for (uint32_t id : toDecorate) {
        if (!decorated.count(id)) {
            decs.push_back((3u << 16) | uint32_t(spv::OpDecorate));
            decs.push_back(id);
            decs.push_back(uint32_t(spv::DecorationNoContraction));
        }
    }
    if (!decs.empty())
        words.insert(words.begin() + ptrdiff_t(insertAt), decs.begin(), decs.end());
}

}  // namespace

// Whether WGSL writes to a buffer: an element (or a part of one) assigned to, or its address taken (atomics).
static bool writesTo(const std::string& code, const std::string& name)
{
    for (size_t i = code.find(name); i != std::string::npos; i = code.find(name, i + 1)) {
        size_t end = i + name.size();
        const auto word = [](char c) { return std::isalnum((unsigned char)c) || c == '_'; };
        if ((i > 0 && word(code[i - 1])) || word(code[end]) || code.compare(end, 2, " :") == 0)
            continue;
        size_t before = i;
        while (before > 0 && (code[before - 1] == '(' || code[before - 1] == ' '))
            --before;
        if (before > 0 && code[before - 1] == '&' && (before < 2 || code[before - 2] != '&'))
            return true;
        for (;;) {  // [index], .member
            if (code[end] == '[') {
                int depth = 0;
                do
                    depth += code[end] == '[' ? 1 : code[end] == ']' ? -1 : 0;
                while (++end < code.size() && depth);
            } else if (code[end] == '.') {
                while (word(code[++end])) {}
            } else if (code[end] == ')' || code[end] == ' ') {
                ++end;
            } else {
                break;
            }
        }
        if (code[end] == '=' && code[end + 1] != '=')
            return true;
    }
    return false;
}

bool readWgsl(Kernel& kernel, std::string& why)
{
    // (Slang declares them as the source does. What is only read is free of barriers, and the same for all threads.)
    static const std::regex kWritable(R"(var<storage, read_write> (\w+) :)");
    std::vector<std::string> onlyRead;
    for (std::sregex_iterator i(kernel.wgsl.begin(), kernel.wgsl.end(), kWritable), end; i != end; ++i)
        if (!writesTo(kernel.wgsl, (*i)[1]))
            onlyRead.push_back((*i)[1]);
    for (const std::string& name : onlyRead)
        kernel.wgsl.replace(kernel.wgsl.find("var<storage, read_write> " + name + " :"), 24, "var<storage, read>");

    static const std::regex kStorage(R"(@binding\((\d+)\) @group\(0\) var<storage, (read|read_write)>)");
    for (std::sregex_iterator i(kernel.wgsl.begin(), kernel.wgsl.end(), kStorage), end; i != end; ++i)
        kernel.buffers.push_back({unsigned(std::stoul((*i)[1])), 0, (*i)[2] == "read_write"});
    std::sort(kernel.buffers.begin(), kernel.buffers.end(), [](const Buffer& a, const Buffer& b) { return a.slot < b.slot; });
    for (size_t i = 1; i < kernel.buffers.size(); ++i)
        if (kernel.buffers[i].slot == kernel.buffers[i - 1].slot) {
            why = "two buffers in slot " + std::to_string(kernel.buffers[i].slot);
            return false;
        }
    return true;
}

bool bindForSdl(Kernel& kernel, std::string& why)
{
    using spirv_cross::CompilerMSL;
    std::vector<uint32_t> words(kernel.spirv.size() / 4);
    std::memcpy(words.data(), kernel.spirv.data(), words.size() * 4);
    addNoContraction(words);
    const std::set<uint32_t> written = writtenVariables(words);

    unsigned reads = 0, writes = 0;
    {
        spirv_cross::Compiler module(words);
        const auto active = module.get_active_interface_variables();
        const spirv_cross::ShaderResources all = module.get_shader_resources();
        const auto place = [&](uint32_t id, unsigned set, unsigned index) {
            uint32_t setAt = 0, indexAt = 0;
            if (!module.get_binary_offset_for_decoration(id, spv::DecorationDescriptorSet, setAt) ||
                !module.get_binary_offset_for_decoration(id, spv::DecorationBinding, indexAt))
                return false;
            words[setAt] = set;
            words[indexAt] = index;
            return true;
        };
        std::map<unsigned, uint32_t> bySlot;
        for (const spirv_cross::Resource& r : all.storage_buffers) {
            if (!active.count(r.id))
                continue;
            if (!bySlot.emplace(module.get_decoration(r.id, spv::DecorationBinding), r.id).second) {
                why = "two buffers in one slot";
                return false;
            }
        }
        size_t onlyRead = 0;
        for (const auto& [slot, id] : bySlot)
            onlyRead += written.count(id) ? 0 : 1;
        for (const auto& [slot, id] : bySlot) {
            // (what doesn't fit among those read goes to the others)
            const bool writes_ = written.count(id) != 0 || onlyRead > kMostPerSet;
            onlyRead -= writes_ && !written.count(id) ? 1 : 0;
            const Buffer b{slot, writes_ ? writes++ : reads++, writes_};
            if (!place(id, writes_ ? 1u : 0u, b.index)) {
                why = "a buffer without a binding";
                return false;
            }
            kernel.buffers.push_back(b);
        }
        for (const spirv_cross::Resource& r : all.uniform_buffers) {
            if (module.get_decoration(r.id, spv::DecorationDescriptorSet) != kUniformSet ||
                !place(r.id, 2, module.get_decoration(r.id, spv::DecorationBinding))) {
                why = "a uniform outside set " + std::to_string(kUniformSet);
                return false;
            }
        }
        // (one that is declared and not used mustn't share another's place)
        unsigned spare = 100;
        for (const spirv_cross::Resource& r : all.storage_buffers)
            if (!active.count(r.id))
                place(r.id, 0, spare++);
    }
    if (reads > kMostPerSet || writes > kMostPerSet) {
        why = "reads " + std::to_string(reads) + " buffers and writes " + std::to_string(writes) + ": SDL_GPU binds " +
              std::to_string(kMostPerSet) + " of each";
        return false;
    }
    kernel.spirv.resize(words.size() * 4);
    std::memcpy(kernel.spirv.data(), words.data(), words.size() * 4);

    // [[buffer]]: the two uniforms, what is read, what is written.
    CompilerMSL msl(words);
    CompilerMSL::Options options = msl.get_msl_options();
    options.platform = CompilerMSL::Options::macOS;
    options.set_msl_version(3, 0);
    options.enable_decoration_binding = false;
    options.invariant_float_math = true;
    msl.set_msl_options(options);
    const auto bind = [&](unsigned set, unsigned index, unsigned buffer) {
        spirv_cross::MSLResourceBinding b;
        b.stage = spv::ExecutionModelGLCompute;
        b.desc_set = set;
        b.binding = index;
        b.count = 1;
        b.msl_buffer = buffer;
        msl.add_msl_resource_binding(b);
    };
    bind(2, 0, 0);
    bind(2, 1, 1);
    for (const Buffer& b : kernel.buffers)
        bind(b.written ? 1u : 0u, b.index, 2 + (b.written ? reads : 0) + b.index);
    msl.set_enabled_interface_variables(msl.get_active_interface_variables());
    kernel.msl = msl.compile();
    kernel.mslEntry = msl.get_cleansed_entry_point_name("main", spv::ExecutionModelGLCompute);
    return true;
}

std::string header(const std::string& source, const std::vector<Kernel>& kernels)
{
    std::ostringstream h;
    h << "// Generated by falcon_shaderc from " << source << ". Do not edit.\n#pragma once\n#include \"kernel_code.h\"\n\n";
    const auto bytes = [&](const char* type, const std::string& name, const uint8_t* data, size_t size) {
        h << type << " k_" << name << "[] = {";
        for (size_t i = 0; i < size; ++i)
            h << (i % 32 ? "" : "\n") << unsigned(data[i]) << ",";
        h << "\n};\n";
    };
    const auto text = [&](const std::string& name, const std::string& s) {
        bytes("static const unsigned char", name, reinterpret_cast<const uint8_t*>(s.c_str()), s.size() + 1);
    };
    for (const Kernel& k : kernels) {
        if (!k.wgsl.empty())
            text(k.name + "_wgsl", k.wgsl);
        if (!k.spirv.empty())
            bytes("alignas(4) static const unsigned char", k.name + "_spirv", k.spirv.data(), k.spirv.size());
        if (!k.msl.empty())
            text(k.name + "_msl", k.msl);
        const auto name = [&](const char* format, bool there) { return there ? "k_" + k.name + format : std::string("nullptr"); };
        h << "static const GpuKernelCode k_" << k.name << " = {\"" << k.name << "\", " << name("_wgsl", !k.wgsl.empty()) << ", "
          << name("_spirv", !k.spirv.empty()) << ", " << k.spirv.size() << ", " << name("_msl", !k.msl.empty()) << ", " << k.msl.size()
          << ", \"" << k.mslEntry << "\", " << k.threads << ", " << k.buffers.size() << ", {";
        for (const Buffer& b : k.buffers)
            h << "{" << b.slot << ", " << b.index << ", " << (b.written ? "true" : "false") << "}, ";
        h << "}};\n\n";
    }
    return h.str();
}

}  // namespace fxkernels
