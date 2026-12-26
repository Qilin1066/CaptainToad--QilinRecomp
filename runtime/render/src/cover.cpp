// Draws that cover a pass (cover.hpp).
#include "cover.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <map>
#include <optional>
#include <utility>

namespace nx::render::detail {

// One pass over the module: a straight line of instructions, so that every value is known where it is used. What isn't
// understood is `unknown`, and only matters where the position comes from it.
struct PositionReader {
    using Do = PositionCode::Do;
    using Step = PositionCode::Step;
    static constexpr uint32_t kUnknown = UINT32_MAX;
    static constexpr size_t kHeader = 5;

    PositionCode& out;
    uint32_t beside = kUnknown;  // an output's location (kUnknown: none asked for)
    struct Id {
        const uint32_t* made = nullptr;  // a type's, constant's or variable's instruction, or an access chain's
        uint32_t location = kUnknown, set = kUnknown, binding = kUnknown, stride = 0;
        uint32_t step = kUnknown;        // its value; of a scalar variable of the function's, the one it holds now
        uint32_t whole = kUnknown;       // a vector read from an input at once: its location
        uint32_t position = kUnknown;    // of a structure: its member that is gl_Position
    };
    std::vector<Id> ids;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> offsets;  // of a structure's members
    std::vector<Step> steps;

    const uint32_t* made(uint32_t id) const { return id < ids.size() ? ids[id].made : nullptr; }
    static uint32_t op(const uint32_t* i) { return i ? *i & 0xFFFF : 0; }
    static uint32_t size(const uint32_t* i) { return *i >> 16; }

    std::optional<uint32_t> index(uint32_t id) const {
        const uint32_t* const c = made(id);
        const uint32_t* const type = op(c) == 43 && size(c) == 4 ? made(c[1]) : nullptr;  // OpConstant of an OpTypeInt
        if (op(type) != 21 || type[2] != 32) return std::nullopt;
        return c[3];
    }
    bool is_float(uint32_t type) const { return op(made(type)) == 22 && made(type)[2] == 32; }
    uint32_t add(Step s) {
        steps.push_back(s);
        return uint32_t(steps.size() - 1);
    }
    template <class T>
    static uint32_t place(std::vector<T>& in, const T& what) {
        const auto it = std::ranges::find(in, what);
        if (it != in.end()) return uint32_t(it - in.begin());
        in.push_back(what);
        return uint32_t(in.size() - 1);
    }
    // The variable an access chain is into, and the type that points to.
    const uint32_t* variable(const uint32_t* chain) const {
        const uint32_t* const v = made(chain[3]);
        return op(v) == 59 ? v : nullptr;
    }
    uint32_t pointee(const uint32_t* v) const {
        const uint32_t* const p = made(v[1]);
        return op(p) == 32 && p[3] < ids.size() ? p[3] : 0;
    }

    uint32_t load(uint32_t type, uint32_t from) {
        const uint32_t* const p = made(from);
        if (op(p) == 59) return p[3] == 7 && is_float(type) ? ids[from].step : kUnknown;  // the function's own
        if (op(p) != 65 || !is_float(type)) return kUnknown;
        const uint32_t* const v = variable(p);
        if (!v) return kUnknown;
        const Id& of = ids[p[3]];
        uint32_t t = pointee(v);
        if (v[3] == 1) {  // an input: a component of a vector
            const auto k = size(p) == 5 ? index(p[4]) : std::nullopt;
            if (!k || of.location >= 32 || op(made(t)) != 23 || *k >= made(t)[3] || !is_float(made(t)[2])) return kUnknown;
            return add({Do::input, place(out.inputs_, {of.location, *k})});
        }
        if (v[3] == 3) {  // what it wrote before
            const auto member = index(p[4]), k = size(p) == 6 ? index(p[5]) : std::nullopt;
            const uint32_t position = ids[pointee(v)].position;
            return member && k && *k < 4 && *member == position ? out.out_[*k] : kUnknown;
        }
        if (v[3] != 2 || of.set == kUnknown || of.binding == kUnknown) return kUnknown;
        uint64_t at = 0;
        for (uint32_t k = 4; k < size(p); ++k) {
            const uint32_t* const outer = made(t);
            const auto n = index(p[k]);
            if (!n) return kUnknown;
            if (op(outer) == 30) {
                const auto offset = offsets.find({t, *n});
                if (offset == offsets.end() || *n + 2 >= size(outer)) return kUnknown;
                at += offset->second, t = outer[2 + *n];
            } else if (op(outer) == 28 && ids[t].stride) {
                at += uint64_t(*n) * ids[t].stride, t = outer[2];
            } else if (op(outer) == 23) {
                at += uint64_t(*n) * 4, t = outer[2];
            } else {
                return kUnknown;
            }
        }
        if (!is_float(t) || at > 0x10000) return kUnknown;
        return add({Do::uniform, place(out.uniforms_, {of.set, of.binding, uint32_t(at)})});
    }

    // False: a store that may be to the position, and isn't understood.
    bool store(uint32_t to, uint32_t what) {
        const uint32_t value = what < ids.size() ? ids[what].step : kUnknown;
        const uint32_t* const p = made(to);
        if (op(p) == 59) {
            if (p[3] == 3 && ids[pointee(p)].position != kUnknown) return false;  // the whole block
            if (p[3] == 3 && beside != kUnknown && ids[to].location == beside) return false;
            if (p[3] == 7) ids[to].step = value;
            return true;
        }
        if (op(p) != 65) return false;
        const uint32_t* const v = variable(p);
        if (!v) return false;
        if (v[3] == 7) return true;  // (into a vector of the function's own: its loads are unknown)
        if (v[3] != 3) return true;
        const uint32_t member = ids[pointee(v)].position;
        if (member == kUnknown && beside != kUnknown && ids[p[3]].location == beside) {
            const auto k = size(p) == 5 ? index(p[4]) : std::nullopt;
            if (k && *k < 2) out.beside_[*k] = value;
            return k.has_value();
        }
        if (member == kUnknown) return true;
        const auto k = index(p[4]);
        if (!k) return false;
        if (*k != member) return true;
        if (size(p) == 5) {  // all of it at once
            if (what >= ids.size() || ids[what].whole == kUnknown) return false;
            for (uint32_t c = 0; c < 4; ++c) out.out_[c] = add({Do::input, place(out.inputs_, {ids[what].whole, c})});
            return true;
        }
        const auto component = size(p) == 6 ? index(p[5]) : std::nullopt;
        if (!component || *component > 3) return false;
        out.out_[*component] = value;
        return true;
    }

    uint32_t arithmetic(const uint32_t* i) {
        const auto of = [&](uint32_t k) { return k < size(i) && i[k] < ids.size() ? ids[i[k]].step : kUnknown; };
        const auto step = [&](Do what, uint32_t first, uint32_t count) {
            Step s{what};
            uint32_t* const to[] = {&s.a, &s.b, &s.c};
            for (uint32_t k = 0; k < count; ++k)
                if ((*to[k] = of(first + k)) == kUnknown) return kUnknown;
            return add(s);
        };
        switch (op(i)) {
            case 127: return step(Do::negate, 3, 1);
            case 129: return step(Do::add, 3, 2);
            case 131: return step(Do::subtract, 3, 2);
            case 133: return step(Do::multiply, 3, 2);
            case 136: return step(Do::divide, 3, 2);
            case 180: return step(Do::equal, 3, 2);
            case 184: return step(Do::less, 3, 2);
            case 186: return step(Do::greater, 3, 2);
            case 188: return step(Do::less_equal, 3, 2);
            case 190: return step(Do::greater_equal, 3, 2);
            case 169: return step(Do::select, 3, 3);
            case 12: return size(i) == 8 && i[4] == 50 ? step(Do::fma, 5, 3) : kUnknown;
            default: return kUnknown;
        }
    }

    bool read(std::span<const uint32_t> w) {
        if (w.size() < kHeader || w[0] != 0x07230203 || w[3] > 1u << 20) return false;
        ids.resize(w[3]);
        out.out_.fill(kUnknown);
        out.beside_.fill(kUnknown);
        bool code = false, done = false;
        for (size_t at = kHeader; at < w.size();) {
            const uint32_t* const i = &w[at];
            const uint32_t count = size(i), what = op(i);
            if (!count || count > w.size() - at) return false;
            at += count;
            if (!code) {
                if (what == 54) {
                    code = true;
                } else if (what == 71 && count == 4 && i[1] < ids.size()) {  // OpDecorate
                    if (i[2] == 30) ids[i[1]].location = i[3];
                    else if (i[2] == 34) ids[i[1]].set = i[3];
                    else if (i[2] == 33) ids[i[1]].binding = i[3];
                    else if (i[2] == 6) ids[i[1]].stride = i[3];
                    else if (i[2] == 11 && i[3] == 0) return false;  // a position outside a block
                } else if (what == 72 && count == 5 && i[1] < ids.size()) {  // OpMemberDecorate
                    if (i[3] == 35) offsets[{i[1], i[2]}] = i[4];
                    else if (i[3] == 11 && i[4] == 0) ids[i[1]].position = i[2];
                } else if (what >= 19 && what <= 33 && count >= 2 && i[1] < ids.size()) {  // types
                    if (count >= (what == 23 || what == 28 || what == 32 ? 4u : what == 21 ? 4u : what == 22 ? 3u : 2u)) ids[i[1]].made = i;
                } else if ((what == 41 || what == 42 || what == 48 || what == 49) && count == 3 && i[2] < ids.size()) {  // bools
                    ids[i[2]].step = add({Do::constant, 0, 0, 0, what == 41 || what == 48 ? 1.0f : 0.0f});
                } else if (what == 43 && count == 4 && i[2] < ids.size()) {
                    ids[i[2]].made = i;
                    if (is_float(i[1])) ids[i[2]].step = add({Do::constant, 0, 0, 0, std::bit_cast<float>(i[3])});
                } else if (what == 59 && count >= 4 && i[2] < ids.size()) {
                    ids[i[2]].made = i;
                }
                continue;
            }
            if (done) {  // a second function: not looked into
                if (what == 54) return false;
                continue;
            }
            switch (what) {
                case 8: case 248: case 317: continue;  // a line, a label, nothing
                case 59:
                    if (count != 4 || i[2] >= ids.size()) return false;
                    ids[i[2]].made = i;
                    continue;
                case 61:
                    if (count < 4 || i[2] >= ids.size()) return false;
                    ids[i[2]].step = load(i[1], i[3]);
                    if (const uint32_t* const v = made(i[3]); op(v) == 59 && v[3] == 1 && ids[i[3]].location < 32 && op(made(i[1])) == 23 &&
                                                              made(i[1])[3] == 4 && is_float(made(i[1])[2]))
                        ids[i[2]].whole = ids[i[3]].location;
                    continue;
                case 62:
                    if (count < 3 || !store(i[1], i[2])) return false;
                    continue;
                case 65:
                    if (count < 5 || i[2] >= ids.size()) return false;
                    ids[i[2]].made = i;
                    continue;
                case 253: done = true; continue;  // OpReturn
                // Calls, copies between variables, and ways through the code that part.
                case 57: case 63: case 64: case 245: case 246: case 247: case 249: case 250: case 251: case 252: case 254: case 255:
                    return false;
                default:
                    if (count > 3 && i[2] < ids.size() && (is_float(i[1]) || op(made(i[1])) == 20)) ids[i[2]].step = arithmetic(i);
                    continue;
            }
        }
        if (!done || std::ranges::find(out.out_, kUnknown) != out.out_.end()) return false;
        if (beside == kUnknown) out.beside_ = {out.out_[0], out.out_[1]};
        else if (std::ranges::find(out.beside_, kUnknown) != out.beside_.end()) return false;
        keep_needed();
        return true;
    }

    // The steps the position comes from, and the inputs and uniforms they read.
    void keep_needed() {
        const auto operands = [](Step& s, auto&& each) {
            if (s.what <= Do::uniform) return;
            each(s.a);
            if (s.what != Do::negate) each(s.b);
            if (s.what == Do::fma || s.what == Do::select) each(s.c);
        };
        std::vector<uint32_t> to(steps.size(), kUnknown);
        for (const uint32_t s : out.out_) to[s] = 0;
        for (const uint32_t s : out.beside_) to[s] = 0;
        for (size_t k = steps.size(); k-- > 0;)
            if (to[k] != kUnknown) operands(steps[k], [&](uint32_t s) { to[s] = 0; });
        const auto inputs = std::exchange(out.inputs_, {});
        const auto uniforms = std::exchange(out.uniforms_, {});
        for (size_t k = 0; k < steps.size(); ++k) {
            if (to[k] == kUnknown) continue;
            Step s = steps[k];
            operands(s, [&](uint32_t& from) { from = to[from]; });
            if (s.what == Do::input) s.a = place(out.inputs_, inputs[s.a]);
            if (s.what == Do::uniform) s.a = place(out.uniforms_, uniforms[s.a]);
            to[k] = uint32_t(out.steps_.size());
            out.steps_.push_back(s);
        }
        for (uint32_t& s : out.out_) s = to[s];
        for (uint32_t& s : out.beside_) s = to[s];
        out.values_.resize(out.steps_.size());
    }
};

PositionCode::PositionCode(std::span<const uint32_t> spirv, uint32_t beside) {
    PositionReader reader{*this, beside, {}, {}, {}};
    known_ = reader.read(spirv);
}

std::array<float, 4> PositionCode::run(std::span<const float> inputs, std::span<const float> uniforms) {
    for (size_t k = 0; k < steps_.size(); ++k) {
        const Step& s = steps_[k];
        const auto a = [&] { return values_[s.a]; };
        const auto b = [&] { return values_[s.b]; };
        const auto c = [&] { return values_[s.c]; };
        float v = 0;
        switch (s.what) {
            case Do::constant: v = s.value; break;
            case Do::input: v = inputs[s.a]; break;
            case Do::uniform: v = uniforms[s.a]; break;
            case Do::negate: v = -a(); break;
            case Do::add: v = a() + b(); break;
            case Do::subtract: v = a() - b(); break;
            case Do::multiply: v = a() * b(); break;
            case Do::divide: v = a() / b(); break;
            case Do::fma: v = a() * b() + c(); break;
            case Do::less: v = a() < b(); break;
            case Do::greater: v = a() > b(); break;
            case Do::less_equal: v = a() <= b(); break;
            case Do::greater_equal: v = a() >= b(); break;
            case Do::equal: v = a() == b(); break;
            case Do::select: v = a() != 0 ? b() : c(); break;
        }
        values_[k] = v;
    }
    return {values_[out_[0]], values_[out_[1]], values_[out_[2]], values_[out_[3]]};
}

bool own_pixel(std::span<const uint32_t> vertex_spirv, uint32_t location) {
    PositionCode code{vertex_spirv, location};
    std::array<float, 32> uniforms{};
    std::array<float, 16> inputs{};
    if (!code.known() || code.uniforms().size() > uniforms.size() || code.inputs().size() > inputs.size()) return false;
    // Both are plain arithmetic on the same numbers: the same for a score of vertices thrown at random, the same for all.
    uint32_t seed = 1;
    const auto any = [&] {
        seed = seed * 1664525u + 1013904223u;
        return float(seed >> 8) / float(1 << 22) - 2.0f;
    };
    int same = 0;
    for (int trial = 0; trial < 200 && same < 20; ++trial) {
        for (float& v : uniforms) v = any();
        for (float& v : inputs) v = any();
        std::array<float, 16> others{}, both{}, none{};
        for (size_t k = 0; k < others.size(); ++k) others[k] = any(), both[k] = inputs[k] + others[k];
        const float w[] = {code.run(others, uniforms)[3], code.run(both, uniforms)[3], code.run(none, uniforms)[3]};
        const std::array<float, 4> at = code.run(inputs, uniforms);
        if (!(std::abs(at[3] + w[0] - w[1] - w[2]) <= 1e-3f * (1 + std::abs(at[3]) + std::abs(w[0]) + std::abs(w[1]) + std::abs(w[2])))) return false;
        if (!(std::abs(at[3]) > 0.25f)) continue;
        const float x = 0.5f + at[0] / at[3] / 2, y = 0.5f - at[1] / at[3] / 2;
        const std::array<float, 2> given = code.beside();
        if (!(std::abs(given[0] - x) <= 1e-4f * (1 + std::abs(x))) || !(std::abs(given[1] - y) <= 1e-4f * (1 + std::abs(y)))) return false;
        ++same;
    }
    return same == 20;
}

namespace {
// Runs a fragment shader on numbers, up to its first branch. What isn't understood is `unknown`, and so is all that is
// made of it; what the texture gave is told apart by component.
struct CopyReader {
    static constexpr int kUnknown = -2, kNumber = -1;  // else: the component of the texture's colour
    struct Value {
        std::array<float, 4> f{};
        std::array<int, 4> what{kUnknown, kUnknown, kUnknown, kUnknown};
    };
    struct Id {
        const uint32_t* made = nullptr;
        uint32_t location = UINT32_MAX, builtin = UINT32_MAX, set = UINT32_MAX, binding = UINT32_MAX;
        Value value;  // a variable's: what it holds
    };
    std::vector<Id> ids;
    std::array<int, 4> written{kUnknown, kUnknown, kUnknown, kUnknown};
    uint32_t location = UINT32_MAX, texture = UINT32_MAX, looks = 0;
    const std::array<float, 4>& place;  // what every input holds
    float depth;                        // gl_FragCoord.w

    static uint32_t op(const uint32_t* i) { return i ? *i & 0xFFFF : 0; }
    const uint32_t* made(uint32_t id) const { return id < ids.size() ? ids[id].made : nullptr; }
    uint32_t parts(uint32_t type) const { return op(made(type)) == 23 ? std::min(made(type)[3], 4u) : 1; }
    uint32_t index(uint32_t id) const { return op(made(id)) == 43 ? made(id)[3] : UINT32_MAX; }

    Value input(uint32_t variable, uint32_t from, uint32_t count) {
        Value v;
        const Id& of = ids[variable];
        for (uint32_t k = 0; k < count && from + k < 4; ++k) {
            if (of.builtin == 15) {  // gl_FragCoord
                if (from + k == 3) v.f[k] = depth, v.what[k] = kNumber;
            } else if (of.location != UINT32_MAX) {
                if (location != UINT32_MAX && location != of.location) return {};
                location = of.location;
                v.f[k] = place[from + k], v.what[k] = kNumber;
            }
        }
        return v;
    }
    // A pointer's variable and, of a vector's component, which. False: not such a pointer.
    bool points(uint32_t pointer, uint32_t& variable, uint32_t& part) const {
        const uint32_t* const p = made(pointer);
        variable = pointer, part = UINT32_MAX;
        if (op(p) == 65) {
            if (*p >> 16 != 5) return false;
            variable = p[3], part = index(p[4]);
            if (part > 3) return false;
        }
        return op(made(variable)) == 59;
    }

    bool run(std::span<const uint32_t> w) {
        if (w.size() < 5 || w[0] != 0x07230203 || !w[3] || w[3] > 1u << 20) return false;
        ids.resize(w[3]);
        bool code = false, branched = false;
        for (size_t at = 5; at < w.size();) {
            const uint32_t* const i = &w[at];
            const uint32_t count = *i >> 16, what = op(i);
            if (!count || count > w.size() - at) return false;
            at += count;
            const auto id = [&](uint32_t k) { return k < count && i[k] < ids.size() ? i[k] : 0; };
            if (!code) {
                if (what == 54) code = true;
                else if (what == 71 && count == 4 && id(1)) {
                    Id& d = ids[i[1]];
                    if (i[2] == 30) d.location = i[3];
                    else if (i[2] == 11) d.builtin = i[3];
                    else if (i[2] == 34) d.set = i[3];
                    else if (i[2] == 33) d.binding = i[3];
                } else if (what >= 19 && what <= 33 && count >= 2 && id(1)) {
                    if (what != 23 || count == 4) ids[i[1]].made = i;
                } else if (what == 43 && count == 4 && id(2)) {
                    ids[i[2]].made = i;
                    if (op(made(i[1])) == 22) ids[i[2]].value.f[0] = std::bit_cast<float>(i[3]), ids[i[2]].value.what[0] = kNumber;
                } else if (what == 44 && count >= 4 && count <= 7 && id(2)) {  // OpConstantComposite
                    for (uint32_t k = 3; k < count; ++k)
                        if (id(k)) ids[i[2]].value.f[k - 3] = ids[i[k]].value.f[0], ids[i[2]].value.what[k - 3] = ids[i[k]].value.what[0];
                } else if (what == 59 && count >= 4 && id(2)) {
                    ids[i[2]].made = i;
                }
                continue;
            }
            if (what == 54 || what == 57) return false;  // another function, a call
            if (what == 62) {  // OpStore
                uint32_t variable = 0, part = 0;
                if (count < 3 || !id(1) || !id(2) || !points(i[1], variable, part)) return false;
                const Value& v = ids[i[2]].value;
                const uint32_t where = ids[variable].made[3];
                if (branched || (where != 3 && where != 7)) return false;
                if (where == 3 && ids[variable].location != 0) return false;  // (a second target, a depth)
                auto& f = ids[variable].value;
                if (part == UINT32_MAX) f = v;
                else f.f[part] = v.f[0], f.what[part] = v.what[0];
                if (where == 3) written = f.what;
                continue;
            }
            if (what == 252 || what == 253 || what == 56 || what == 248 || what == 247 || what == 8 || what == 317) continue;
            if (what == 249 || what == 250) {  // (what comes after only leaves pixels out: nothing is written any more)
                branched = true;
                continue;
            }
            if (count < 3 || !id(2)) return false;
            Id& out = ids[i[2]];
            const uint32_t n = parts(i[1]);
            const auto each = [&](uint32_t operands, auto&& make) {
                for (uint32_t k = 0; k < n; ++k) {
                    float in[3]{};
                    bool known = true;
                    for (uint32_t o = 0; o < operands; ++o) {
                        const Value& v = ids[id(3 + o)].value;
                        known = known && v.what[k] == kNumber, in[o] = v.f[k];
                    }
                    if (known) out.value.f[k] = make(in[0], in[1], in[2]), out.value.what[k] = kNumber;
                }
            };
            switch (what) {
                case 59: case 65:
                    if (count < 4) return false;
                    out.made = i;
                    continue;
                case 61: {
                    uint32_t variable = 0, part = 0;
                    if (!points(id(3), variable, part)) continue;
                    out.made = nullptr;
                    const uint32_t where = ids[variable].made[3];
                    if (where == 1) {
                        out.value = input(variable, part == UINT32_MAX ? 0 : part, n);
                    } else if (where == 7 || where == 3) {
                        const Value& held = ids[variable].value;
                        if (part == UINT32_MAX) out.value = held;
                        else out.value.f[0] = held.f[part], out.value.what[0] = held.what[part];
                    } else if (where == 0 && part == UINT32_MAX) {
                        out.made = ids[variable].made;  // (the texture itself)
                    }
                    continue;
                }
                case 79:
                    if (count < 6 || !id(3) || !id(4)) return false;
                    for (uint32_t k = 0; k < n && 5 + k < count; ++k) {
                        const uint32_t from = i[5 + k], first = parts_of(id(3));
                        const Value& v = ids[from < first ? id(3) : id(4)].value;
                        const uint32_t part = from < first ? from : from - first;
                        if (part < 4) out.value.f[k] = v.f[part], out.value.what[k] = v.what[part];
                    }
                    widths.push_back({i[2], n});
                    continue;
                case 80:
                    if (count != 3 + n) continue;  // (made of vectors)
                    for (uint32_t k = 0; k < n; ++k) out.value.f[k] = ids[id(3 + k)].value.f[0], out.value.what[k] = ids[id(3 + k)].value.what[0];
                    widths.push_back({i[2], n});
                    continue;
                case 81:
                    if (count == 5 && i[4] < 4) out.value.f[0] = ids[id(3)].value.f[i[4]], out.value.what[0] = ids[id(3)].value.what[i[4]];
                    continue;
                case 87: {  // OpImageSampleImplicitLod
                    const uint32_t* const from = made(id(3));
                    const Value& at_place = ids[id(4)].value;
                    if (++looks > 1 || op(from) != 59 || (count > 5 && i[5])) return false;
                    texture = from[2];
                    for (uint32_t k = 0; k < 2; ++k)
                        if (at_place.what[k] != kNumber || !(std::abs(at_place.f[k] - place[k]) <= 1e-6f * std::abs(place[k]))) return false;
                    out.value.what = {0, 1, 2, 3};
                    widths.push_back({i[2], 4});
                    continue;
                }
                case 127: each(1, [](float a, float, float) { return -a; }); continue;
                case 129: each(2, [](float a, float b, float) { return a + b; }); continue;
                case 131: each(2, [](float a, float b, float) { return a - b; }); continue;
                case 133: each(2, [](float a, float b, float) { return a * b; }); continue;
                case 136: each(2, [](float a, float b, float) { return a / b; }); continue;
                case 156: each(1, [](float a, float, float) { return std::isnan(a) ? 1.0f : 0.0f; }); continue;
                case 169: each(3, [](float a, float b, float c) { return a != 0 ? b : c; }); continue;
                // Stores and the like that have no result would have ended this above; the rest gives something not known.
                case 63: case 64: case 99: return false;
                default: continue;
            }
        }
        return code && looks == 1 && written == std::array<int, 4>{0, 1, 2, 3} && location != UINT32_MAX && ids[texture].set != UINT32_MAX &&
               ids[texture].binding != UINT32_MAX;
    }
    std::vector<std::pair<uint32_t, uint32_t>> widths;  // of vectors made here
    uint32_t parts_of(uint32_t id) const {
        for (const auto& [of, n] : widths)
            if (of == id) return n;
        return 4;
    }
};
}  // namespace

std::optional<PlainCopy> plain_copy(std::span<const uint32_t> fragment_spirv) {
    std::optional<PlainCopy> found;
    // (Numbers that a product or a sum with a constant can't bring back to themselves by chance, twice.)
    for (const std::array<float, 5>& t : {std::array{0.3712f, 0.8123f, 0.2291f, 0.6113f, 0.7071f}, std::array{0.9134f, 0.1377f, 0.5519f, 0.4021f, 1.9318f}}) {
        const std::array<float, 4> place{t[0], t[1], t[2], t[3]};
        CopyReader reader{{}, {CopyReader::kUnknown, CopyReader::kUnknown, CopyReader::kUnknown, CopyReader::kUnknown}, UINT32_MAX, UINT32_MAX, 0, place, t[4], {}};
        if (!reader.run(fragment_spirv)) return std::nullopt;
        found = PlainCopy{reader.location, reader.ids[reader.texture].set, reader.ids[reader.texture].binding};
    }
    return found;
}

bool covers(std::span<const std::array<float, 4>> positions, const VkViewport& viewport, uint32_t width, uint32_t height,
            bool minus_w, VkCullModeFlags cull, VkFrontFace front) {
    constexpr double kRoom = 0.25;     // of a pixel: positions are rounded to a fraction of one, and this isn't the GPU's arithmetic
    constexpr double kFar = 8192;      // (farther out a GPU may cut a triangle in pieces)
    struct Point {
        double x = 0, y = 0;
    };
    struct Triangle {
        std::array<Point, 3> at;
        std::array<const std::array<float, 4>*, 3> from;
    };
    const auto side = [](const Point& a, const Point& b, const Point& p) { return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x); };
    const Point corners[] = {{0.5 - kRoom, 0.5 - kRoom}, {width - 0.5 + kRoom, 0.5 - kRoom},
                             {width - 0.5 + kRoom, height - 0.5 + kRoom}, {0.5 - kRoom, height - 0.5 + kRoom}};
    // A convex outline has them all on one side.
    const auto holds = [&](std::span<const Point> outline) {
        int turn = 0;
        for (size_t k = 0; k < outline.size(); ++k) {
            const Point &a = outline[k], &b = outline[(k + 1) % outline.size()], &c = outline[(k + 2) % outline.size()];
            const double bend = side(a, b, c);
            if (!(std::abs(bend) > 1)) return false;
            const int s = bend > 0 ? 1 : -1;
            if (turn && s != turn) return false;
            turn = s;
            for (const Point& p : corners)
                if (!(side(a, b, p) * s >= 0)) return false;
        }
        return true;
    };
    std::array<Triangle, 6> all;
    size_t count = 0;
    for (size_t t = 0; t + 3 <= positions.size() && count < all.size(); t += 3) {
        Triangle& tri = all[count];
        bool sound = true;
        for (size_t k = 0; k < 3; ++k) {
            const std::array<float, 4>& p = positions[t + k];
            tri.from[k] = &p;
            const double x = viewport.x + (double(p[0]) / p[3] + 1) / 2 * viewport.width;
            const double y = viewport.y + (double(p[1]) / p[3] + 1) / 2 * viewport.height;
            tri.at[k] = {x, y};
            sound = sound && p[3] > 0 && p[2] <= p[3] && p[2] >= (minus_w ? -p[3] : 0.0f) && std::abs(x) < kFar && std::abs(y) < kFar;
        }
        if (!sound) continue;
        // (Vulkan's area is positive the other way round, y going down.)
        const double area = -side(tri.at[0], tri.at[1], tri.at[2]);
        if (!(std::abs(area) > 1)) continue;
        const bool faces = front == VK_FRONT_FACE_COUNTER_CLOCKWISE ? area > 0 : area < 0;
        if (cull & VkCullModeFlags(faces ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT)) continue;
        if (holds(tri.at)) return true;
        ++count;
    }
    // Two that share an edge, its ends the same to the bit: no pixel between them is left out.
    for (size_t s = 0; s < count; ++s)
        for (size_t t = s + 1; t < count; ++t)
            for (size_t k = 0; k < 3; ++k) {
                const auto &a = *all[s].from[k], &b = *all[s].from[(k + 1) % 3];
                for (size_t j = 0; j < 3; ++j) {
                    const auto &c = *all[t].from[j], &d = *all[t].from[(j + 1) % 3];
                    if (!((a == d && b == c) || (a == c && b == d))) continue;
                    const Point outline[] = {all[s].at[k], all[t].at[(j + 2) % 3], all[s].at[(k + 1) % 3], all[s].at[(k + 2) % 3]};
                    if (holds(outline)) return true;
                }
            }
    return false;
}

}  // namespace nx::render::detail
