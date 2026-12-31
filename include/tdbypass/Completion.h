#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <utility>

#include <tdbypass/Bits.h>

namespace tdbypass
{

struct CompletionWork
{
    double candidates = 0.0;
    double tests = 0.0;
    double emitted = 0.0;
    double buffered = 0.0;
};

inline constexpr double COMPLETION_TIE_TOLERANCE = 1e-9;

/// Combines the components in ascending order of size and tests a pending literal once both of its components are combined (Sec. 2.1).
class Completion
{
public:
    int addComponent(double rows)
    {
        component_rows[component_count] = rows;
        return component_count++;
    }

    void addLiteral(int first, int second, double selectivity, double cost)
    {
        first_components[literal_count] = static_cast<UInt8>(first);
        second_components[literal_count] = static_cast<UInt8>(second);
        literal_selectivities[literal_count] = 1.0 - selectivity;
        literal_costs[literal_count] = cost;
        ++literal_count;
    }

    CompletionWork work() const
    {
        if (component_count == 0)
            return {0.0, 0.0, 1.0, 0.0};
        if (component_count <= 4)
            return workFor<4>();
        if (component_count <= 8)
            return workFor<8>();
        if (component_count <= 12)
            return workFor<12>();
        if (component_count <= 16)
            return workFor<16>();
        if (component_count <= 24)
            return workFor<24>();
        if constexpr (MAX_RELATIONS > 32)
        {
            if (component_count > 32)
                return workFor<64>();
        }
        return workFor<32>();
    }

private:
    /// Batcher's odd-even merge sort: its comparisons do not depend on the keys, so the sort has no branches.
    template <int size>
    static constexpr auto mergeNetwork()
    {
        constexpr int width = static_cast<int>(std::bit_ceil(static_cast<unsigned>(size)));
        std::array<std::pair<UInt8, UInt8>, width * width / 2 + 1> pairs{};
        int count = 0;
        for (int p = 1; p < width; p <<= 1)
        {
            for (int k = p; k >= 1; k >>= 1)
            {
                for (int j = k % p; j + k < width; j += 2 * k)
                {
                    for (int i = 0; i < k && i + j + k < size; ++i)
                    {
                        if ((i + j) / (2 * p) == (i + j + k) / (2 * p))
                        {
                            pairs[count++] = {static_cast<UInt8>(i + j), static_cast<UInt8>(i + j + k)};
                        }
                    }
                }
            }
        }
        return std::pair{pairs, count};
    }

    template <int size, size_t... at>
    static void exchangeAll(std::array<UInt64, size> & keys, std::index_sequence<at...>)
    {
        [[maybe_unused]] constexpr auto network = mergeNetwork<size>().first;
        ((exchange(keys[network[at].first], keys[network[at].second])), ...);
    }

    static void exchange(UInt64 & low, UInt64 & high)
    {
        const UInt64 first = low;
        const UInt64 second = high;
        low = std::min(first, second);
        high = std::max(first, second);
    }

    /// Sizes are not negative, so their bit patterns sort like the sizes.
    template <int width>
    CompletionWork workFor() const
    {
        std::array<UInt64, width> keys;
        keys.fill(~UInt64{0});
        for (int component = 0; component < component_count; ++component)
        {
            keys[component] = std::bit_cast<UInt64>(component_rows[component]);
        }
        exchangeAll<width>(keys, std::make_index_sequence<mergeNetwork<width>().second>());
        const auto sorted = [&keys](int at) { return std::bit_cast<double>(keys[at]); };
        RelationSet ends = RelationSet{1} << (component_count - 1);
        for (int at = 0; at + 1 < component_count; ++at)
        {
            const bool larger = sorted(at + 1) > sorted(at) * (1.0 + COMPLETION_TIE_TOLERANCE);
            ends |= static_cast<RelationSet>(larger) << at;
        }
        std::array<double, width> tests{};
        std::array<double, width> kept;
        kept.fill(1.0);
        for (int literal = 0; literal < literal_count; ++literal)
        {
            const UInt64 later = std::max(
                std::bit_cast<UInt64>(component_rows[first_components[literal]]),
                std::bit_cast<UInt64>(component_rows[second_components[literal]]));
            int start = 0;
            for (int at = 0; at < width; ++at)
                start += keys[at] < later;
            const int end = start + std::countr_zero(ends >> start);
            tests[end] += literal_costs[literal];
            kept[end] *= literal_selectivities[literal];
        }
        CompletionWork work;
        double accepted = sorted(0);
        for (int at = 1; at < component_count; ++at)
        {
            const double formed = accepted * sorted(at);
            work.buffered += sorted(at);
            work.candidates += formed;
            work.tests += formed * tests[at];
            accepted = formed * kept[at];
        }
        work.emitted = accepted;
        return work;
    }

    int component_count = 0;
    int literal_count = 0;
    std::array<double, MAX_RELATIONS> component_rows;
    std::array<UInt8, MAX_PREDICATES> first_components;
    std::array<UInt8, MAX_PREDICATES> second_components;
    std::array<double, MAX_PREDICATES> literal_selectivities;
    std::array<double, MAX_PREDICATES> literal_costs;
};

}
