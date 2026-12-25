// Shared basics: the arena every compiler structure lives in, interned names, and source spans.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace calx {

// A bump allocator. Everything the compiler builds for one run (tokens, syntax trees, types) is
// freed at once when the run ends, so nothing is freed one by one.
class Arena {
public:
    Arena() = default;
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    // Takes ownership of every block allocated in `other`, keeping all pointers into it valid.
    void adopt(Arena&& other) {
        if (other.blocks_.empty()) return;
        if (blocks_.empty()) {
            blocks_ = std::move(other.blocks_);
            used_ = other.used_;
            capacity_ = other.capacity_;
        } else {
            blocks_.insert(blocks_.begin(), std::make_move_iterator(other.blocks_.begin()),
                           std::make_move_iterator(other.blocks_.end()));
        }
        other.blocks_.clear();
        other.used_ = 0;
        other.capacity_ = 0;
    }

    void* allocate(std::size_t size, std::size_t align) {
        std::size_t at = (used_ + align - 1) & ~(align - 1);
        if (blocks_.empty() || at + size > capacity_) {
            // Each file is read into an arena of its own, and most are small, so the first block is
            // too, and each after it is twice the last, up to `kBlock`.
            std::size_t next = blocks_.empty() ? kFirstBlock : std::min(capacity_ * 2, kBlock);
            std::size_t want = std::max(size + align, next);
            // Not zeroed: everything is built in place by `make` or `copy`, which set every byte
            // they use, so zeroing first would only write each block twice.
            blocks_.push_back(std::unique_ptr<std::byte[]>(new std::byte[want]));
            capacity_ = want;
            at = (reinterpret_cast<std::uintptr_t>(blocks_.back().get()) % align == 0)
                     ? 0
                     : align - reinterpret_cast<std::uintptr_t>(blocks_.back().get()) % align;
        }
        used_ = at + size;
        return blocks_.back().get() + at;
    }

    template <typename T, typename... Args>
    T* make(Args&&... args) {
        return new (allocate(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
    }

    // A copy of `items` in the arena, as a span that lives as long as the arena.
    template <typename T>
    std::pair<T*, std::size_t> copy(const T* items, std::size_t count) {
        if (count == 0) return {nullptr, 0};
        T* out = static_cast<T*>(allocate(sizeof(T) * count, alignof(T)));
        for (std::size_t i = 0; i < count; i++) new (out + i) T(items[i]);
        return {out, count};
    }

    template <typename T>
    std::pair<T*, std::size_t> copy(const std::vector<T>& items) {
        return copy(items.data(), items.size());
    }

    template <typename T>
    std::pair<T*, std::size_t> make_slice(T item) {
        T* out = static_cast<T*>(allocate(sizeof(T), alignof(T)));
        new (out) T(std::move(item));
        return {out, 1};
    }

    std::string_view copy(std::string_view s) {
        char* out = static_cast<char*>(allocate(s.size() + 1, 1));
        std::memcpy(out, s.data(), s.size());
        out[s.size()] = '\0';
        return {out, s.size()};
    }

private:
    static constexpr std::size_t kFirstBlock = 1 << 14, kBlock = 1 << 20;
    std::vector<std::unique_ptr<std::byte[]>> blocks_;
    std::size_t used_ = 0;
    std::size_t capacity_ = 0;
};

// A read-only view of `count` items in the arena.
template <typename T>
struct Slice {
    T* data = nullptr;
    std::size_t count = 0;

    Slice() = default;
    Slice(std::pair<T*, std::size_t> p) : data(p.first), count(p.second) {}
    T* begin() const { return data; }
    T* end() const { return data + count; }
    std::size_t size() const { return count; }
    bool empty() const { return count == 0; }
    T& operator[](std::size_t i) const { return data[i]; }
};

// An interned name. Equal names have equal ids, so comparing names is comparing integers.
struct Name {
    std::uint32_t id = 0;  // 0 is "no name"
    bool operator==(const Name&) const = default;
    explicit operator bool() const { return id != 0; }
};

class Names {
public:
    Names() : instance_id_(next_instance_id_.fetch_add(1, std::memory_order_relaxed)) {
        for (auto& c : chunks_) c.store(nullptr, std::memory_order_relaxed);
        auto first = std::make_unique<std::string_view[]>(kChunkSize);
        first[0] = {};
        chunks_[0].store(first.get(), std::memory_order_release);
        chunk_owner_.push_back(std::move(first));
    }
    Names(const Names&) = delete;
    Names& operator=(const Names&) = delete;

    // Enables locking on `intern` while multiple threads lex/parse concurrently (nestable).
    void set_parallel(bool on) {
        if (on) parallel_depth_.fetch_add(1, std::memory_order_release);
        else parallel_depth_.fetch_sub(1, std::memory_order_acq_rel);
    }

    Name intern(std::string_view s) {
        std::uint64_t h = 14695981039346656037ull;
        for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
        if (h == 0) h = 1;
        bool par = parallel_depth_.load(std::memory_order_relaxed) > 0;
        if (!par) {
            Shard& sh = shards_[(h >> 10) & (kShards - 1)];
            std::uint32_t existing = sh.find(h, s);
            if (existing != 0) return Name{existing};
            std::string_view owned = arena_.copy(s);
            std::uint32_t id = count_++;
            std::size_t ci = id >> kChunkBits;
            std::size_t si = id & (kChunkSize - 1);
            std::string_view* chunk = chunks_[ci].load(std::memory_order_relaxed);
            if (!chunk) {
                auto fresh = std::make_unique<std::string_view[]>(kChunkSize);
                chunk = fresh.get();
                chunk_owner_.push_back(std::move(fresh));
                chunk[si] = owned;
                chunks_[ci].store(chunk, std::memory_order_release);
            } else {
                chunk[si] = owned;
            }
            sh.insert(h, owned, id);
            return Name{id};
        }
        return intern_parallel(s, h);
    }

    std::string_view text(Name n) const {
        const std::string_view* chunk = chunks_[n.id >> kChunkBits].load(std::memory_order_acquire);
        return chunk[n.id & (kChunkSize - 1)];
    }

private:
    // Lock-free thread-local direct-mapped cache during parallel parsing: eliminates mutex
    // contention on hot identifiers (`self`, `i32`, `String`, `len`, etc.) across all threads.
    struct TlSlot {
        std::uint64_t owner;
        std::uint64_t hash;
        const char* ptr;
        std::size_t len;
        std::uint32_t id;
    };
    static constexpr std::size_t kTlSize = 1024;
    static inline thread_local TlSlot tl_cache_[kTlSize] = {};

    Name intern_parallel(std::string_view s, std::uint64_t h) {
        TlSlot& tl = tl_cache_[h & (kTlSize - 1)];
        if (tl.owner == instance_id_ && tl.hash == h && tl.len == s.size() &&
            (s.empty() || std::memcmp(tl.ptr, s.data(), s.size()) == 0)) {
            return Name{tl.id};
        }
        Shard& sh = shards_[(h >> 10) & (kShards - 1)];
        std::unique_lock<std::mutex> lock(sh.mu);
        std::uint32_t existing = sh.find(h, s);
        if (existing != 0) {
            std::string_view key = text_unlocked(existing);
            tl = TlSlot{instance_id_, h, key.data(), key.size(), existing};
            return Name{existing};
        }
        std::string_view owned;
        std::uint32_t id;
        {
            std::lock_guard<std::mutex> alock(alloc_mu_);
            owned = arena_.copy(s);
            id = count_++;
            std::size_t ci = id >> kChunkBits;
            std::size_t si = id & (kChunkSize - 1);
            std::string_view* chunk = chunks_[ci].load(std::memory_order_relaxed);
            if (!chunk) {
                auto fresh = std::make_unique<std::string_view[]>(kChunkSize);
                chunk = fresh.get();
                chunk_owner_.push_back(std::move(fresh));
                chunk[si] = owned;
                chunks_[ci].store(chunk, std::memory_order_release);
            } else {
                chunk[si] = owned;
            }
        }
        sh.insert(h, owned, id);
        tl = TlSlot{instance_id_, h, owned.data(), owned.size(), id};
        return Name{id};
    }
    std::string_view text_unlocked(std::uint32_t id) const {
        const std::string_view* chunk = chunks_[id >> kChunkBits].load(std::memory_order_acquire);
        return chunk[id & (kChunkSize - 1)];
    }

    struct Slot {
        std::uint64_t hash = 0;  // 0 = empty
        std::string_view key;
        std::uint32_t id = 0;
    };

    // Flat open-addressing table: single hash pass, zero per-node heap allocations.
    struct Shard {
        std::mutex mu;
        std::vector<Slot> slots;
        std::size_t used = 0;

        std::uint32_t find(std::uint64_t h, std::string_view s) const {
            if (slots.empty()) return 0;
            std::size_t mask = slots.size() - 1;
            std::size_t idx = static_cast<std::size_t>(h) & mask;
            for (;;) {
                const Slot& sl = slots[idx];
                if (sl.hash == 0) return 0;
                if (sl.hash == h && sl.key == s) return sl.id;
                idx = (idx + 1) & mask;
            }
        }

        void grow() {
            std::size_t next_cap = slots.empty() ? 64 : slots.size() * 2;
            std::vector<Slot> fresh(next_cap);
            std::size_t mask = next_cap - 1;
            for (const Slot& sl : slots) {
                if (sl.hash == 0) continue;
                std::size_t idx = static_cast<std::size_t>(sl.hash) & mask;
                while (fresh[idx].hash != 0) idx = (idx + 1) & mask;
                fresh[idx] = sl;
            }
            slots = std::move(fresh);
        }

        void insert(std::uint64_t h, std::string_view key, std::uint32_t id) {
            if ((used + 1) * 10 >= slots.size() * 7) grow();
            std::size_t mask = slots.size() - 1;
            std::size_t idx = static_cast<std::size_t>(h) & mask;
            while (slots[idx].hash != 0) idx = (idx + 1) & mask;
            slots[idx] = Slot{h, key, id};
            used++;
        }
    };

    static inline std::atomic<std::uint64_t> next_instance_id_{1};
    static constexpr std::size_t kShards = 64;
    static constexpr std::size_t kChunkBits = 12;
    static constexpr std::size_t kChunkSize = std::size_t{1} << kChunkBits;
    static constexpr std::size_t kMaxChunks = 1024;  // up to 4M unique names
    std::uint64_t instance_id_ = 0;
    std::atomic<int> parallel_depth_{0};
    std::mutex alloc_mu_;
    Arena arena_;
    std::uint32_t count_ = 1;
    std::array<std::atomic<std::string_view*>, kMaxChunks> chunks_;
    std::vector<std::unique_ptr<std::string_view[]>> chunk_owner_;
    std::array<Shard, kShards> shards_;
};

// A byte range in one source file.
struct Span {
    std::uint32_t file = 0;
    std::uint32_t begin = 0;
    std::uint32_t end = 0;

    static Span join(Span a, Span b) { return Span{a.file, a.begin, b.end > a.end ? b.end : a.end}; }
};

}  // namespace calx

template <>
struct std::hash<calx::Name> {
    std::size_t operator()(calx::Name n) const noexcept { return n.id; }
};
