#pragma once

#include <algorithm>
#include <array>
#include <bit>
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

template <typename Key>
inline constexpr Key VACANT_KEY = Key{};
template <>
inline constexpr UInt32 VACANT_KEY<UInt32> = ~UInt32{0};

inline UInt64 memoHash(UInt64 key) { return key * 0x9E3779B97F4A7C15ull; }

/// Allocates arrays of 2 MiB or more on huge pages, which spares the TLB misses of random lookups.
template <typename T>
struct HugePageAllocator
{
    using value_type = T;
    static constexpr size_t huge_page_size = size_t{2} << 20;
    static constexpr std::align_val_t alignment{std::max(alignof(T), size_t{64})};

    HugePageAllocator() = default;

    template <typename U>
    HugePageAllocator(const HugePageAllocator<U> &)
    {
    }

    T * allocate(size_t count)
    {
        const size_t bytes = count * sizeof(T);
        if (bytes < huge_page_size)
            return static_cast<T *>(::operator new(bytes, alignment));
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
        if (count * sizeof(T) < huge_page_size)
            ::operator delete(memory, alignment);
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

struct NoFailedBudget
{
};

/// 16 bytes with the key of TDBypass without extensions.
template <typename MemoKey, bool with_failed_budget>
struct MemoEntry
{
    using Key = MemoKey;

    Key key = VACANT_KEY<Key>;
    UInt16 unit = 0;
    Int8 predicate = -1;
    UInt8 complement : 1 = false;
    UInt8 has_plan : 1 = false;
    /// The plan costs more than `bound`, not only at least as much.
    UInt8 exceeds_bound : 1 = false;
    /// The cost of the plan or, without a plan, a lower bound.
    double bound = 0.0;
    /// Only the rising budget needs it besides the bound.
    [[no_unique_address]] std::conditional_t<with_failed_budget, double, NoFailedBudget> failed_budget{};

    void setPlan(double cost, const MemoChoice & choice)
    {
        unit = static_cast<UInt16>(choice.unit);
        predicate = static_cast<Int8>(choice.predicate);
        complement = choice.complement;
        has_plan = true;
        bound = cost;
    }

    void raiseBound(double proven, bool exceeded)
    {
        if (has_plan || proven < bound)
            return;
        exceeds_bound = exceeded || (exceeds_bound && proven == bound);
        bound = proven;
    }
};

template <int word>
struct NoWord
{
    constexpr bool operator==(const NoWord &) const = default;
};

/// Adds words for the state of the extensions to a memo key. The derived filters take the bits above the n implied predicates.
template <typename Base, bool with_filters_or_implied, bool with_components, bool with_counts = false>
struct ExtendedKey
{
    Base base = VACANT_KEY<Base>;
    [[no_unique_address]] std::conditional_t<with_filters_or_implied, UInt32, NoWord<0>> filters_and_implied{};
    [[no_unique_address]] std::conditional_t<with_components, UInt64, NoWord<1>> components{};
    [[no_unique_address]] std::conditional_t<with_counts, UInt64, NoWord<2>> counts{};

    constexpr bool operator==(const ExtendedKey &) const = default;
};

template <typename Base, bool with_filters_or_implied, bool with_components, bool with_counts>
inline UInt64 memoHash(const ExtendedKey<Base, with_filters_or_implied, with_components, with_counts> & key)
{
    UInt64 hash = memoHash(key.base);
    if constexpr (with_filters_or_implied)
        hash ^= UInt64{key.filters_and_implied} * 0xD6E8FEB86659FD93ull;
    if constexpr (with_components)
        hash ^= key.components * 0xA0761D6478BD642Full;
    if constexpr (with_counts)
        hash ^= key.counts * 0x8EBC6AF09C88C6E3ull;
    return hash;
}

/// Open addressing for entries of at most 32 bytes. The slots are searched in pairs, which share a cache line.
template <typename Entry>
class MemoTable
{
public:
    using Key = typename Entry::Key;

    explicit MemoTable(int predicate_count)
        : shift(64 - std::clamp(predicate_count + 2, least_initial_bits, initial_bits))
        , mask((size_t{1} << (64 - shift)) - 1)
        , slots(mask + 1)
    {
    }

    /// The entry of the key or a vacant slot.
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
        Slots previous(slots.size() * 2);
        previous.swap(slots);
        --shift;
        mask = slots.size() - 1;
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
        }
    }

    using Slots = std::vector<Entry, HugePageAllocator<Entry>>;

    int shift;
    size_t mask;
    Slots slots;
    size_t entry_count = 0;
};

/// For larger entries. A bucket starts with one tag per entry, so most searches of absent keys read a single cache line.
template <typename Entry>
class SegmentedMemoTable
{
public:
    using Key = typename Entry::Key;

    /// The segments differ in size, so they grow at different times and never double the memory at once.
    explicit SegmentedMemoTable(int)
    {
        for (size_t i = 0; i < segments.size(); ++i)
            segments[i] = Segment(segments.size() + i);
    }

    /// The entry of the key or a vacant entry.
    const Entry & probe(const Key & key) const
    {
        static const Entry vacant{};
        const UInt64 hash = memoHash(key);
        const Entry * entry = segments[segmentOf(hash)].search(key, hash).entry;
        return entry != nullptr ? *entry : vacant;
    }

    Entry & findOrInsert(const Key & key)
    {
        const UInt64 hash = memoHash(key);
        Segment & segment = segments[segmentOf(hash)];
        const auto [entry, bucket] = segment.search(key, hash);
        if (entry != nullptr)
            return *const_cast<Entry *>(entry);
        if (!segment.isFull())
            return segment.insert(key, hash, bucket);
        segment.grow();
        return segment.insert(key, hash);
    }

    void prefetch(const Key & key) const
    {
        const UInt64 hash = memoHash(key);
        const Segment & segment = segments[segmentOf(hash)];
        const auto * bucket = reinterpret_cast<const char *>(&segment.buckets[segment.home(hash)]);
        /// The last of the four cache lines is rarely in use.
        __builtin_prefetch(bucket);
        __builtin_prefetch(bucket + 64);
        __builtin_prefetch(bucket + 128);
    }

    size_t size() const
    {
        size_t entries = 0;
        for (const Segment & segment : segments)
            entries += segment.entry_count;
        return entries;
    }

private:
    static constexpr int segment_bits = 4;
    static constexpr size_t bucket_size = 256;
    static constexpr int entries_per_bucket = (bucket_size - sizeof(UInt64)) / sizeof(Entry);

    /// A tag has its high bit set; zero marks a vacant place. The entries of vacant places are not initialized.
    struct alignas(bucket_size) Bucket
    {
        UInt64 tags = 0;

        union
        {
            std::array<Entry, entries_per_bucket> entries;
        };

        Bucket() { }

        int size() const { return (64 - std::countl_zero(tags)) / 8; }

        bool isFull() const { return size() == entries_per_bucket; }
    };

    struct Position
    {
        const Entry * entry;
        size_t bucket;
    };

    struct Segment
    {
        std::vector<Bucket, HugePageAllocator<Bucket>> buckets;
        size_t entry_count = 0;

        Segment() = default;

        explicit Segment(size_t bucket_count)
            : buckets(bucket_count)
        {
        }

        size_t home(UInt64 hash) const { return ((hash << segment_bits >> 32) * buckets.size()) >> 32; }

        size_t next(size_t bucket) const { return bucket + 1 < buckets.size() ? bucket + 1 : 0; }

        static UInt64 tagOf(UInt64 hash) { return (hash >> (32 - segment_bits) & 0x7F) | 0x80; }

        bool isFull() const { return (entry_count + 1) * 4 > buckets.size() * entries_per_bucket * 3; }

        /// The entry, or the bucket for its insertion.
        Position search(const Key & key, UInt64 hash) const
        {
            constexpr UInt64 low_bits = 0x0101010101010101ull;
            constexpr UInt64 high_bits = low_bits << 7;
            const UInt64 pattern = tagOf(hash) * low_bits;
            for (size_t at = home(hash);; at = next(at))
            {
                const Bucket & bucket = buckets[at];
                const UInt64 difference = bucket.tags ^ pattern;
                for (UInt64 equal = (difference - low_bits) & ~difference & high_bits; equal != 0; equal &= equal - 1)
                {
                    const Entry & entry = bucket.entries[std::countr_zero(equal) / 8];
                    if (entry.key == key)
                        return {&entry, at};
                }
                if (!bucket.isFull())
                    return {nullptr, at};
            }
        }

        Entry & insert(const Key & key, UInt64 hash, size_t at)
        {
            Bucket & bucket = buckets[at];
            const int place = bucket.size();
            bucket.tags |= tagOf(hash) << (8 * place);
            ++entry_count;
            Entry * entry = new (&bucket.entries[place]) Entry{};
            entry->key = key;
            return *entry;
        }

        Entry & insert(const Key & key, UInt64 hash)
        {
            size_t at = home(hash);
            while (buckets[at].isFull())
                at = next(at);
            return insert(key, hash, at);
        }

        void grow()
        {
            Segment larger(2 * buckets.size());
            for (const Bucket & bucket : buckets)
            {
                for (int i = 0; i < bucket.size(); ++i)
                    larger.insert(bucket.entries[i].key, memoHash(bucket.entries[i].key)) = bucket.entries[i];
            }
            *this = std::move(larger);
        }
    };

    static size_t segmentOf(UInt64 hash) { return hash >> (64 - segment_bits); }

    std::array<Segment, size_t{1} << segment_bits> segments;
};

}
