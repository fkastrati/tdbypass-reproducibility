#pragma once

#include <bit>
#include <cstdint>
#include <string>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/Expression.h>

namespace tdbypass
{

struct Relation
{
    std::string name;
    double cardinality = 0.0;
    /// Of a row, which a row store reads whole; 0 counts only those the query references.
    int attributes = 0;
};

/// A column map reads a stored column; an expression map computes an attribute at `cost` per tuple (Sec. 4.1).
struct MapOperator
{
    std::string name;
    int relation = 0;
    double cost = 1.0;
    MapSet inputs = 0;
    bool column = false;
};

/// `maps` includes the inputs of its maps; `evaluation_cost` excludes them. An equality of a class equates the columns `left` and `right`.
struct Predicate
{
    std::string name;
    RelationSet relations = 0;
    double selectivity = 1.0;
    double evaluation_cost = 1.0;
    MapSet maps = 0;
    int equivalence = -1;
    int left = -1;
    int right = -1;

    bool isJoin() const { return std::popcount(relations) == 2; }

    bool hasSameParametersAs(const Predicate & other, bool with_maps = true) const
    {
        return selectivity == other.selectivity && evaluation_cost == other.evaluation_cost && isJoin() == other.isJoin()
            && (!with_maps || maps == other.maps);
    }
};

/// If the premises hold, the predicate has the value (Sec. 5.4). `satisfied` marks the premises that must be true.
struct Implication
{
    PredicateSet premises = 0;
    PredicateSet satisfied = 0;
    int predicate = 0;
    bool value = true;
};

/// Equalities that equate columns transitively, with the measured selectivity of every group of columns (JOB).
struct EquivalenceClass
{
    PredicateSet equalities = 0;
    std::vector<double> selectivity;
};

struct Query
{
    std::vector<Relation> relations;
    std::vector<Predicate> predicates;
    Formula condition = Formula::allOf({});
    std::vector<MapOperator> maps{};
    std::vector<Implication> implications{};
    RelationSet projected = ~RelationSet{0};
    bool distinct = false;
    std::vector<EquivalenceClass> classes{};
    PredicateSet equalities = 0;

    int predicateCount() const { return static_cast<int>(predicates.size()); }

    int relationCount() const { return static_cast<int>(relations.size()); }

    int mapCount() const { return static_cast<int>(maps.size()); }

    RelationSet allRelations() const
    {
        return relationCount() == 8 * static_cast<int>(sizeof(RelationSet)) ? ~RelationSet{0} : (RelationSet{1} << relationCount()) - 1;
    }

    RelationSet projection() const { return projected & allRelations(); }

    int projectedCount() const { return std::popcount(projection()); }

    double mapCost(MapSet chosen) const
    {
        double cost = 0.0;
        for (int map : members(chosen))
            cost += maps[map].cost;
        return cost;
    }

    MapSet mapsOn(MapSet chosen, RelationSet on) const
    {
        MapSet result = 0;
        for (int map : members(chosen))
        {
            if (on & relationBit(maps[map].relation))
                result |= mapBit(map);
        }
        return result;
    }

    /// For systems that evaluate maps with each predicate, without sharing them.
    double expressionCost(const Predicate & predicate) const { return predicate.evaluation_cost + mapCost(predicate.maps); }

    MapSet columnsOf(MapSet chosen) const
    {
        MapSet result = 0;
        for (int map : members(chosen))
            result |= maps[map].column ? mapBit(map) : MapSet{0};
        return result;
    }

    /// The maps that no other map of the set reads.
    MapSet topMaps(MapSet chosen) const
    {
        MapSet inputs = 0;
        for (int map : members(chosen))
            inputs |= maps[map].inputs;
        return chosen & ~inputs;
    }

    bool mapsAreValid() const
    {
        if (mapCount() > MAX_MAPS)
            return false;
        for (int map = 0; map < mapCount(); ++map)
        {
            if (maps[map].relation < 0 || maps[map].relation >= relationCount() || maps[map].cost < 0.0)
                return false;
            if (maps[map].column && (maps[map].inputs != 0 || maps[map].cost != 0.0))
                return false;
            const MapSet inputs = maps[map].inputs;
            if (inputs >= mapBit(map) || mapsOn(inputs, relationBit(maps[map].relation)) != inputs)
                return false;
        }
        for (const Predicate & predicate : predicates)
        {
            if (mapCount() < MAX_MAPS && predicate.maps >= (MapSet{1} << mapCount()))
                return false;
            if (mapsOn(predicate.maps, predicate.relations) != predicate.maps)
                return false;
            for (int map : members(predicate.maps))
            {
                if (!isSubset(maps[map].inputs, predicate.maps))
                    return false;
            }
        }
        return true;
    }
};

inline UInt32 equatedGroup(const Query & query, const EquivalenceClass & equivalence, int column, PredicateSet held)
{
    UInt32 group = UInt32{1} << column;
    for (bool grown = true; grown;)
    {
        grown = false;
        for (int predicate : members(static_cast<PredicateSet>(held & equivalence.equalities)))
        {
            const Predicate & equality = query.predicates[predicate];
            const UInt32 pair = UInt32{1} << equality.left | UInt32{1} << equality.right;
            if ((group & pair) != 0 && (group & pair) != pair)
            {
                group |= pair;
                grown = true;
            }
        }
    }
    return group;
}

/// The factor by which a true equality scales a result on which `held` is true; 1 if the others imply it.
inline double equalitySelectivityGiven(const Query & query, const Predicate & evaluated, PredicateSet held)
{
    const EquivalenceClass & equivalence = query.classes[evaluated.equivalence];
    const UInt32 left = equatedGroup(query, equivalence, evaluated.left, held);
    if ((left >> evaluated.right) & 1)
        return 1.0;
    const UInt32 right = equatedGroup(query, equivalence, evaluated.right, held);
    return equivalence.selectivity[left | right] / (equivalence.selectivity[left] * equivalence.selectivity[right]);
}

inline double selectivityGiven(const Query & query, int predicate, PredicateSet held)
{
    const Predicate & evaluated = query.predicates[predicate];
    return evaluated.equivalence < 0 ? evaluated.selectivity : equalitySelectivityGiven(query, evaluated, held);
}

inline double equalitiesFactor(const Query & query, PredicateSet inside, PredicateSet satisfied)
{
    const PredicateSet held = inside & satisfied & query.equalities;
    double factor = 1.0;
    for (const EquivalenceClass & equivalence : query.classes)
    {
        if ((held & equivalence.equalities) == 0)
            continue;
        const int columns = std::countr_zero(equivalence.selectivity.size());
        UInt32 seen = 0;
        for (int column = 0; column < columns; ++column)
        {
            if ((seen >> column) & 1)
                continue;
            const UInt32 group = equatedGroup(query, equivalence, column, held);
            seen |= group;
            if (std::popcount(group) > 1)
                factor *= equivalence.selectivity[group];
        }
    }
    for (int predicate : members(static_cast<PredicateSet>(inside & ~satisfied & query.equalities)))
    {
        factor *= 1.0 - selectivityGiven(query, predicate, held);
    }
    return factor;
}

inline double conditionProbability(const Query & query)
{
    const auto selectivity = [&query](int predicate) { return query.predicates[predicate].selectivity; };
    return query.condition.probability(query.equalities, query.equalities, selectivity)
        * equalitiesFactor(query, query.equalities, query.equalities);
}

/// Two bits per predicate, for at most 16 predicates.
using AssignmentKey = UInt32;
inline constexpr int MAX_KEY_PREDICATES = 16;

struct Assignment
{
    PredicateSet assigned = 0;
    PredicateSet satisfied = 0;

    constexpr Assignment with(int predicate, bool value) const
    {
        const PredicateSet bit = predicateBit(predicate);
        return {assigned | bit, value ? satisfied | bit : satisfied};
    }

    /// A pending literal is false with its two bits swapped, a code of its own.
    constexpr AssignmentKey key(PredicateSet pending) const { return (assigned & ~pending) << MAX_KEY_PREDICATES | satisfied | pending; }
};

}
