#pragma once
// A command buffer's recording, and the way into it. The game records thousands of commands a frame through here, so
// each is made in its place in the list (never as a variant that is then moved in), and nothing is locked: NVN's
// command buffers are the caller's to synchronize, one thread at a time records into one.
#include <algorithm>
#include <array>
#include <memory>
#include <type_traits>
#include <utility>

#include "objects.hpp"

namespace nx::nvn {

struct CommandBuffer : Object {
    static constexpr uint64_t kLookups = 1;
    render::CommandList recording;
    // The memory the game hands over, and what recording "uses" of it. Engines read the used amount after
    // EndRecording (a list that used nothing is not submitted) and the free amount (to add memory in time): usage
    // grows with the commands recorded, survives recordings like real usage, and starts again when memory is added.
    // It never reaches the total, so the out-of-memory callback is never needed.
    uint64_t command_size = 0, control_size = 0;
    uint64_t command_base = 0, control_base = 0;  // usage before this recording
    uint64_t command_memory = 0;                  // GPU address of the memory added last
    size_t usual_commands = 0;                    // the longest of the last recordings: room made at once
    size_t usual_kept = 0, usual_calls = 0;       // and what they kept and called
    size_t set_aside = 0;                         // this recording's commands add() set aside
    render::SetStencilValues stencil;             // SetStencilRef / ValueMask / Mask, both faces

    template <class T>
    bool add(T&& command) {  // whether it was needed
        using Plain = std::remove_cvref_t<T>;
        auto& commands = recording.commands;
        // State set again to what this recording has set it to already (most of what a game sets: whole state objects
        // before each draw) is left out: it would only be read again at every replay.
        if (const size_t place = place_of<Plain>(command); place < kPlaces) {
            const uint32_t last = last_[place];
            if (last >= known_from_ && last < commands.size() && holds(commands[last], command)) return false;
            last_[place] = uint32_t(commands.size());
        }
        if (commands.size() == commands.capacity() && commands.size() >= 64) [[unlikely]] set_commands_aside();
        if constexpr (render::alternative_of<Plain, render::Command>)
            commands.emplace_back(std::in_place_type<Plain>, std::forward<T>(command));
        else  // (a large one: in its box)
            commands.emplace_back(recording.keep(Plain(std::forward<T>(command))));
        return true;
    }

    // What is set now isn't known any more: a recording begins, or lists were called that may have set anything.
    void forget_state() { known_from_ = uint32_t(recording.commands.size()); }

private:
    // The latest command of each kind of state (of each binding) in `recording`, by its number there. Nothing is
    // cleared when a recording begins: a number left over names no command, or not one of its kind and binding.
    static constexpr size_t kStages = 6, kUniforms = 18, kTextures = 32, kStreams = 16, kBlends = 8, kSingles = 24;
    static constexpr size_t kPlaces =
        kSingles + kBlends + kStreams + kStages * kUniforms + kStages * kTextures;
    std::array<uint32_t, kPlaces> last_{};
    uint32_t known_from_ = 0;

    template <class T, class... A>
    static constexpr size_t position_in = [] {
        size_t at = 0;
        const bool found = ((std::is_same_v<T, A> || (++at, false)) || ...);
        return found ? at : ~size_t{0};
    }();
    template <class T>
    static constexpr size_t single =
        position_in<T, render::SetRenderTargets, render::SetViewport, render::SetScissor, render::BindProgram,
                    render::SetTexturePool, render::SetSamplerPool, render::Boxed<render::SetVertexAttribs>,
                    render::Boxed<render::SetVertexStreams>, render::SetColorState, render::SetChannelMasks,
                    render::SetDepthStencil, render::SetPolygon, render::SetMultisample, render::SetBlendColor,
                    render::SetDepthBias, render::SetStencilValues, render::SetLineWidth, render::SetPointSize,
                    render::SetDepthRange, render::SetPrimitiveRestart, render::SetDepthClamp,
                    render::SetRasterizerDiscard, render::SetAlphaRef>;

    template <class T>
    static size_t place_of(const T& c) {
        constexpr size_t blends = kSingles, streams = blends + kBlends, uniforms = streams + kStreams,
                         textures = uniforms + kStages * kUniforms;
        if constexpr (std::is_same_v<T, render::SetBlend>) return c.target < kBlends ? blends + c.target : kPlaces;
        else if constexpr (std::is_same_v<T, render::BindVertexBuffer>)
            return c.index < kStreams ? streams + c.index : kPlaces;
        else if constexpr (std::is_same_v<T, render::BindUniformBuffer>)
            return size_t(c.stage) < kStages && c.index < kUniforms
                       ? uniforms + size_t(c.stage) * kUniforms + c.index : kPlaces;
        else if constexpr (std::is_same_v<T, render::BindTexture>)
            return size_t(c.stage) < kStages && c.index < kTextures
                       ? textures + size_t(c.stage) * kTextures + c.index : kPlaces;
        else return single<T> < kSingles ? single<T> : kPlaces;
    }
    template <class T>
    static bool holds(const render::Command& c, const T& command) {
        if constexpr (render::alternative_of<T, render::Command>) {
            const auto* held = std::get_if<T>(&c);
            if (!held) return false;
            if constexpr (requires { *held == command; }) return *held == command;
            else if constexpr (requires { &**held; }) return &**held == &*command;  // (boxed once for good)
            else return false;
        } else {
            const auto* held = std::get_if<render::Boxed<T>>(&c);
            if constexpr (requires { **held == command; }) return held && **held == command;
            else return false;
        }
    }

    // The room is full: the commands so far become a list this one calls, rather than all of them moved to a larger
    // place.
    void set_commands_aside() {
        auto& commands = recording.commands;
        auto part = std::make_shared<render::CommandList>();
        const size_t n = commands.size();
        part->commands.swap(commands);
        part->calls.swap(recording.calls);
        part->kept.swap(recording.kept);
        part->called = std::exchange(recording.called, 0);
        commands.reserve(std::max(n, std::min<size_t>(2 * n, 4096)));  // (few parts: each calls the one before)
        recording.call(std::move(part));
        set_aside += n;
        known_from_ = 0;
    }
};

// TOAD_NVN_STATS: how many of each command were recorded (nvn_queue.cpp).
extern const bool g_count_commands;
void count_command(size_t index);

// Appends a command to the list being recorded.
template <class T>
void record(uint64_t command_buffer, T&& command) {
    auto* const cb = get<CommandBuffer>(command_buffer);
    if (!cb) return;
    const bool added = cb->add(std::forward<T>(command));
    if (g_count_commands && added) [[unlikely]] count_command(cb->recording.commands.back().index());
}

}  // namespace nx::nvn
