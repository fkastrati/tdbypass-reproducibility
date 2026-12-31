#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>
#include <type_traits>
#include <vector>

#ifdef __linux__
#include <sys/mman.h>
#endif

#include <tdbypass/Bits.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

inline constexpr double NO_PLAN = std::numeric_limits<double>::infinity();
inline constexpr double UNLIMITED = std::numeric_limits<double>::infinity();
inline constexpr double NEVER_FAILED = -std::numeric_limits<double>::infinity();

template <typename Key>
inline constexpr Key VACANT_KEY = Key{};
template <>
inline constexpr UInt64 VACANT_KEY<UInt64> = ~UInt64{0};

inline UInt64 memoHash(UInt64 key) { return key * 0x9E3779B97F4A7C15ull; }

/// Allocates arrays of 4 MiB or more on huge pages, which spares the TLB misses of random lookups.
template <typename T>
struct HugePageAllocator
{
    using value_type = T;
    static constexpr size_t huge_page_size = size_t{2} << 20;

    HugePageAllocator() = default;

    template <typename U>
    HugePageAllocator(const HugePageAllocator<U> &)
    {
    }

    T * allocate(size_t count)
    {
        const size_t bytes = count * sizeof(T);
        if (bytes < 2 * huge_page_size)
            return static_cast<T *>(::operator new(bytes, std::align_val_t{alignof(T)}));
        const size_t rounded = (bytes + huge_page_size - 1) / huge_page_size * huge_page_size;
        void * memory = std::aligned_alloc(huge_page_size, rounded);
        if (memory == nullptr)
            throw std::bad_alloc();
#if defined(__linux__) && defined(MADV_HUGEPAGE)
        madvise(memory, rounded, MADV_HUGEPAGE);
#endif
        return static_cast<T *>(memory);
    }

    void deallocate(T * memory, size_t count)
    {
        if (count * sizeof(T) < 2 * huge_page_size)
            ::operator delete(memory, std::align_val_t{alignof(T)});
        else
            std::free(memory);
    }

    friend bool operator==(const HugePageAllocator &, const HugePageAllocator &) { return true; }
};

struct MemoChoice
{
    int predicate = -1;
    bool complement = false;
    PredicateSet unit = 0;
};

/// An entry of 32 bytes never spans two cache lines.
template <typename Key>
struct alignas(sizeof(Key) == sizeof(UInt64) ? 32 : alignof(Key)) BasicMemoEntry
{
    Key key = VACANT_KEY<Key>;
    double plan_cost = NO_PLAN;
    /// With a plan, it encodes the plan's choice instead.
    double failed_budget = NEVER_FAILED;
    double lower_bound = 0.0;

    bool hasPlan() const { return plan_cost != NO_PLAN; }

    void setPlan(double cost, const MemoChoice & choice)
    {
        plan_cost = cost;
        lower_bound = cost;
        failed_budget = static_cast<double>(
            static_cast<UInt64>(choice.unit) << 9 | static_cast<UInt64>(choice.predicate & 0xFF) << 1
            | static_cast<UInt64>(choice.complement));
    }
};

template <int word>
struct NoWord
{
    constexpr bool operator==(const NoWord &) const = default;
};

/// Adds words for the state of the extensions to a memo key without free bits.
template <typename Base, bool with_filters, bool with_components, bool with_implied = false, bool with_counts = false>
struct ExtendedKey
{
    Base base = VACANT_KEY<Base>;
    /// With all extensions, the key and three costs fit in 64 bytes.
    [[no_unique_address]] std::conditional_t<with_filters, UInt32, NoWord<0>> filters{};
    [[no_unique_address]] std::conditional_t<with_implied, PredicateSet, NoWord<2>> implied{};
    [[no_unique_address]] std::conditional_t<with_components, UInt64, NoWord<1>> components{};
    [[no_unique_address]] std::conditional_t<with_counts, UInt64, NoWord<3>> counts{};

    constexpr bool operator==(const ExtendedKey &) const = default;
};

template <typename Base, bool with_filters, bool with_components, bool with_implied, bool with_counts>
inline UInt64 memoHash(const ExtendedKey<Base, with_filters, with_components, with_implied, with_counts> & key)
{
    UInt64 hash = memoHash(key.base);
    if constexpr (with_filters)
        hash ^= UInt64{key.filters} * 0xD6E8FEB86659FD93ull;
    if constexpr (with_components)
        hash ^= key.components * 0xA0761D6478BD642Full;
    if constexpr (with_implied)
        hash ^= UInt64{key.implied} * 0xE7037ED1A0B428DBull;
    if constexpr (with_counts)
        hash ^= key.counts * 0x8EBC6AF09C88C6E3ull;
    return hash;
}

template <typename Key>
class BasicMemoTable
{
public:
    using Entry = BasicMemoEntry<Key>;
    template <typename T>
    using Array = std::vector<T, HugePageAllocator<T>>;

    explicit BasicMemoTable(int predicate_count = initial_bits)
        : shift(64 - std::clamp(predicate_count + 2, least_initial_bits, initial_bits))
        , mask((size_t{1} << (64 - shift)) - 1)
        , slots(mask + 1)
    {
    }

    /// The entry of the key or a vacant slot. The slots are searched in pairs, which share a cache line.
    const Entry & probe(const Key & key) const
    {
        const auto ends_at = [&key](const Entry & entry) { return (entry.key == key) | (entry.key == VACANT_KEY<Key>); };
        for (size_t slot = home(key);; slot = (slot + 2) & mask)
        {
            const Entry * pair = &slots[slot];
            const bool first = ends_at(pair[0]);
            const Entry & entry = pair[!first];
            if (first | ends_at(entry))
                return entry;
        }
    }

    const Entry * find(const Key & key) const
    {
        const Entry & entry = probe(key);
        return entry.key == key ? &entry : nullptr;
    }

    Entry & findOrInsert(const Key & key)
    {
        Entry * entry = const_cast<Entry *>(&probe(key));
        if (entry->key == key)
            return *entry;
        if ((entry_count + 1) * 2 > slots.size())
        {
            grow();
            entry = const_cast<Entry *>(&probe(key));
        }
        entry->key = key;
        ++entry_count;
        return *entry;
    }

    void prefetch(const Key & key) const { __builtin_prefetch(&slots[home(key)]); }

    size_t size() const { return entry_count; }

    /// Beyond 1 MiB, half of a usual second-level cache.
    bool outgrowsCache() const { return slots.size() * sizeof(Entry) > (size_t{1} << 20); }

private:
    static constexpr int least_initial_bits = 4;
    static constexpr int initial_bits = 12;

    size_t home(const Key & key) const { return memoHash(key) >> shift & ~size_t{1}; }

    void grow()
    {
        Array<Entry> previous(slots.size() * 2);
        previous.swap(slots);
        --shift;
        mask = slots.size() - 1;
        entry_count = 0;
        /// Which slots are vacant is hard to predict, so the others are first gathered without a branch.
        constexpr size_t batch_size = 16;
        std::array<UInt32, batch_size> occupied;
        for (size_t start = 0; start < previous.size(); start += batch_size)
        {
            size_t count = 0;
            for (size_t slot = start; slot < start + batch_size; ++slot)
            {
                occupied[count] = static_cast<UInt32>(slot);
                count += !(previous[slot].key == VACANT_KEY<Key>);
            }
            for (size_t i = 0; i < count; ++i)
            {
                const Entry & moved = previous[occupied[i]];
                const_cast<Entry &>(probe(moved.key)) = moved;
            }
            entry_count += count;
        }
    }

    int shift;
    size_t mask;
    Array<Entry> slots;
    size_t entry_count = 0;
};

}
