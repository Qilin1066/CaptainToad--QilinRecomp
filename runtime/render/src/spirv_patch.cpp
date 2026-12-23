// SPIR-V edits for any device (spirv_patch.hpp).
#include "spirv_patch.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace nx::render::detail {

namespace {

enum Op : uint32_t {
    kOpName = 5, kOpMemberName = 6, kOpEntryPoint = 15, kOpTypeInt = 21, kOpTypeFloat = 22, kOpTypeVector = 23,
    kOpTypeArray = 28, kOpTypeStruct = 30, kOpTypePointer = 32, kOpConstant = 43, kOpFunction = 54,
    kOpVariable = 59, kOpLoad = 61, kOpStore = 62, kOpCopyMemory = 63, kOpAccessChain = 65,
    kOpInBoundsAccessChain = 66, kOpDecorate = 71, kOpMemberDecorate = 72, kOpCopyObject = 83, kOpBitcast = 124, kOpConvertSToF = 111, kOpConvertUToF = 112,
};
constexpr uint32_t kDecorationLocation = 30, kDecorationBuiltIn = 11, kBuiltInClip = 3, kBuiltInCull = 4;
constexpr uint32_t kInput = 1;
constexpr size_t kHeader = 5;

using Inst = std::vector<uint32_t>;

uint32_t op(const Inst& i) { return i[0] & 0xFFFF; }

Inst make(uint32_t opcode, std::initializer_list<uint32_t> operands) {
    Inst i;
    i.push_back(uint32_t(operands.size() + 1) << 16 | opcode);
    i.insert(i.end(), operands);
    return i;
}

struct Module {
    std::vector<uint32_t> header;
    std::vector<Inst> insts;
    uint32_t bound = 0;

    bool parse(std::span<const uint32_t> w) {
        if (w.size() < kHeader || w[0] != 0x07230203) return false;
        header.assign(w.begin(), w.begin() + kHeader);
        bound = w[3];
        for (size_t at = kHeader; at < w.size();) {
            const uint32_t count = w[at] >> 16;
            if (!count || at + count > w.size()) return false;
            insts.emplace_back(w.begin() + at, w.begin() + at + count);
            at += count;
        }
        return true;
    }

    std::vector<uint32_t> words() const {
        std::vector<uint32_t> out(header);
        out[3] = bound;
        for (const Inst& i : insts) out.insert(out.end(), i.begin(), i.end());
        return out;
    }
};

// The types the edits look up and add.
struct Types {
    std::unordered_map<uint32_t, const Inst*> def;  // result id -> its type or constant declaration
    std::unordered_map<uint32_t, uint32_t> var_pointer;  // global variable -> its pointer type
    uint32_t f32 = 0, u32 = 0;

    void scan(const Module& m) {
        for (const Inst& i : m.insts) {
            switch (op(i)) {
                case kOpTypeInt:
                case kOpTypeFloat:
                case kOpTypeVector:
                case kOpTypeArray:
                case kOpTypeStruct:
                case kOpTypePointer:
                    if (i.size() < 2) break;
                    def[i[1]] = &i;
                    if (op(i) == kOpTypeInt && i.size() == 4 && i[2] == 32 && i[3] == 0) u32 = i[1];
                    if (op(i) == kOpTypeFloat && i.size() == 3 && i[2] == 32) f32 = i[1];
                    break;
                case kOpConstant:
                    if (i.size() >= 3) def[i[2]] = &i;
                    break;
                case kOpVariable:
                    if (i.size() >= 3) var_pointer[i[2]] = i[1];
                    break;
                default: break;
            }
        }
    }
    const Inst* get(uint32_t id) const {
        auto it = def.find(id);
        return it == def.end() ? nullptr : it->second;
    }
    // A pointer type's pointee (0 if `ptr` isn't one).
    uint32_t pointee(uint32_t ptr) const {
        const Inst* p = get(ptr);
        return p && op(*p) == kOpTypePointer ? (*p)[3] : 0;
    }
    bool is_int32(uint32_t t) const {
        const Inst* p = get(t);
        return p && op(*p) == kOpTypeInt && (*p)[2] == 32;
    }
    // Scalar or vector of 32-bit ints: its component count, else 0.
    uint32_t int_count(uint32_t t) const {
        if (is_int32(t)) return 1;
        const Inst* p = get(t);
        return p && op(*p) == kOpTypeVector && is_int32((*p)[2]) ? (*p)[3] : 0;
    }
    uint32_t float_count(uint32_t t) const {
        if (t && t == f32) return 1;
        const Inst* p = get(t);
        return p && op(*p) == kOpTypeVector && (*p)[2] == f32 && f32 ? (*p)[3] : 0;
    }
    std::optional<uint32_t> constant(uint32_t id) const {
        const Inst* p = get(id);
        if (!p || op(*p) != kOpConstant || p->size() != 4 || !is_int32((*p)[1])) return std::nullopt;
        return (*p)[3];
    }
};

size_t first_function(const Module& m) {
    for (size_t k = 0; k < m.insts.size(); ++k)
        if (op(m.insts[k]) == kOpFunction) return k;
    return m.insts.size();
}

// Whether operand `j` of `i` is one through which a pointer is passed on (anything but a load from it or an access
// chain into it): the operand positions that can hold a pointer id, literals left out.
bool pointer_operand(const Inst& i, size_t j) {
    switch (op(i)) {
        case 62:   // OpStore: pointer, object
        case 63:   // OpCopyMemory: target, source
            return j <= 2;
        case 64: return j <= 3;   // OpCopyMemorySized
        case 57: return j >= 4;   // OpFunctionCall: arguments
        case 12: return j >= 5;   // OpExtInst (InterpolateAt*): operands
        case 67:                  // OpPtrAccessChain
        case 70:                  // OpInBoundsPtrAccessChain
        case 68:                  // OpArrayLength
        case 83:                  // OpCopyObject
        case 124:                 // OpBitcast
        case 117:                 // OpConvertPtrToU
        case 245:                 // OpPhi
        case 169:                 // OpSelect
        case 401: case 402: case 403:  // OpPtrEqual, OpPtrNotEqual, OpPtrDiff
            return j >= 3;
        default:
            return op(i) >= 227 && op(i) <= 242 && j == 3;  // atomics: the pointer
    }
}

// ---- 1. integer vertex inputs ------------------------------------------------------------------------------------

// The inputs at `uint_mask` and `sint_mask` locations declared uint / int vectors, each load of one (whole, or a
// component through an access chain) followed by a bitcast to the float type the rest of the shader reads: the
// shader then sees the integer fetch's bits, as on the console. At `float_mask` locations (NVN's *_I2F formats: the
// fetch converts the integer to a float) the load is converted instead of bitcast. Returns the locations done.
uint32_t integer_inputs(Module& m, uint32_t uint_mask, uint32_t sint_mask, uint32_t float_mask) {
    Types ty;
    ty.scan(m);
    if (!ty.f32) return 0;
    std::unordered_map<uint32_t, uint32_t> location;  // variable -> location
    for (const Inst& i : m.insts)
        if (op(i) == kOpDecorate && i.size() == 4 && i[2] == kDecorationLocation) location[i[1]] = i[3];
    struct Var {
        uint32_t width = 0;
        bool sign = false;
        bool convert = false;  // an I2F format: the value, not the bits
    };
    std::unordered_map<uint32_t, Var> vars;  // the Input float variables at those locations
    for (const Inst& i : m.insts)
        if (op(i) == kOpVariable && i.size() >= 4 && i[3] == kInput && location.count(i[2])) {
            const uint32_t l = location[i[2]];
            if (l >= 32 || !((uint_mask | sint_mask) >> l & 1)) continue;
            const uint32_t n = ty.float_count(ty.pointee(i[1]));
            if (n) vars[i[2]] = {n, (sint_mask >> l & 1) != 0, (float_mask >> l & 1) != 0};
        }
    if (vars.empty()) return 0;
    std::unordered_map<uint32_t, uint32_t> chain_var;  // access chain -> variable
    for (const Inst& i : m.insts) {
        const uint32_t o = op(i);
        if ((o == kOpAccessChain || o == kOpInBoundsAccessChain) && i.size() >= 4 && vars.count(i[3])) {
            if (i.size() != 5 || ty.pointee(i[1]) != ty.f32) vars.erase(i[3]);  // (one component only)
            chain_var[i[2]] = i[3];
        }
    }
    // Each variable and chain only addressed and loaded from: one passed on as a pointer (stored, copied, given to a
    // function...) leaves the input as it is. Only the operands that can hold a pointer are looked at, since a
    // literal (a constant's value, say) can equal a variable's id.
    for (const Inst& i : m.insts)
        for (size_t j = 1; j < i.size(); ++j)
            if (pointer_operand(i, j)) {
                vars.erase(i[j]);
                if (auto c = chain_var.find(i[j]); c != chain_var.end()) vars.erase(c->second);
            }
    if (vars.empty()) return 0;

    auto fresh = [&] { return m.bound++; };
    std::vector<Inst> added;  // new types, before the first function (with the variables they now have)
    std::map<std::tuple<bool, uint32_t, bool>, uint32_t> types;  // (signed, components, Input pointer) -> id
    for (const Inst& i : m.insts)
        if (op(i) == kOpTypeInt && i.size() == 4 && i[2] == 32) types[{i[3] != 0, 1, false}] = i[1];
    for (const Inst& i : m.insts) {
        if (op(i) == kOpTypeVector && i.size() == 4)
            for (bool sg : {false, true})
                if (auto t = types.find({sg, 1, false}); t != types.end() && t->second == i[2]) types[{sg, i[3], false}] = i[1];
        if (op(i) == kOpTypePointer && i.size() == 4 && i[2] == kInput)
            for (const auto& [k, id] : std::map(types))
                if (!std::get<2>(k) && id == i[3]) types[{std::get<0>(k), std::get<1>(k), true}] = i[1];
    }
    auto type = [&](this const auto& self, bool sg, uint32_t n, bool pointer) -> uint32_t {
        if (auto t = types.find({sg, n, pointer}); t != types.end()) return t->second;
        uint32_t id = 0;
        if (pointer) {
            const uint32_t v = self(sg, n, false);
            added.push_back(make(kOpTypePointer, {id = fresh(), kInput, v}));
        } else if (n == 1) {
            added.push_back(make(kOpTypeInt, {id = fresh(), 32, sg ? 1u : 0u}));
        } else {
            const uint32_t c = self(sg, 1, false);
            added.push_back(make(kOpTypeVector, {id = fresh(), c, n}));
        }
        return types[{sg, n, pointer}] = id;
    };
    uint32_t done = 0;
    std::vector<Inst> moved, out;
    out.reserve(m.insts.size() + 16);
    for (Inst& i : m.insts) {
        const uint32_t o = op(i);
        if (o == kOpVariable && vars.count(i[2])) {
            const Var& v = vars[i[2]];
            i[1] = type(v.sign, v.width, true);
            moved.push_back(i);
            done |= 1u << location[i[2]];
            continue;
        }
        if ((o == kOpAccessChain || o == kOpInBoundsAccessChain) && i.size() == 5 && vars.count(i[3])) {
            i[1] = type(vars[i[3]].sign, 1, true);
        } else if (o == kOpLoad && i.size() >= 4) {
            const auto c = chain_var.find(i[3]);
            const uint32_t var = c != chain_var.end() ? c->second : i[3];
            if (auto v = vars.find(var); v != vars.end()) {
                // %r = OpLoad %float %p  ->  %n = OpLoad %int %p; %r = OpBitcast %float %n
                // (OpConvertUToF / OpConvertSToF for an I2F format's input)
                const uint32_t float_type = i[1], result = i[2], loaded = fresh();
                const uint32_t how = !v->second.convert ? kOpBitcast : v->second.sign ? kOpConvertSToF : kOpConvertUToF;
                i[1] = type(v->second.sign, c != chain_var.end() ? 1 : v->second.width, false);
                i[2] = loaded;
                out.push_back(i);
                out.push_back(make(how, {float_type, result, loaded}));
                continue;
            }
        }
        out.push_back(std::move(i));
    }
    m.insts = std::move(out);
    const size_t at = first_function(m);
    added.insert(added.end(), moved.begin(), moved.end());
    m.insts.insert(m.insts.begin() + std::ptrdiff_t(at), added.begin(), added.end());
    return done;
}

// Vertex inputs nothing reads: gone, so no attribute format can mismatch them (an attribute for a location the
// shader doesn't take is allowed).
uint32_t drop_unread_inputs(Module& m) {
    std::unordered_map<uint32_t, uint32_t> location;
    for (const Inst& i : m.insts)
        if (op(i) == kOpDecorate && i.size() == 4 && i[2] == kDecorationLocation) location[i[1]] = i[3];
    std::unordered_set<uint32_t> inputs;
    for (const Inst& i : m.insts)
        if (op(i) == kOpVariable && i.size() >= 4 && i[3] == kInput && location.count(i[2])) inputs.insert(i[2]);
    for (const Inst& i : m.insts) {  // any other mention keeps it (a literal that happens to match included)
        const uint32_t o = op(i);
        for (size_t j = 1; j < i.size(); ++j)
            if (inputs.count(i[j]) && !((o == kOpVariable && j == 2) || o == kOpEntryPoint ||
                                        ((o == kOpName || o == kOpDecorate) && j == 1)))
                inputs.erase(i[j]);
    }
    if (inputs.empty()) return 0;
    uint32_t mask = 0;
    for (const uint32_t v : inputs) mask |= location[v] < 32 ? 1u << location[v] : 0;
    for (Inst& i : m.insts) {
        const uint32_t o = op(i);
        if ((o == kOpVariable && inputs.count(i[2])) || ((o == kOpName || o == kOpDecorate) && inputs.count(i[1]))) {
            i.clear();
        } else if (o == kOpEntryPoint) {
            // OpEntryPoint model, function, name (a nul-ended string in words), interface ids...
            size_t at = 3;
            while (at < i.size() && (i[at] >> 24) != 0 && (i[at] & 0xFF) && (i[at] >> 8 & 0xFF) && (i[at] >> 16 & 0xFF)) ++at;
            ++at;  // the word holding the nul
            Inst kept(i.begin(), i.begin() + std::ptrdiff_t(std::min(at, i.size())));
            for (size_t j = at; j < i.size(); ++j)
                if (!inputs.count(i[j])) kept.push_back(i[j]);
            kept[0] = uint32_t(kept.size()) << 16 | kOpEntryPoint;
            i = std::move(kept);
        }
    }
    std::erase_if(m.insts, [](const Inst& i) { return i.empty(); });
    return mask;
}

// ---- 2. clip and cull distances ----------------------------------------------------------------------------------

bool trim_clip(Module& m, const SpirvLimits& limits) {
    Types ty;
    ty.scan(m);
    bool changed = false;
    // Structs with a ClipDistance member (and maybe a CullDistance one).
    std::map<uint32_t, std::pair<int64_t, int64_t>> blocks;  // struct -> (clip member, cull member), -1 none
    for (const Inst& i : m.insts)
        if (op(i) == kOpMemberDecorate && i.size() == 5 && i[3] == kDecorationBuiltIn &&
            (i[4] == kBuiltInClip || i[4] == kBuiltInCull)) {
            auto& b = blocks.try_emplace(i[1], -1, -1).first->second;
            (i[4] == kBuiltInClip ? b.first : b.second) = i[2];
        }
    for (const auto& [block, members] : blocks) {
        const auto [clip, cull] = members;
        if (clip < 0) continue;
        const Inst* s = ty.get(block);
        if (!s || op(*s) != kOpTypeStruct) continue;
        auto length = [&](int64_t member) -> int64_t {
            if (member < 0 || size_t(member) + 2 >= s->size()) return 0;
            const Inst* a = ty.get((*s)[size_t(member) + 2]);
            if (!a || op(*a) != kOpTypeArray) return -1;
            const auto n = ty.constant((*a)[3]);
            return n ? int64_t(*n) : -1;
        };
        const int64_t n_clip = length(clip), n_cull = length(cull);
        if (n_clip <= 1 || n_cull < 0) continue;
        if (n_clip <= limits.clip && n_cull <= limits.cull && n_clip + n_cull <= limits.combined) continue;
        if (1 + n_cull > limits.combined) continue;
        // Nothing may reach the member: no access chain selecting it, no load or store of the whole block.
        bool reached = false;
        std::unordered_map<uint32_t, uint32_t> pointer_to;  // value id (variable, chain) -> pointee type
        for (const Inst& i : m.insts) {
            const uint32_t o = op(i);
            if (o == kOpVariable) pointer_to[i[2]] = ty.pointee(i[1]);
            if (o == kOpAccessChain || o == kOpInBoundsAccessChain) {
                pointer_to[i[2]] = ty.pointee(i[1]);
                uint32_t t = pointer_to.count(i[3]) ? pointer_to[i[3]] : 0;
                for (size_t j = 4; j < i.size() && t; ++j) {
                    const Inst* d = ty.get(t);
                    if (!d) break;
                    if (t == block) {
                        const auto idx = ty.constant(i[j]);
                        if (!idx || *idx == uint32_t(clip)) reached = true;
                        t = idx && *idx + 2 < d->size() ? (*d)[*idx + 2] : 0;
                    } else if (op(*d) == kOpTypeArray) {
                        t = (*d)[2];
                    } else {
                        break;
                    }
                }
            }
            if ((o == kOpLoad || o == kOpStore || o == kOpCopyMemory) && i.size() >= 3) {
                for (size_t j = 1; j < i.size(); ++j)
                    if (auto p = pointer_to.find(i[j]); p != pointer_to.end()) {
                        uint32_t t = p->second;
                        while (const Inst* d = ty.get(t)) {
                            if (op(*d) != kOpTypeArray) break;
                            t = (*d)[2];
                        }
                        if (t == block) reached = true;
                    }
            }
        }
        if (reached) continue;
        // float[1]: one there already (CullDistance's, often), else a new one before the struct.
        const Inst* clip_array = ty.get((*s)[size_t(clip) + 2]);
        const uint32_t element = (*clip_array)[2], length_type = ty.get((*clip_array)[3])->at(1);
        uint32_t one = 0;
        for (const Inst& i : m.insts)
            if (op(i) == kOpTypeArray && i[2] == element && ty.constant(i[3]) == 1u) one = i[1];
        auto it = std::find_if(m.insts.begin(), m.insts.end(),
                               [&](const Inst& i) { return op(i) == kOpTypeStruct && i[1] == block; });
        if (!one) {
            uint32_t one_const = 0;
            for (const Inst& i : m.insts)
                if (op(i) == kOpConstant && i.size() == 4 && i[1] == length_type && i[3] == 1) one_const = i[2];
            std::vector<Inst> add;
            if (!one_const) add.push_back(make(kOpConstant, {length_type, one_const = m.bound++, 1}));
            add.push_back(make(kOpTypeArray, {one = m.bound++, element, one_const}));
            it = m.insts.insert(it, add.begin(), add.end()) + std::ptrdiff_t(add.size());
        }
        (*it)[size_t(clip) + 2] = one;
        changed = true;
        ty = {};
        ty.scan(m);
    }
    return changed;
}

}  // namespace

SpirvPatch patch_spirv(std::span<const uint32_t> spirv, bool vertex, const SpirvLimits& limits, uint32_t uint_inputs,
                       uint32_t sint_inputs, uint32_t float_inputs) {
    SpirvPatch out;
    Module m;
    if (!m.parse(spirv)) return out;
    const uint32_t dropped = vertex ? drop_unread_inputs(m) : 0;
    if (vertex && (uint_inputs | sint_inputs)) out.integer_inputs = integer_inputs(m, uint_inputs, sint_inputs, float_inputs);
    out.clip_trimmed = trim_clip(m, limits);
    if (dropped || out.integer_inputs || out.clip_trimmed) out.words = m.words();
    return out;
}

}  // namespace nx::render::detail
