#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <vector>

namespace atr {

/**
 * Hash map from object addresses to small values, for bookkeeping inside hooks
 * which run for every sprite. Entries live in one array, so a lookup normally
 * touches a single cache line and nothing is allocated per entry.
 *
 * Pointers returned by find() and insert() are valid until the next insertion
 * or removal.
 */
template <class Value>
class PointerMap {
    static_assert(std::is_trivially_copyable_v<Value>);

public:
    std::size_t size() const { return m_size; }
    std::size_t capacity() const { return m_entries.size(); }
    bool empty() const { return m_size == 0; }

    Value* find(void const* key) {
        if (!key || !m_size) return nullptr;
        for (auto index = home(key);; index = next(index)) {
            auto& entry = m_entries[index];
            if (entry.key == key) return &entry.value;
            if (!entry.key) return nullptr;
        }
    }

    bool contains(void const* key) { return find(key) != nullptr; }

    /** The value stored for key, inserting a default value when it is new. */
    std::pair<Value*, bool> insert(void const* key) {
        // Growing at 70% keeps probe sequences short.
        if ((m_size + 1) * 10 > m_entries.size() * 7) resize(m_entries.empty() ? kSmallest : m_entries.size() * 2);
        for (auto index = home(key);; index = next(index)) {
            auto& entry = m_entries[index];
            if (entry.key == key) return {&entry.value, false};
            if (!entry.key) {
                entry = {key, Value{}};
                ++m_size;
                return {&entry.value, true};
            }
        }
    }

    /** Remove key, passing its value to removed. Returns whether it was present. */
    template <class Removed>
    bool erase(void const* key, Removed&& removed) {
        if (!key || !m_size) return false;
        auto index = home(key);
        while (m_entries[index].key != key) {
            if (!m_entries[index].key) return false;
            index = next(index);
        }
        auto const value = m_entries[index].value;
        // Close the gap instead of leaving a tombstone: levels create and
        // destroy sprites constantly, and tombstones would slow every lookup.
        for (auto probe = next(index); m_entries[probe].key; probe = next(probe)) {
            auto const wanted = home(m_entries[probe].key);
            auto const distanceToGap = (probe - index) & m_mask;
            auto const distanceToHome = (probe - wanted) & m_mask;
            if (distanceToHome < distanceToGap) continue;
            m_entries[index] = m_entries[probe];
            index = probe;
        }
        m_entries[index] = {};
        --m_size;
        removed(value);
        return true;
    }

    bool erase(void const* key) { return erase(key, [](Value const&) {}); }

    /** Give back memory if most of it is unused, as after leaving a large level. */
    void shrink() {
        auto capacity = kSmallest;
        // Leaves room, so that growing again is not needed right away.
        while (m_size * 4 > capacity) capacity *= 2;
        if (capacity * 4 <= m_entries.size()) resize(capacity);
    }

    /** Visit every entry. The callback must not change the map. */
    template <class Visit>
    void forEach(Visit&& visit) {
        for (auto& entry : m_entries)
            if (entry.key) visit(entry.key, entry.value);
    }

private:
    static constexpr std::size_t kSmallest = 64;
    struct Entry {
        void const* key = nullptr;
        Value value{};
    };

    std::size_t home(void const* key) const {
        // Heap addresses share their low bits; the multiplication moves the
        // entropy to the top, which is what the shift keeps.
        return static_cast<std::size_t>(
            (reinterpret_cast<std::uintptr_t>(key) * 0x9E3779B97F4A7C15ull) >> m_shift);
    }
    std::size_t next(std::size_t index) const { return (index + 1) & m_mask; }

    /** The capacity must be a power of two. */
    void resize(std::size_t capacity) {
        std::vector<Entry> old(capacity);
        old.swap(m_entries);
        m_mask = capacity - 1;
        m_shift = 64;
        for (auto bits = capacity; bits > 1; bits >>= 1) --m_shift;
        for (auto const& entry : old) {
            if (!entry.key) continue;
            auto index = home(entry.key);
            while (m_entries[index].key) index = next(index);
            m_entries[index] = entry;
        }
    }

    std::vector<Entry> m_entries;
    std::size_t m_size = 0;
    std::size_t m_mask = 0;
    unsigned m_shift = 64;
};

}
