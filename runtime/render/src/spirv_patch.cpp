// SPIR-V edits for any device (spirv_patch.hpp).
#include "spirv_patch.hpp"

#include <algorithm>
#include <array>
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
    kOpTypeArray = 28, kOpTypeStruct = 30, kOpTypePointer = 32, kOpConstant = 43, kOpConstantComposite = 44, kOpFunction = 54,
    kOpVariable = 59, kOpLoad = 61, kOpStore = 62, kOpCopyMemory = 63, kOpAccessChain = 65,
    kOpInBoundsAccessChain = 66, kOpDecorate = 71, kOpMemberDecorate = 72, kOpCopyObject = 83, kOpBitcast = 124, kOpConvertSToF = 111, kOpConvertUToF = 112,
};
constexpr uint32_t kDecorationLocation = 30, kDecorationBuiltIn = 11, kBuiltInClip = 3, kBuiltInCull = 4;
constexpr uint32_t kInput = 1, kPrivate = 6;
constexpr size_t kHeader = 5;
constexpr uint32_t kMostIds = 1u << 20;  // (the largest shader has some thousands; a damaged header can say anything)

// An instruction's words. Nearly all have seven at most and are held in place: taken apart into vectors of its own, each
// of a shader's thousands of instructions cost an allocation.
class Inst {
public:
    Inst() = default;
    template <class It>
    Inst(It first, It last) {
        const auto n = uint32_t(last - first);
        if (n > kInline) more_.assign(first, last);
        else std::copy(first, last, words_.begin());
        size_ = n;
    }
    size_t size() const { return size_; }
    bool empty() const { return !size_; }
    uint32_t* begin() { return more_.empty() ? words_.data() : more_.data(); }
    uint32_t* end() { return begin() + size_; }
    const uint32_t* begin() const { return more_.empty() ? words_.data() : more_.data(); }
    const uint32_t* end() const { return begin() + size_; }
    uint32_t& operator[](size_t k) { return begin()[k]; }
    const uint32_t& operator[](size_t k) const { return begin()[k]; }
    void clear() {
        more_.clear();
        size_ = 0;
    }
    void push_back(uint32_t w) {
        if (size_ == kInline && more_.empty()) more_.assign(words_.begin(), words_.end());
        if (more_.empty()) words_[size_] = w;
        else more_.push_back(w);
        ++size_;
    }

private:
    static constexpr uint32_t kInline = 7;
    std::vector<uint32_t> more_;  // all of them, where they are more
    std::array<uint32_t, kInline> words_{};
    uint32_t size_ = 0;
};

uint32_t op(const Inst& i) { return i[0] & 0xFFFF; }

Inst make(uint32_t opcode, std::initializer_list<uint32_t> operands) {
    Inst i;
    i.push_back(uint32_t(operands.size() + 1) << 16 | opcode);
    for (const uint32_t w : operands) i.push_back(w);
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
        insts.reserve(w.size() / 4);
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
        size_t total = header.size();
        for (const Inst& i : insts) total += i.size();
        out.reserve(total);
        out[3] = bound;
        for (const Inst& i : insts) out.insert(out.end(), i.begin(), i.end());
        return out;
    }
};

// The types the edits look up and add.
struct Types {
    std::vector<const Inst*> def;  // by result id: its type or constant declaration
    uint32_t f32 = 0, u32 = 0;

    void scan(const Module& m) {
        def.assign(std::min(m.bound, kMostIds), nullptr);
        const auto define = [&](uint32_t id, const Inst& i) {
            if (id < def.size()) def[id] = &i;
        };
        for (const Inst& i : m.insts) {
            switch (op(i)) {
                case kOpTypeInt:
                case kOpTypeFloat:
                case kOpTypeVector:
                case kOpTypeArray:
                case kOpTypeStruct:
                case kOpTypePointer:
                    if (i.size() < 2) break;
                    define(i[1], i);
                    if (op(i) == kOpTypeInt && i.size() == 4 && i[2] == 32 && i[3] == 0) u32 = i[1];
                    if (op(i) == kOpTypeFloat && i.size() == 3 && i[2] == 32) f32 = i[1];
                    break;
                case kOpConstant:
                    if (i.size() >= 3) define(i[2], i);
                    break;
                default: break;
            }
        }
    }
    const Inst* get(uint32_t id) const {
        return id < def.size() ? def[id] : nullptr;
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
    std::vector<bool> concerned(std::min(m.bound, kMostIds));  // (told first: a map asked for every operand is slow)
    for (const auto& [id, var] : vars)
        if (id < concerned.size()) concerned[id] = true;
    for (const auto& [id, var] : chain_var)
        if (id < concerned.size()) concerned[id] = true;
    for (const Inst& i : m.insts)
        for (size_t j = 1; j < i.size(); ++j)
            if (i[j] < concerned.size() && concerned[i[j]] && pointer_operand(i, j)) {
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

// Takes `ids` out of an entry point's interface.
void leave_interface(Inst& i, const std::unordered_set<uint32_t>& ids) {
    // OpEntryPoint model, function, name (a nul-ended string in words), interface ids...
    size_t at = 3;
    while (at < i.size() && (i[at] >> 24) != 0 && (i[at] & 0xFF) && (i[at] >> 8 & 0xFF) && (i[at] >> 16 & 0xFF)) ++at;
    ++at;  // the word holding the nul
    Inst kept(i.begin(), i.begin() + std::ptrdiff_t(std::min(at, i.size())));
    for (size_t j = at; j < i.size(); ++j)
        if (!ids.count(i[j])) kept.push_back(i[j]);
    kept[0] = uint32_t(kept.size()) << 16 | kOpEntryPoint;
    i = std::move(kept);
}

// Vertex inputs nothing reads: gone, so no attribute format can mismatch them (an attribute for a location the
// shader doesn't take is allowed).
uint32_t drop_unread_inputs(Module& m) {
    std::unordered_map<uint32_t, uint32_t> location;
    for (const Inst& i : m.insts)
        if (op(i) == kOpDecorate && i.size() == 4 && i[2] == kDecorationLocation) location[i[1]] = i[3];
    std::unordered_set<uint32_t> inputs;
    if (location.empty() || m.bound > kMostIds) return 0;
    for (const Inst& i : m.insts)
        if (op(i) == kOpVariable && i.size() >= 4 && i[3] == kInput && location.count(i[2])) inputs.insert(i[2]);
    std::vector<bool> unread(m.bound);  // (the same as `inputs`, asked for every word)
    for (const uint32_t v : inputs)
        if (v < unread.size()) unread[v] = true;
    for (const Inst& i : m.insts) {  // any other mention keeps it (a literal that happens to match included)
        const uint32_t o = op(i);
        for (size_t j = 1; j < i.size(); ++j)
            if (i[j] < unread.size() && unread[i[j]] && !((o == kOpVariable && j == 2) || o == kOpEntryPoint ||
                                        ((o == kOpName || o == kOpDecorate) && j == 1)))
                inputs.erase(i[j]), unread[i[j]] = false;
    }
    if (inputs.empty()) return 0;
    uint32_t mask = 0;
    for (const uint32_t v : inputs) mask |= location[v] < 32 ? 1u << location[v] : 0;
    for (Inst& i : m.insts) {
        const uint32_t o = op(i);
        if ((o == kOpVariable && inputs.count(i[2])) || ((o == kOpName || o == kOpDecorate) && inputs.count(i[1]))) {
            i.clear();
        } else if (o == kOpEntryPoint) {
            leave_interface(i, inputs);
        }
    }
    std::erase_if(m.insts, [](const Inst& i) { return i.empty(); });
    return mask;
}

// ---- 3. fragment inputs nothing writes ---------------------------------------------------------------------------

// The float inputs at `mask` locations made variables of the shader's own that hold (0,0,0,1). Returns the locations done.
uint32_t fixed_inputs(Module& m, uint32_t mask) {
    Types ty;
    ty.scan(m);
    if (!ty.f32 || m.bound > kMostIds) return 0;
    std::unordered_map<uint32_t, uint32_t> location, vars;  // variable -> location; -> components
    for (const Inst& i : m.insts)
        if (op(i) == kOpDecorate && i.size() == 4 && i[2] == kDecorationLocation) location[i[1]] = i[3];
    for (const Inst& i : m.insts)
        if (op(i) == kOpVariable && i.size() == 4 && i[3] == kInput)
            if (const auto l = location.find(i[2]); l != location.end() && l->second < 32 && (mask >> l->second & 1))
                if (const uint32_t n = ty.float_count(ty.pointee(i[1])); n && n <= 4) vars[i[2]] = n;
    // Only loaded from, whole or a component through an access chain: anything else leaves the input as it is.
    std::unordered_map<uint32_t, uint32_t> chains;  // access chain -> variable
    for (const Inst& i : m.insts)
        if ((op(i) == kOpAccessChain || op(i) == kOpInBoundsAccessChain) && i.size() >= 4 && vars.count(i[3])) {
            chains[i[2]] = i[3];
            if (i.size() != 5 || ty.pointee(i[1]) != ty.f32) vars.erase(i[3]);
        }
    for (const Inst& i : m.insts)
        for (size_t j = 1; j < i.size(); ++j) {
            const bool chained = (op(i) == kOpAccessChain || op(i) == kOpInBoundsAccessChain) && j == 3 && chains.count(i[j]);
            if (!pointer_operand(i, j) && !chained) continue;
            if (const auto c = chains.find(i[j]); c != chains.end()) vars.erase(c->second);
            vars.erase(i[j]);
        }
    if (vars.empty()) return 0;

    std::vector<Inst> added;
    const auto fresh = [&] { return m.bound++; };
    const uint32_t zero = fresh(), one = fresh(), component = fresh();
    added.push_back(make(kOpConstant, {ty.f32, zero, 0}));
    added.push_back(make(kOpConstant, {ty.f32, one, 0x3F800000}));
    added.push_back(make(kOpTypePointer, {component, kPrivate, ty.f32}));
    std::unordered_set<uint32_t> gone;
    uint32_t done = 0;
    for (Inst& i : m.insts) {
        if (op(i) == kOpVariable && i.size() == 4 && vars.count(i[2])) {
            const uint32_t n = vars[i[2]], type = ty.pointee(i[1]), pointer = fresh();
            uint32_t value = zero;  // (one component alone is x)
            if (n > 1) {
                Inst c = make(kOpConstantComposite, {type, value = fresh()});
                for (uint32_t k = 0; k < n; ++k) c.push_back(k == 3 ? one : zero);
                c[0] = uint32_t(c.size()) << 16 | kOpConstantComposite;
                added.push_back(std::move(c));
            }
            added.push_back(make(kOpTypePointer, {pointer, kPrivate, type}));
            added.push_back(make(kOpVariable, {pointer, i[2], kPrivate, value}));
            done |= 1u << location[i[2]];
            gone.insert(i[2]);
            i.clear();
        } else if ((op(i) == kOpAccessChain || op(i) == kOpInBoundsAccessChain) && i.size() == 5 && vars.count(i[3])) {
            i[1] = component;
        }
    }
    const bool listed = m.header[1] >= 0x00010400;  // (from SPIR-V 1.4 on the interface names every variable)
    for (Inst& i : m.insts) {
        if (i.empty()) continue;
        if (op(i) == kOpDecorate && i.size() >= 2 && gone.count(i[1])) i.clear();  // (location and interpolation: an input's)
        else if (op(i) == kOpEntryPoint && !listed) leave_interface(i, gone);
    }
    std::erase_if(m.insts, [](const Inst& i) { return i.empty(); });
    m.insts.insert(m.insts.begin() + std::ptrdiff_t(first_function(m)), std::make_move_iterator(added.begin()),
                   std::make_move_iterator(added.end()));
    return done;
}

// ---- 4. depth tested before shading ------------------------------------------------------------------------------

// The alpha test AlphaTest.cs puts before the entry point's return, taken out: a selection on the support buffer's word
// whose one side is a discard and whose other is the return. Known by that word, so the game's own discards stay.
bool drop_alpha_test(Module& m) {
    constexpr uint32_t kSelectionMerge = 247, kLabel = 248, kBranchConditional = 250, kKill = 252, kReturn = 253;
    constexpr uint32_t kBinding = 33, kDescriptorSet = 34, kUniform = 2;
    if (m.bound > kMostIds) return false;
    Types ty;
    ty.scan(m);
    std::unordered_map<uint32_t, uint32_t> set, binding;
    std::unordered_set<uint32_t> support, word;
    std::unordered_map<uint32_t, const Inst*> made;  // the results the test is worked out from
    for (const Inst& i : m.insts) {
        if (op(i) == kOpDecorate && i.size() == 4 && i[2] == kDescriptorSet) set[i[1]] = i[3];
        if (op(i) == kOpDecorate && i.size() == 4 && i[2] == kBinding) binding[i[1]] = i[3];
        if (op(i) == kOpVariable && i.size() >= 4 && i[3] == kUniform && set.contains(i[2]) && !set[i[2]] &&
            binding.contains(i[2]) && !binding[i[2]])
            support.insert(i[2]);
        if (op(i) == kOpAccessChain && i.size() == 5 && support.contains(i[3]) && ty.constant(i[4]) == 0u) word.insert(i[2]);
        // (Bitcast, IsNan, the comparisons, and, or, xor: a result with one or two operands.)
        if ((i.size() == 4 || i.size() == 5) && (op(i) == kOpLoad || op(i) == kOpBitcast || (op(i) >= 156 && op(i) <= 199)))
            made[i[2]] = &i;
    }
    const auto from_word = [&](auto&& self, uint32_t id, int depth) -> bool {
        const auto it = made.find(id);
        if (it == made.end() || depth > 8) return false;
        const Inst& i = *it->second;
        if (op(i) == kOpLoad) return word.contains(i[3]);
        for (size_t j = 3; j < i.size(); ++j)
            if (self(self, i[j], depth + 1)) return true;
        return false;
    };
    size_t done = 0;
    for (size_t k = 0; k + 5 < m.insts.size(); ++k) {
        const auto at = [&](size_t j) -> Inst& { return m.insts[k + j]; };
        if (op(at(0)) != kSelectionMerge || op(at(1)) != kBranchConditional || op(at(2)) != kLabel || op(at(3)) != kKill ||
            op(at(4)) != kLabel || op(at(5)) != kReturn || at(1).size() != 4)
            continue;
        const uint32_t merge = at(4)[1];
        if (at(0)[1] != merge || at(1)[2] != merge || at(1)[3] != at(2)[1] || !from_word(from_word, at(1)[1], 0)) continue;
        for (size_t j = 0; j < 5; ++j) at(j).clear();
        k += 5, ++done;
    }
    if (done) std::erase_if(m.insts, [](const Inst& i) { return i.empty(); });
    return done != 0;
}

// The depth written by a shader that writes only the one it was given, taken out: the depth output with its one store.
bool drop_own_depth(Module& m) {
    constexpr uint32_t kFragCoord = 15, kFragDepth = 22, kOutput = 3, kExecutionMode = 16, kDepthReplacing = 12;
    if (m.bound > kMostIds) return false;
    Types ty;
    ty.scan(m);
    uint32_t coord = 0, depth = 0;
    for (const Inst& i : m.insts)
        if (op(i) == kOpDecorate && i.size() == 4 && i[2] == kDecorationBuiltIn) {
            if (i[3] == kFragCoord) coord = i[1];
            if (i[3] == kFragDepth) depth = i[1];
        }
    if (!coord || !depth) return false;
    std::unordered_set<uint32_t> z_of, z;  // pointers to gl_FragCoord.z, and values loaded from them
    size_t store = 0, stores = 0;
    for (size_t k = 0; k < m.insts.size(); ++k) {
        const Inst& i = m.insts[k];
        if ((op(i) == kOpAccessChain || op(i) == kOpInBoundsAccessChain) && i.size() == 5 && i[3] == coord && ty.constant(i[4]) == 2u)
            z_of.insert(i[2]);
        if (op(i) == kOpLoad && i.size() == 4 && z_of.contains(i[3])) z.insert(i[2]);
        if (op(i) == kOpStore && i.size() == 3 && i[1] == depth) {
            if (!z.contains(i[2])) return false;
            store = k, ++stores;
            continue;
        }
        const bool told = (op(i) == kOpVariable && i.size() == 4 && i[3] == kOutput) || op(i) == kOpName || op(i) == kOpDecorate ||
                          op(i) == kOpEntryPoint;
        for (size_t j = 1; j < i.size() && !told; ++j)
            if (i[j] == depth && pointer_operand(i, j)) return false;
        if ((op(i) == kOpLoad || op(i) == kOpAccessChain || op(i) == kOpInBoundsAccessChain) && i.size() >= 4 && i[3] == depth)
            return false;  // (read again)
    }
    if (stores != 1) return false;
    m.insts[store].clear();
    const std::unordered_set<uint32_t> gone{depth};
    for (Inst& i : m.insts) {
        if (i.empty()) continue;
        if ((op(i) == kOpVariable && i[2] == depth) || ((op(i) == kOpName || op(i) == kOpDecorate) && i[1] == depth) ||
            (op(i) == kExecutionMode && i.size() == 3 && i[2] == kDepthReplacing))
            i.clear();
        else if (op(i) == kOpEntryPoint) leave_interface(i, gone);
    }
    std::erase_if(m.insts, [](const Inst& i) { return i.empty(); });
    return true;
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
                        for (int deep = 0; deep < 16; ++deep) {  // (a damaged array of itself has no innermost type)
                            const Inst* d = ty.get(t);
                            if (!d || op(*d) != kOpTypeArray) break;
                            t = (*d)[2];
                        }
                        if (t == block) reached = true;
                    }
            }
        }
        if (reached) continue;
        // float[1]: one there already (CullDistance's, often), else a new one before the struct.
        const Inst* clip_array = ty.get((*s)[size_t(clip) + 2]);
        const uint32_t element = (*clip_array)[2], length_type = (*ty.get((*clip_array)[3]))[1];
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

// Whether any edit could apply, from the words as they are: most shaders need none, and taking one apart into its
// instructions costs more than all the edits.
bool worth_editing(std::span<const uint32_t> w, bool vertex) {
    if (w.size() < kHeader || w[0] != 0x07230203) return false;
    const auto each = [&](auto&& look) {  // look(opcode, words) of each instruction; false: malformed
        for (size_t at = kHeader; at < w.size();) {
            const uint32_t count = w[at] >> 16;
            if (!count || at + count > w.size()) return false;
            look(w[at] & 0xFFFF, w.subspan(at, count));
            at += count;
        }
        return true;
    };
    std::vector<uint32_t> located, unread;  // ids with a location; the inputs of them not mentioned so far
    bool clip = false;
    if (!each([&](uint32_t o, std::span<const uint32_t> i) {
            if (o == kOpMemberDecorate && i.size() == 5 && i[3] == kDecorationBuiltIn && i[4] == kBuiltInClip) clip = true;
            else if (o == kOpDecorate && i.size() == 4 && i[2] == kDecorationLocation) located.push_back(i[1]);
            else if (o == kOpVariable && i.size() >= 4 && i[3] == kInput && std::ranges::count(located, i[2]))
                unread.push_back(i[2]);
        }))
        return false;
    if (clip || !vertex || unread.empty()) return clip;
    uint32_t low = ~0u, high = 0;
    for (const uint32_t id : unread) low = std::min(low, id), high = std::max(high, id);
    each([&](uint32_t o, std::span<const uint32_t> i) {
        if (o == kOpEntryPoint) return;
        for (size_t j = 1; j < i.size(); ++j)
            if (i[j] >= low && i[j] <= high && !(o == kOpVariable && j == 2) &&
                !((o == kOpName || o == kOpDecorate) && j == 1))
                std::erase(unread, i[j]);
    });
    return !unread.empty();
}

}  // namespace

bool leaves_samples_out(std::span<const uint32_t> spirv) {
    constexpr uint32_t kKill = 252, kTerminate = 4416, kDemote = 5380, kSampleMask = 20;
    for (size_t at = kHeader; at < spirv.size();) {
        const uint32_t count = spirv[at] >> 16, what = spirv[at] & 0xFFFF;
        if (!count || count > spirv.size() - at) return true;
        if (what == kKill || what == kTerminate || what == kDemote) return true;
        if (what == kOpDecorate && count == 4 && spirv[at + 2] == kDecorationBuiltIn && spirv[at + 3] == kSampleMask) return true;
        at += count;
    }
    return false;
}

bool samples_only(std::span<const uint32_t> spirv) {
    for (size_t at = kHeader; at < spirv.size();) {
        const uint32_t count = spirv[at] >> 16, what = spirv[at] & 0xFFFF;
        if (!count || count > spirv.size() - at) return false;
        // OpImageFetch to OpImageRead and the questions, OpImageQuerySizeLod to OpImageQuerySamples; the sparse forms of all.
        if ((what >= 95 && what <= 98) || (what >= 103 && what <= 107) || (what >= 305 && what <= 320)) return false;
        at += count;
    }
    return true;
}

std::vector<UniformReach> uniform_reach(std::span<const uint32_t> spirv) {
    constexpr uint32_t kUnknown = UINT32_MAX, kUniform = 2;
    constexpr uint32_t kBinding = 33, kDescriptorSet = 34, kOffset = 35, kArrayStride = 6;
    if (spirv.size() < kHeader || spirv[0] != 0x07230203 || spirv[3] > kMostIds) return {};
    struct Id {
        const uint32_t* type = nullptr;  // its declaration, a type's or a constant's
        uint32_t set = UINT32_MAX, binding = UINT32_MAX, stride = 0;  // (kUnknown: MSVC finds no constructor with it here)
        uint32_t reach = UINT32_MAX;     // its place in `out`
    };
    std::vector<Id> ids(spirv[3]);
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> offsets;  // of a struct's members
    std::vector<UniformReach> out;
    const auto known = [&](uint32_t id) { return id < ids.size() ? ids[id].type : nullptr; };
    const auto constant = [&](uint32_t id) -> std::optional<uint32_t> {
        const uint32_t* const c = known(id);
        if (!c || (*c & 0xFFFF) != kOpConstant || *c >> 16 != 4) return std::nullopt;
        const uint32_t* const type = known(c[1]);
        if (!type || (*type & 0xFFFF) != kOpTypeInt || type[2] != 32) return std::nullopt;
        return c[3];
    };
    const auto length = [&](const uint32_t* array) -> uint64_t { return constant(array[3]).value_or(kUnknown); };
    // A type's bytes in a uniform buffer; kUnknown or more: not known.
    uint32_t looks = 0;  // (a damaged module's structures may hold themselves)
    const auto bytes = [&](auto&& self, uint32_t id, int depth) -> uint64_t {
        const uint32_t* const t = known(id);
        if (!t || depth > 8 || ++looks > kMostIds) return kUnknown;
        switch (*t & 0xFFFF) {
            case kOpTypeInt:
            case kOpTypeFloat: return t[2] / 8;
            case kOpTypeVector: return std::min<uint64_t>(self(self, t[2], depth + 1) * t[3], kUnknown);
            case kOpTypeArray: return ids[id].stride ? std::min<uint64_t>(length(t) * ids[id].stride, kUnknown) : kUnknown;
            case kOpTypeStruct: {
                uint64_t most = 0;
                for (uint32_t k = 0; k + 2 < *t >> 16; ++k) {
                    const auto at = offsets.find({id, k});
                    if (at == offsets.end()) return kUnknown;
                    most = std::max(most, at->second + self(self, t[2 + k], depth + 1));
                }
                return std::min<uint64_t>(most, kUnknown);
            }
            default: return kUnknown;
        }
    };
    // Where an access chain's result ends, from the buffer's start.
    const auto end_of = [&](const uint32_t* chain, uint32_t count, uint32_t pointer) -> uint32_t {
        const uint32_t* const p = known(pointer);
        if (!p || (*p & 0xFFFF) != kOpTypePointer) return kUnknown;
        uint32_t id = p[3];
        uint64_t at = 0;
        for (uint32_t k = 4; k < count; ++k) {
            const uint32_t* const t = known(id);
            if (!t) return kUnknown;
            const std::optional<uint32_t> index = constant(chain[k]);
            switch (*t & 0xFFFF) {
                case kOpTypeStruct: {
                    if (!index || *index + 2 >= *t >> 16) return kUnknown;
                    const auto offset = offsets.find({id, *index});
                    if (offset == offsets.end()) return kUnknown;
                    at += offset->second, id = t[2 + *index];
                    break;
                }
                case kOpTypeArray:
                    if (!index) return uint32_t(std::min<uint64_t>(at + bytes(bytes, id, 0), kUnknown));  // any of them
                    if (!ids[id].stride) return kUnknown;
                    at += uint64_t(*index) * ids[id].stride, id = t[2];
                    break;
                case kOpTypeVector:
                    if (!index) return uint32_t(std::min<uint64_t>(at + bytes(bytes, id, 0), kUnknown));
                    at += *index * bytes(bytes, t[2], 0), id = t[2];
                    break;
                default: return kUnknown;
            }
        }
        return uint32_t(std::min<uint64_t>(at + bytes(bytes, id, 0), kUnknown));
    };
    bool code = false;
    std::vector<uint32_t> pointers(ids.size(), 0);  // the buffers' variables: their pointer types
    for (size_t at = kHeader; at < spirv.size();) {
        const uint32_t* const i = &spirv[at];
        const uint32_t count = *i >> 16, what = *i & 0xFFFF;
        if (!count || count > spirv.size() - at) return {};
        at += count;
        if (!code) {
            if (what == kOpDecorate && count == 4 && i[1] < ids.size()) {
                if (i[2] == kDescriptorSet) ids[i[1]].set = i[3];
                else if (i[2] == kBinding) ids[i[1]].binding = i[3];
                else if (i[2] == kArrayStride) ids[i[1]].stride = i[3];
            } else if (what == kOpMemberDecorate && count == 5 && i[3] == kOffset) {
                offsets[{i[1], i[2]}] = i[4];
            } else if (what >= kOpTypeInt && what <= kOpTypePointer) {
                if (count >= (what == kOpTypeStruct ? 2u : what == kOpTypeFloat ? 3u : 4u) && i[1] < ids.size()) ids[i[1]].type = i;
            } else if (what == kOpConstant && count >= 4) {
                if (i[2] < ids.size()) ids[i[2]].type = i;
            } else if (what == kOpVariable && count >= 4 && i[3] == kUniform && i[2] < ids.size()) {
                Id& v = ids[i[2]];
                if (v.set == kUnknown || v.binding == kUnknown) continue;
                v.reach = uint32_t(out.size());
                pointers[i[2]] = i[1];
                out.push_back({v.set, v.binding, 0});
            }
            code = what == kOpFunction;
            continue;
        }
        const bool chain = (what == kOpAccessChain || what == kOpInBoundsAccessChain) && count >= 4;
        if (chain && i[3] < ids.size() && ids[i[3]].reach != kUnknown) {
            UniformReach& r = out[ids[i[3]].reach];
            r.bytes = std::max(r.bytes, end_of(i, count, pointers[i[3]]));
            continue;
        }
        // Named in any other way (a number that happens to be the same is taken for it too): all of it may be read.
        for (uint32_t k = 1; k < count; ++k)
            if (i[k] < ids.size() && ids[i[k]].reach != kUnknown) out[ids[i[k]].reach].bytes = kUnknown;
    }
    return out;
}

InPlaceRead read_in_place(std::span<const uint32_t> spirv, uint32_t set, uint32_t binding, uint32_t attachment) {
    constexpr uint32_t kOpCapability = 17, kOpTypeImage = 25, kOpTypeSampledImage = 27, kOpConstantNull = 46, kOpCompositeConstruct = 80, kOpCompositeExtract = 81,
                       kOpImageSampleImplicitLod = 87, kOpImageRead = 98, kOpFAdd = 129, kOpIsNan = 156, kOpSelect = 169;
    constexpr uint32_t kInputAttachment = 40, kSubpassData = 6, kNoPerspective = 13, kBinding = 33, kDescriptorSet = 34, kOffset = 35,
                       kArrayStride = 6, kInputAttachmentIndex = 43, kUniformConstant = 0, kUniform = 2;
    InPlaceRead out;
    Module m;
    if (!m.parse(spirv) || m.bound > kMostIds) return out;
    Types ty;
    ty.scan(m);
    struct Place {
        uint32_t set = UINT32_MAX, binding = UINT32_MAX, location = UINT32_MAX, stride = 0;
        bool flat_on_screen = false;
    };
    std::unordered_map<uint32_t, Place> places;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> member_offsets;
    std::unordered_map<uint32_t, size_t> made;  // by result id, of what the texture's place comes from
    size_t texture = 0, sampled_type = 0, image_type = 0, load = 0, sample = 0, pointer = 0, decorations = 0, capabilities = 0;
    for (size_t k = 0; k < m.insts.size(); ++k) {
        const Inst& i = m.insts[k];
        const uint32_t what = op(i);
        if (what == kOpCapability) capabilities = k + 1;
        if (what == kOpDecorate && i.size() >= 3) {
            decorations = k + 1;
            Place& p = places[i[1]];
            if (i[2] == kNoPerspective) p.flat_on_screen = true;
            if (i.size() != 4) continue;
            if (i[2] == kDescriptorSet) p.set = i[3];
            if (i[2] == kBinding) p.binding = i[3];
            if (i[2] == kDecorationLocation) p.location = i[3];
            if (i[2] == kArrayStride) p.stride = i[3];
        }
        if (what == kOpMemberDecorate && i.size() == 5 && i[3] == kOffset) member_offsets[{i[1], i[2]}] = i[4];
        if (what == kOpVariable && i.size() >= 4 && i[3] == kUniformConstant) {  // (the only texture it has)
            if (texture || places[i[2]].set != set || places[i[2]].binding != binding) return out;
            texture = k;
        }
        if (i.size() >= 4 && (what == kOpLoad || what == kOpAccessChain || what == kOpInBoundsAccessChain || what == kOpFAdd ||
                              what == kOpCompositeConstruct || what == kOpIsNan || what == kOpSelect || what == kOpImageSampleImplicitLod))
            made[i[2]] = k;
        if (what == kOpImageSampleImplicitLod) {
            if (sample) return out;
            sample = k;
        }
    }
    if (!texture || !sample) return out;
    const uint32_t variable = m.insts[texture][2];
    for (size_t k = 0; k < m.insts.size(); ++k) {
        const Inst& i = m.insts[k];
        if (op(i) == kOpTypePointer && i[1] == m.insts[texture][1]) pointer = k;
        if (op(i) == kOpLoad && i[3] == variable) {
            if (load) return out;
            load = k;
        }
    }
    if (!pointer || !load) return out;
    for (size_t k = 0; k < m.insts.size(); ++k) {
        const Inst& i = m.insts[k];
        if (op(i) == kOpTypeSampledImage && i[1] == m.insts[pointer][3]) sampled_type = k;
    }
    if (!sampled_type) return out;
    for (size_t k = 0; k < m.insts.size(); ++k)
        if (op(m.insts[k]) == kOpTypeImage && m.insts[k][1] == m.insts[sampled_type][2]) image_type = k;
    if (!image_type) return out;
    const Inst& image = m.insts[image_type];  // a plain 2D one of floats
    if (image.size() != 9 || image[2] != ty.f32 || image[3] != 1 || image[4] == 1 || image[5] || image[6] || image[7] != 1) return out;
    const uint32_t loaded = m.insts[load][2], sampler_type = m.insts[sampled_type][1];
    const Inst read = m.insts[sample];  // (its place, and nothing asked for beside it)
    if (read[3] != loaded || (read.size() != 5 && !(read.size() == 6 && !read[5]))) return out;
    // What else names them: the names, the decorations and the declarations alone. (A number that happens to be the same is
    // taken for one: then the shader is left as it is.)
    bool code = false;
    for (size_t k = 0; k < m.insts.size(); ++k) {
        const Inst& i = m.insts[k];
        code |= op(i) == kOpFunction;
        if (!code || k == load || k == sample) continue;
        for (size_t j = 1; j < i.size(); ++j)
            if (i[j] == variable || i[j] == loaded) return out;
    }
    for (const Inst& i : m.insts) {
        if (op(i) == kOpCompositeExtract && i.size() == 5 && i[3] == read[2] && i[4] < 4) out.channels |= 1u << i[4];
        else if (&i != &m.insts[sample] && op(i) > kOpFunction && std::find(i.begin() + 1, i.end(), read[2]) != i.end()) out.channels = 0xF;
    }
    // The place: vec2(input.x + uniform, input.y + uniform), each NaN as 0.
    const auto inst = [&](uint32_t id, uint32_t what, size_t size) -> const Inst* {
        const auto it = made.find(id);
        return it != made.end() && op(m.insts[it->second]) == what && m.insts[it->second].size() == size ? &m.insts[it->second] : nullptr;
    };
    const Inst* place = nullptr;
    if (const Inst* const chosen = inst(read[4], kOpSelect, 6)) {
        const Inst* const nan = inst((*chosen)[3], kOpIsNan, 4);
        if (nan && (*nan)[3] == (*chosen)[5]) place = inst((*chosen)[5], kOpCompositeConstruct, 5);
    } else {
        place = inst(read[4], kOpCompositeConstruct, 5);
    }
    if (!place) return out;
    const auto chain_of = [&](uint32_t value, uint32_t storage) -> const Inst* {
        const Inst* const l = inst(value, kOpLoad, 4);
        if (!l || (*l)[1] != ty.f32) return nullptr;
        const auto it = made.find((*l)[3]);
        if (it == made.end() || op(m.insts[it->second]) != kOpAccessChain) return nullptr;
        const Inst& c = m.insts[it->second];
        const Inst* const p = ty.get(c[1]);
        return p && op(*p) == kOpTypePointer && (*p)[2] == storage ? &c : nullptr;
    };
    uint32_t input = 0, buffer = 0;
    for (uint32_t k = 0; k < 2; ++k) {
        const Inst* const sum = inst((*place)[3 + k], kOpFAdd, 5);
        if (!sum) return out;
        const Inst *from = chain_of((*sum)[3], kInput), *by = chain_of((*sum)[4], kUniform);
        if (!from || !by) from = chain_of((*sum)[4], kInput), by = chain_of((*sum)[3], kUniform);
        if (!from || !by || from->size() != 5 || by->size() != 7 || ty.constant((*from)[4]) != k) return out;
        if ((k && (input != (*from)[3] || buffer != (*by)[3]))) return out;
        input = (*from)[3], buffer = (*by)[3];
        // structure { array of vec4 }: member, element, component.
        const uint32_t* structure = nullptr;
        for (const Inst& i : m.insts)
            if (op(i) == kOpVariable && i.size() >= 4 && i[2] == buffer)
                if (const Inst* const s = ty.get(ty.pointee(i[1])); s && op(*s) == kOpTypeStruct) structure = s->begin();
        const auto member = ty.constant((*by)[4]), element = ty.constant((*by)[5]), component = ty.constant((*by)[6]);
        if (!structure || !member || !element || !component || *component > 3 || *member + 2 >= structure[0] >> 16) return out;
        const Inst* const array = ty.get(structure[2 + *member]);
        const auto offset = member_offsets.find({structure[1], *member});
        if (!array || op(*array) != kOpTypeArray || ty.float_count((*array)[2]) != 4 || places[(*array)[1]].stride != 16 ||
            offset == member_offsets.end() || *element >= 4096)
            return out;
        out.offsets[k] = offset->second + *element * 16 + *component * 4;
    }
    const Place &in = places[input], &u = places[buffer];
    if (in.location == UINT32_MAX || !in.flat_on_screen || u.set == UINT32_MAX || u.binding == UINT32_MAX) return out;
    out.location = in.location, out.uniform_set = u.set, out.uniform_binding = u.binding;

    // The image is the target itself, read where the pixel is: OpImageRead at (0, 0).
    uint32_t i32 = 0, pair = 0;
    for (const Inst& i : m.insts)
        if (op(i) == kOpTypeInt && i.size() == 4 && i[2] == 32 && i[3] == 1) i32 = i[1];
    std::vector<Inst> added;
    if (!i32) added.push_back(make(kOpTypeInt, {i32 = m.bound++, 32, 1}));
    for (const Inst& i : m.insts)
        if (op(i) == kOpTypeVector && i[2] == i32 && i[3] == 2) pair = i[1];
    if (!pair) added.push_back(make(kOpTypeVector, {pair = m.bound++, i32, 2}));
    const uint32_t here = m.bound++;
    added.push_back(make(kOpConstantNull, {pair, here}));
    const uint32_t image_id = m.insts[image_type][1];
    m.insts[image_type] = make(kOpTypeImage, {image_id, ty.f32, kSubpassData, 0, 0, 0, 2, 0});
    m.insts[pointer][3] = image_id;
    m.insts[load][1] = image_id;
    m.insts[sample] = make(kOpImageRead, {read[1], read[2], loaded, here});
    m.insts[sampled_type].clear();
    for (Inst& i : m.insts)
        if (!i.empty() && op(i) == kOpName && i[1] == sampler_type) i.clear();
    const size_t function = first_function(m);
    m.insts.insert(m.insts.begin() + std::ptrdiff_t(function), std::make_move_iterator(added.begin()), std::make_move_iterator(added.end()));
    m.insts.insert(m.insts.begin() + std::ptrdiff_t(decorations), make(kOpDecorate, {variable, kInputAttachmentIndex, attachment}));
    m.insts.insert(m.insts.begin() + std::ptrdiff_t(capabilities), make(kOpCapability, {kInputAttachment}));
    std::erase_if(m.insts, [](const Inst& i) { return i.empty(); });
    out.words = m.words();
    return out;
}

SpirvPatch patch_spirv(std::span<const uint32_t> spirv, bool vertex, const SpirvLimits& limits, uint32_t uint_inputs,
                       uint32_t sint_inputs, uint32_t float_inputs, uint32_t unwritten_inputs, bool plain) {
    SpirvPatch out;
    Module m;
    if (vertex) unwritten_inputs = 0, plain = false;
    if (!(vertex && (uint_inputs | sint_inputs)) && !unwritten_inputs && !plain && !worth_editing(spirv, vertex)) return out;
    if (!m.parse(spirv)) return out;
    const uint32_t dropped = vertex ? drop_unread_inputs(m) : 0;
    if (vertex && (uint_inputs | sint_inputs)) out.integer_inputs = integer_inputs(m, uint_inputs, sint_inputs, float_inputs);
    if (unwritten_inputs) out.fixed_inputs = fixed_inputs(m, unwritten_inputs);
    if (plain) out.no_alpha_test = drop_alpha_test(m), out.own_depth = drop_own_depth(m);
    out.clip_trimmed = trim_clip(m, limits);
    if (dropped || out.no_alpha_test || out.own_depth || out.fixed_inputs || out.integer_inputs || out.clip_trimmed) out.words = m.words();
    return out;
}

}  // namespace nx::render::detail
