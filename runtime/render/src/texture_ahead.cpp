#include "texture_ahead.hpp"

#include <algorithm>
#include <new>
#include <system_error>
#include <thread>
#include <utility>

#include "pipeline_store.hpp"  // hash64, lower_this_thread
#include "qilin/host/short_memory.hpp"

namespace nx::render::detail {

namespace {

bool worth_it(const TextureDesc& d, const HostFormat& f) {
    return f.decode && f.upload && d.memory && d.storage_size && d.storage_size <= TextureAhead::kMostBytes &&
           !d.render_target && !d.window && d.samples <= 1;
}

uint64_t memory_hash(const TextureDesc& d) { return hash64(d.memory, static_cast<size_t>(d.storage_size)); }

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
    bytes_ -= e.data.bytes.capacity();
    held_.erase(*e.ready);
    e.ready.reset();
}

void TextureAhead::drop(Entry& e) {
    unlink_ready(e);
    e.data = {};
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
    if (e.queued) {
        queue_.splice(queue_.end(), queue_, *e.queued);
    } else {
        e.queued = queue_.insert(queue_.end(), id);
    }
    wake_.notify_one();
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

void TextureAhead::written(TextureId id) try {
    if (!tracked_.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(mutex_);
    const auto it = entries_.find(id);
    if (it == entries_.end()) return;
    drop(it->second);
    enqueue(id, it->second);
} catch (const std::bad_alloc&) {
}

void TextureAhead::forget(TextureId id) {
    if (!tracked_.load(std::memory_order_acquire)) return;
    const std::lock_guard lock(mutex_);
    if (const auto it = entries_.find(id); it != entries_.end()) erase(it);
}

bool TextureAhead::take(TextureId id, const TextureDesc& desc, LinearData& out) {
    if (!tracked_.load(std::memory_order_acquire)) return false;
    uint64_t hash = 0;
    LinearData decoded;
    {
        const std::lock_guard lock(mutex_);
        const auto it = entries_.find(id);
        if (it == entries_.end()) return false;
        Entry& e = it->second;
        const bool ready = e.ready && same(e.desc, desc);
        if (ready) {
            unlink_ready(e);
            decoded = std::move(e.data);
            hash = e.hash;
        } else {
            ++counts_.late;
        }
        drop(e);
        cancel(e);
        e.turn = ++turns_;  // discard any in-flight result; written() can queue a new decode
        if (!ready) return false;
    }
    const bool unchanged = memory_hash(desc) == hash;
    if (unchanged) {
        out.bytes.swap(decoded.bytes);
        out.regions.swap(decoded.regions);
    }
    const std::lock_guard lock(mutex_);
    ++(unchanged ? counts_.used : counts_.changed);
    return unchanged;
}

void TextureAhead::leave_memory(const uint8_t* memory, uint64_t size) {
    if (!size) return;
    const auto lies_there = [&](const TextureDesc& d) {
        const auto at = reinterpret_cast<uintptr_t>(d.memory), from = reinterpret_cast<uintptr_t>(memory);
        return at < from ? from - at < d.storage_size : at - from < size;
    };
    std::unique_lock lock(mutex_);
    // Remove ready and in-flight entries too, so an old decode or written() cannot revive them.
    for (auto it = entries_.begin(); it != entries_.end();) {
        if (lies_there(it->second.desc)) it = erase(it);
        else ++it;
    }
    idle_.notify_all();
    idle_.wait(lock, [&] { return !busy_ || !lies_there(reading_); });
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
    LinearData elements;  // (its working memory, kept from one to the next)
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return !queue_.empty(); });
        const TextureId id = queue_.front();
        Entry& job = entries_.find(id)->second;
        job.queued.reset();
        queue_.pop_front();
        const uint64_t turn = job.turn;
        const TextureDesc desc = job.desc;
        const HostFormat format = job.format;
        busy_ = true;
        reading_ = desc;
        lock.unlock();
        LinearData data;
        data.elements.swap(elements.elements);
        // The hash first: memory changed while it is read then can't pass for what was decoded.
        const uint64_t hash = memory_hash(desc);
        const bool decoded = [&] {
            const qilin::host::MayFail spare;  // (a head start isn't worth waiting for memory)
            return linear_data(desc, format, data, {}, false, kMostBytes);
        }();
        elements.elements.swap(data.elements);
        data.elements = {};
        lock.lock();
        busy_ = false;
        const auto now = entries_.find(id);
        if (decoded && now != entries_.end() && now->second.turn == turn) {
            Entry& e = now->second;
            try {
                e.ready = held_.insert(held_.end(), id);
                e.data = std::move(data);
                e.hash = hash;
                bytes_ += e.data.bytes.capacity();
                ++counts_.decoded;
            } catch (const std::bad_alloc&) {
                // The upload can decode this texture when it is needed.
            }
        }
        // The oldest that nothing has drawn make room.
        while (bytes_ > kMostBytes) drop(entries_.find(held_.front())->second);
        if (elements.elements.capacity() > (size_t{16} << 20)) elements = {};
        idle_.notify_all();
    }
}

}  // namespace nx::render::detail
