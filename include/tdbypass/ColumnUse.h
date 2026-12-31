#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <random>
#include <stdexcept>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

/// The values that tuples carry for later operators: map results, and RIDs of relations with columns still to be fetched (Sec. 4.1).
struct Carried
{
    MapSet values = 0;
    RelationSet rids = 0;
};

/// Tabulates the unions of maps for the subsets of predicate groups, so that the carried values are derived quickly.
class ColumnUse
{
public:
    explicit ColumnUse(const Query & query)
        : projected(query.projection())
    {
        const int predicates = query.predicateCount();
        const int maps = query.mapCount();
        for (const Predicate & predicate : query.predicates)
            mapped |= predicate.maps != 0;
        predicate_groups = mapped ? groupsOf(predicates) : 0;
        for (int group = 0; group < predicate_groups; ++group)
        {
            tabulate(
                used[group],
                predicates - group * group_size,
                [&](int member) -> Use
                {
                    const MapSet read_maps = query.predicates[group * group_size + member].maps;
                    return {read_maps, query.topMaps(read_maps)};
                });
        }
        for (int group = 0; mapped && group < groupsOf(maps); ++group)
        {
            const Read all = tabulate(
                group_reads[reading_groups],
                maps - group * group_size,
                [&](int member) -> Read
                {
                    const MapOperator & map = query.maps[group * group_size + member];
                    const RelationSet rid = map.column ? relationBit(map.relation) : 0;
                    return {map.inputs, static_cast<RelationSet>(rid & ~projected)};
                });
            if (all.values != 0 || all.rids != 0)
                reading_group[reading_groups++] = group;
        }
    }

    [[gnu::always_inline]] Carried carried(PredicateSet needed, MapSet available, MapSet within = ~MapSet{0}) const
    {
        Use use{0, 0};
        for (int group = 0; group < predicate_groups; ++group)
        {
            const Use & of_group = used[group][membersIn(needed, group)];
            use.maps |= of_group.maps;
            use.direct |= of_group.direct;
        }
        const MapSet outstanding = use.maps & ~available & within;
        Carried carried{use.direct, projected};
        for (int reading = 0; reading < reading_groups; ++reading)
        {
            const Read & of_group = group_reads[reading][membersIn(outstanding, reading_group[reading])];
            carried.values |= of_group.values;
            carried.rids |= of_group.rids;
        }
        carried.values &= available & within;
        return carried;
    }

private:
    static constexpr int group_size = sizeof(PredicateSet) > 4 ? 4 : 8;

    /// Without initializers, which would clear the tables of every query first.
    struct Use
    {
        MapSet maps;
        MapSet direct;
    };

    struct Read
    {
        MapSet values;
        RelationSet rids;
    };

    static constexpr int groupsOf(int count) { return (count + group_size - 1) / group_size; }

    template <typename Set>
    static unsigned membersIn(Set set, int group)
    {
        return static_cast<unsigned>(set >> (group * group_size)) & ((1u << group_size) - 1);
    }

    static Use united(const Use & a, const Use & b) { return {a.maps | b.maps, a.direct | b.direct}; }

    static Read united(const Read & a, const Read & b) { return {a.values | b.values, static_cast<RelationSet>(a.rids | b.rids)}; }

    template <typename Entry, typename MemberOf>
    static Entry tabulate(std::array<Entry, 1 << group_size> & table, int count, const MemberOf & member_of)
    {
        table[0] = {};
        int subsets = 1;
        for (int member = 0; member < std::min(count, group_size); ++member, subsets *= 2)
        {
            const Entry added = member_of(member);
            for (int subset = 0; subset < subsets; ++subset)
                table[subsets + subset] = united(table[subset], added);
        }
        return table[subsets - 1];
    }

    RelationSet projected = 0;
    int predicate_groups = 0;
    int reading_groups = 0;
    bool mapped = false;
    std::array<std::array<Use, 1 << group_size>, (MAX_PREDICATES + group_size - 1) / group_size> used;
    std::array<int, MAX_MAPS / group_size> reading_group;
    std::array<std::array<Read, 1 << group_size>, MAX_MAPS / group_size> group_reads;
};

/// The mean of TPC-H's eight tables (61 columns).
inline constexpr int ATTRIBUTES = 8;

/// Each side of a predicate reads column a or b of its relation; a twin reads what its source reads.
inline void addColumns(Query & query, UInt64 seed, const std::vector<int> & twin_of = {})
{
    for (Relation & relation : query.relations)
        relation.attributes = ATTRIBUTES;
    std::mt19937_64 random(seed ^ 0x3C6EF372FE94F82Bull);
    std::vector<std::array<int, 2>> columns(query.relationCount(), {-1, -1});
    for (int index = 0; index < query.predicateCount(); ++index)
    {
        if (!twin_of.empty() && twin_of[index] >= 0)
            continue;
        Predicate & predicate = query.predicates[index];
        for (const int relation : members(predicate.relations))
        {
            const auto which = static_cast<int>(random() % 2);
            int & map = columns[relation][which];
            if (map < 0)
            {
                if (query.mapCount() == MAX_MAPS)
                    throw std::length_error("too many columns for the map sets");
                query.maps.push_back({query.relations[relation].name + (which == 0 ? ".a" : ".b"), relation, 0.0, 0, true});
                map = query.mapCount() - 1;
            }
            predicate.maps |= mapBit(map);
        }
    }
    for (int index = 0; index < static_cast<int>(twin_of.size()); ++index)
    {
        if (twin_of[index] >= 0)
            query.predicates[index].maps = query.predicates[twin_of[index]].maps;
    }
}

}
