#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace tdbypass
{

using Int8 = int8_t;
using UInt8 = uint8_t;
using UInt16 = uint16_t;
using UInt32 = uint32_t;
using UInt64 = uint64_t;

using PredicateSet = UInt32;
using RelationSet = UInt32;
using PredicateSets = std::vector<PredicateSet>;
using RelationSets = std::vector<RelationSet>;
using LeafSet = UInt64;
using MapSet = UInt64;
inline constexpr int MAX_PREDICATES = 32;
inline constexpr int MAX_RELATIONS = 32;

inline constexpr int MAX_MAPS = 8 * static_cast<int>(sizeof(MapSet));
/// One leaf bit marks the constant TRUE.
inline constexpr int MAX_LEAVES = 8 * static_cast<int>(sizeof(LeafSet)) - 1;

constexpr PredicateSet predicateBit(int predicate) { return PredicateSet{1} << predicate; }

constexpr RelationSet relationBit(int relation) { return RelationSet{1} << relation; }

constexpr MapSet mapBit(int map) { return MapSet{1} << map; }

template <std::unsigned_integral Set>
constexpr int lowestMember(Set set)
{
    return std::countr_zero(set);
}

template <std::unsigned_integral Set>
constexpr bool isSubset(Set inner, Set outer)
{
    return static_cast<Set>(inner & ~outer) == 0;
}

template <std::unsigned_integral Set>
class Members
{
public:
    class Iterator
    {
    public:
        constexpr explicit Iterator(Set remaining_)
            : remaining(remaining_)
        {
        }

        constexpr int operator*() const { return std::countr_zero(remaining); }

        constexpr Iterator & operator++()
        {
            remaining = static_cast<Set>(remaining & (remaining - 1));
            return *this;
        }

        constexpr bool operator==(const Iterator &) const = default;

    private:
        Set remaining;
    };

    constexpr explicit Members(Set set_)
        : set(set_)
    {
    }

    constexpr Iterator begin() const { return Iterator{set}; }

    constexpr Iterator end() const { return Iterator{Set{0}}; }

private:
    Set set;
};

template <std::unsigned_integral Set>
constexpr Members<Set> members(Set set)
{
    return Members<Set>{set};
}

}
