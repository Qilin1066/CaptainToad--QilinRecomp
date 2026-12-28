#include "texture_ahead.hpp"

#include <algorithm>
#include <new>
#include <system_error>
#include <thread>
#include <utility>

#include "pipeline_store.hpp"  // lower_this_thread
#include "qilin/host/short_memory.hpp"

namespace nx::render::detail {

namespace {

bool worth_it(const TextureDesc& d, const HostFormat& f) {
    return f.decode && f.upload && d.memory && d.storage_size && d.storage_size <= TextureAhead::kMostBytes &&
           !d.render_target && !d.window && d.samples <= 1;
}

bool same(const TextureDesc& a, const TextureDesc& b) {
    return a.nvn_format == b.nvn_format && a.dim == b.dim && a.width == b.width && a.height == b.height &&
           a.depth == b.depth && a.levels == b.levels && a.memory == b.memory && a.storage_size == b.storage_size &&
           a.stride == b.stride && a.block_height_log2 == b.block_height_log2;
}

}  // namespace

TextureAhead& texture_ahead() {
    static TextureAhead* const ahead = new TextureAhead;
    return *ahead;
}

void TextureAhead::unlink_ready(Entry& e) {
    if (!e.ready) return;
    held_.erase(*e.ready);
    e.ready.reset();
}

LinearData TextureAhead::take_data(Entry& e) {
    bytes_ -= e.data.bytes.capacity();
    return std::exchange(e.data, {});
}

void TextureAhead::drop(Entry& e) {
    unlink_ready(e);
    (void)take_data(e);
}

TextureAhead::Entries::iterator TextureAhead::erase(Entries::iterator e) {
    cancel(e->second);
    drop(e->second);
    const auto next = entries_.erase(e);
    if (entries_.empty()) tracked_.store(false, std::memory_order_release);
    return next;
}

void TextureAhead::enqueue(TextureId id, Entry& e) {
    e.turn = ++turns_;
    const bool wake = queue_.empty();
    if (e.queued) {
        queue_.splice(queue_.end(), queue_, *e.queued);
    } else if (e.ready) {
        // Keep the node and output storage for the next decode. Clearing ready makes the old pixels unavailable.
        const auto node = *e.ready;
        queue_.splice(queue_.end(), held_, node);
        e.queued = node;
        e.ready.reset();
    } else {
        e.queued = queue_.insert(queue_.end(), id);
    }
    if (wake) wake_.notify_one();
}

void TextureAhead::cancel(Entry& e) {
    if (!e.queued) return;
    queue_.erase(*e.queued);
    e.queued.reset();
    if (queue_.empty()) idle_.notify_all();
}

void TextureAhead::want(TextureId id, const TextureDesc& desc) try {
    const HostFormat format = host_format(desc.nvn_format);
    const bool useful = worth_it(desc, format);
    if (!useful && !tracked_.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(mutex_);
    if (const auto known = entries_.find(id); known != entries_.end()) erase(known);
    if (refused_ || !useful) return;
    if (!started_) {
        // With two cores or three the renderer and the game have them all.
        if (std::thread::hardware_concurrency() < 4) return void(refused_ = true);
        try {
            std::thread([this] { work(); }).detach();
        } catch (const std::system_error&) {
            refused_ = true;
            return;
        }
        started_ = true;
    }
    Entry& e = entries_.try_emplace(id).first->second;
    tracked_.store(true, std::memory_order_release);
    e.desc = desc, e.format = format;
    enqueue(id, e);
} catch (const std::bad_alloc&) {  // (then it is decoded at its draw)
}

void TextureAhead::written(TextureId id) {
    written(std::span(&id, 1));
}

void TextureAhead::written(std::span<const TextureId> ids) {
    if (ids.empty() || !tracked_.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(mutex_);
    for (TextureId id : ids) {
        const auto it = entries_.find(id);
        if (it == entries_.end()) continue;
        try {
            enqueue(id, it->second);
        } catch (const std::bad_alloc&) {
            // An image that cannot be queued will be decoded at its draw. Invalidate the rest of the batch too.
        }
    }
}

void TextureAhead::forget(TextureId id) {
    if (!tracked_.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(mutex_);
    if (const auto it = entries_.find(id); it != entries_.end()) erase(it);
}

bool TextureAhead::take(TextureId id, const TextureDesc& desc, LinearData& out) {
    return take(id, desc, out, [](const TextureSourceCheck& source, const uint8_t* memory) {
        return source.fingerprint(memory);
    });
}

bool TextureAhead::take(TextureId id, const TextureDesc& desc, LinearData& out, Fingerprint fingerprint) {
    if (!tracked_.load(std::memory_order_acquire)) return false;
    TextureSourceCheck source;
    LinearData decoded;
    {
        const std::lock_guard lock(mutex_);
        const auto it = entries_.find(id);
        if (it == entries_.end()) return false;
        Entry& e = it->second;
        const bool ready = e.ready && same(e.desc, desc);
        if (ready) {
            unlink_ready(e);
            decoded = take_data(e);
            source = e.source;
        } else {
            ++counts_.late;
            drop(e);
        }
        cancel(e);
        e.turn = ++turns_;  // discard any in-flight result; written() can queue a new decode
        if (!ready) return false;
        checking_ = &desc;
    }
    const bool unchanged = fingerprint(source, desc.memory) == source.hash;
    if (unchanged) {
        out.bytes.swap(decoded.bytes);
        out.regions.swap(decoded.regions);
    }
    const std::lock_guard lock(mutex_);
    checking_ = nullptr;
    ++(unchanged ? counts_.used : counts_.changed);
    idle_.notify_all();
    return unchanged;
}

void TextureAhead::leave_memory(const uint8_t* memory, uint64_t size) {
    if (!size) return;
    const MemoryRange range = MemoryRange::from_size(reinterpret_cast<uintptr_t>(memory), size);
    leave_memory(std::span(&range, 1));
}

void TextureAhead::leave_memory(std::span<const MemoryRange> ranges) {
    if (ranges.empty()) return;
    const auto lies_there = [&](const TextureDesc& d) {
        return texture_memory_overlaps(d, ranges);
    };
    std::unique_lock lock(mutex_);
    // Remove ready and in-flight entries too, so an old decode or written() cannot revive them.
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (lies_there(it->second.desc)) it = erase(it);
        else ++it;
    }
    idle_.notify_all();
    idle_.wait(lock, [&] {
        return !lies_there(reading_) && (!checking_ || !lies_there(*checking_));
    });
}

bool TextureAhead::finish_read(TextureId id, uint64_t turn) {
    const std::lock_guard lock(mutex_);
    reading_ = {};
    idle_.notify_all();
    const auto current = entries_.find(id);
    return current != entries_.end() && current->second.turn == turn;
}

void TextureAhead::wait_idle() {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return !busy_ && (queue_.empty() || !started_); });
}

TextureAhead::Counts TextureAhead::counts() const {
    const std::lock_guard lock(mutex_);
    Counts c = counts_;
    c.ready = held_.size();
    return c;
}

void TextureAhead::work() {
    lower_this_thread();
    TextureScratch scratch;  // working memory kept from one decode to the next
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return !queue_.empty(); });
        const auto node = queue_.begin();
        const TextureId id = *node;
        Entry& job = entries_.find(id)->second;
        LinearData data = take_data(job);
        job.queued.reset();
        decoding_.splice(decoding_.end(), queue_, node);
        const uint64_t turn = job.turn;
        const TextureDesc desc = job.desc;
        const HostFormat format = job.format;
        busy_ = true;
        reading_ = desc;
        lock.unlock();
        data.scratch = std::move(scratch);
        TextureSourceCheck source;
        const bool decoded = [&] {
            const qilin::host::MayFail spare;  // (a head start isn't worth waiting for memory)
            const auto snapshot_ready = [&] { return finish_read(id, turn); };
            return linear_data(desc, format, data, {}, false, kMostBytes, &source, std::cref(snapshot_ready));
        }();
        scratch = std::move(data.scratch);
        lock.lock();
        busy_ = false;
        reading_ = {};  // The layout or snapshot allocation may have failed before finish_read.
        const auto now = entries_.find(id);
        if (decoded && now != entries_.end() && now->second.turn == turn) {
            Entry& e = now->second;
            held_.splice(held_.end(), decoding_, node);
            e.ready = node;
            e.data = std::move(data);
            e.source = source;
            bytes_ += e.data.bytes.capacity();
            ++counts_.decoded;
        } else {
            decoding_.erase(node);
        }
        // The oldest that nothing has drawn make room.
        while (bytes_ > kMostBytes) drop(entries_.find(held_.front())->second);
        if (scratch.capacity() > TextureScratch::kKeepBytes) scratch = {};
        idle_.notify_all();
    }
}

}  // namespace nx::render::detail
