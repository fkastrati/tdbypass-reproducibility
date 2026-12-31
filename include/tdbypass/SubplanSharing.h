#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/ColumnUse.h>
#include <tdbypass/CostModel.h>
#include <tdbypass/Expression.h>
#include <tdbypass/MemoTable.h>
#include <tdbypass/Pruning.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

inline constexpr int MAX_JOIN_UNIT_PREDICATES = 16;
inline constexpr int MAX_PENDING_COMPOSITES = 4;

/// Operands of an AND/OR node evaluated as a unit: on one component, by a join unit on two, or by one composite hash join.
struct Unit
{
    PredicateSet predicates = 0;
    RelationSet component = 0;
    int node = -1;
    RelationSet partner = 0;
    bool composite = false;
    PredicateSet inner = 0;

    int leader() const { return lowestMember(predicates); }
};

struct NoComposites
{
    constexpr bool operator==(const NoComposites &) const = default;
};

/// The vacant key has every predicate both true and false.
template <bool with_composites>
struct BasicUnitKey
{
    using Composites = std::conditional_t<with_composites, UInt64, NoComposites>;

    UInt64 decisions = ~UInt64{0};
    UInt64 leaders = ~UInt64{0};
    [[no_unique_address]] Composites composites{};

    constexpr bool operator==(const BasicUnitKey &) const = default;
};

template <bool with_composites>
inline UInt64 memoHash(const BasicUnitKey<with_composites> & key)
{
    UInt64 hash = key.decisions ^ (key.leaders * 0xC2B2AE3D27D4EB4Full);
    if constexpr (with_composites)
        hash ^= key.composites * 0x165667B19E3779F9ull;
    return hash * 0x9E3779B97F4A7C15ull;
}

/// A false composite join decides only its inner keys; its pending keys take 16 bits each, in ascending order.
template <bool with_composites>
struct BasicUnitDecisions
{
    PredicateSet on_true = 0;
    PredicateSet on_false = 0;
    UInt64 leaders = 0;
    [[no_unique_address]] typename BasicUnitKey<with_composites>::Composites composites{};

    BasicUnitDecisions with(const Unit & unit, bool value) const
    {
        BasicUnitDecisions next = *this;
        const bool pending = with_composites && unit.composite && !value;
        const PredicateSet decided = pending ? unit.inner : unit.predicates;
        (value ? next.on_true : next.on_false) |= decided;
        for (int predicate : members(decided))
        {
            next.leaders |= static_cast<UInt64>(lowestMember(decided)) << (4 * predicate);
        }
        if constexpr (with_composites)
        {
            if (pending)
                next.composites = withPending(unit.predicates);
        }
        return next;
    }

    BasicUnitKey<with_composites> key(AssignmentKey literals) const
    {
        return {UInt64{literals} << 32 | UInt64{on_true} << 16 | on_false, leaders, composites};
    }

private:
    UInt64 withPending(PredicateSet keys) const
    requires with_composites
    {
        UInt64 rest = composites;
        UInt64 below = 0;
        int shift = 0;
        for (; rest != 0 && (rest & 0xFFFF) < keys; rest >>= 16, shift += 16)
            below |= (rest & 0xFFFF) << shift;
        return below | static_cast<UInt64>(keys) << shift | (shift < 48 ? rest << (shift + 16) : 0);
    }
};

/// A cost, stored as a negative number, or a lower bound.
class JoinCost
{
public:
    bool known() const { return std::signbit(value); }

    double cost() const { return -value; }

    double lowerBound() const { return std::abs(value); }

    bool exceeds(double budget) const { return value > budget; }

    void record(double cost) { value = -cost; }

    void recordFailure(double budget, double bound)
    {
        value = std::max({value, bound, std::nextafter(budget, std::numeric_limits<double>::infinity())});
    }

private:
    double value = 0.0;
};

/// The costs of join units, one per cache line. At its largest size of 512 MiB, it forgets the oldest cost of a bucket.
template <typename Key>
class JoinCostCache
{
public:
    /// The reference is valid until the next call.
    JoinCost & findOrInsert(const Key & key)
    {
        if (cost_count * 2 > buckets.size() * costs_per_bucket && buckets.size() < most_buckets)
            grow();
        for (Slot & slot : buckets[home(key)].slots)
        {
            if (slot.key == key)
                return slot.cost;
        }
        return insert(key);
    }

private:
    static constexpr int costs_per_bucket = 4;
    static constexpr size_t most_buckets = size_t{1} << 21;

    /// The vacant key has no predicates, which no join unit has.
    struct Slot
    {
        Key key{};
        JoinCost cost;
    };

    struct alignas(256) Bucket
    {
        std::array<Slot, costs_per_bucket> slots{};
    };

    using Buckets = std::vector<Bucket, HugePageAllocator<Bucket>>;

    size_t home(const Key & key) const { return memoHash(key) >> (64 - std::countr_zero(buckets.size())); }

    JoinCost & insert(const Key & key)
    {
        Bucket & bucket = buckets[home(key)];
        cost_count += bucket.slots.back().key == Key{};
        std::move_backward(bucket.slots.begin(), bucket.slots.end() - 1, bucket.slots.end());
        bucket.slots.front() = {key, JoinCost{}};
        return bucket.slots.front().cost;
    }

    void grow()
    {
        Buckets previous(buckets.size() * 2);
        previous.swap(buckets);
        cost_count = 0;
        for (const Bucket & bucket : previous)
        {
            for (const Slot & slot : bucket.slots)
            {
                if (!(slot.key == Key{}))
                    insert(slot.key) = slot.cost;
            }
        }
    }

    Buckets buckets{64};
    size_t cost_count = 0;
};

template <typename Costs, Extensions extensions>
class UnitEvaluator
{
    static_assert(extensions.anyUnits());

public:
    UnitEvaluator(const Query & query_, const BooleanExpression & expression_, const Costs & costs_)
        : query(query_)
        , expression(expression_)
        , costs(costs_)
        , columns(query_)
    {
        parents.assign(expression.getOperators().size(), -1);
        leaves.resize(parents.size());
        join_leaves.resize(parents.size());
        for (size_t node = 0; node < expression.getOperators().size(); ++node)
        {
            for (const BooleanExpression::Operand & operand : expression.getOperators()[node].operands)
            {
                leaves[node] |= operand.leaves;
                if (operand.node >= 0)
                    parents[operand.node] = static_cast<int>(node);
                else if (std::popcount(query_.predicates[operand.predicate].relations) == 2)
                {
                    join_leaves[node] |= predicateBit(operand.predicate);
                    joins |= predicateBit(operand.predicate);
                    if (expression.getOperators()[node].is_conjunction)
                        conjuncts |= predicateBit(operand.predicate);
                }
            }
        }
        for (const BooleanExpression::Operator & evaluated : expression.getOperators())
        {
            RelationSets & relations = operand_relations.emplace_back();
            for (const BooleanExpression::Operand & operand : evaluated.operands)
            {
                relations.push_back(
                    (operand.leaves & expression.getSharedLeaves()) == 0 ? relationsOf(static_cast<PredicateSet>(operand.leaves)) : 0);
            }
        }
    }

    bool canHaveComposites(PredicateSet eligible) const { return (eligible & conjuncts) != 0 && std::popcount(eligible & joins) >= 2; }

    template <typename Streams>
    void collect(Residual residual, const Streams & streams, std::vector<Unit> & units) const
    {
        const auto eligible = static_cast<PredicateSet>(expression.outstanding(residual) & ~expression.getSharedLeaves());
        if (std::popcount(eligible) < 2)
            return;
        const size_t first = units.size();
        const auto add = [&](const Unit & unit)
        {
            if (std::popcount(unit.predicates) < 2)
                return;
            if (unit.partner != 0 && !unit.composite && std::popcount(unit.predicates) > MAX_JOIN_UNIT_PREDICATES)
                return;
            const auto known = std::find_if(
                units.begin() + first,
                units.end(),
                [&](const Unit & other) { return other.predicates == unit.predicates && other.composite == unit.composite; });
            if (known == units.end())
                units.push_back(unit);
        };
        if constexpr (extensions.local_units || extensions.join_units)
            collectGroups(residual, streams, eligible, add);
        if constexpr (extensions.composite_joins)
        {
            if (canHaveComposites(eligible) && streams.pendingUnitCount() < MAX_PENDING_COMPOSITES)
            {
                collectComposites(streams, eligible, add);
            }
        }
    }

    /// If the cost exceeds the budget, only the lower bound is known.
    struct Bounded
    {
        double cost;
        double lower_bound;

        bool found() const { return !std::isinf(cost); }
    };

    template <bool complements, typename Streams>
    Bounded joinCostWithin(const Unit & unit, Residual residual, const Streams & streams, double budget)
    {
        JoinCost & entry = join_costs.findOrInsert(joinKey(unit, residual, streams));
        if (entry.known())
            return {entry.cost(), entry.cost()};
        if (entry.exceeds(budget))
            return {infinity, entry.lowerBound()};
        inner_costs.clear();
        const auto both = static_cast<RelationSet>(unit.component | unit.partner);
        const Bounded result
            = innerCost<complements>(unit.predicates, both, residual, streams, Assignment{}, expression.outstanding(residual), budget);
        /// The inner search does not touch this table, so `entry` is still valid.
        if (result.found())
            entry.record(result.cost);
        else
            entry.recordFailure(budget, result.lower_bound);
        return result;
    }

    double costPerTuple(const Unit & unit, Residual residual, MapSet available, double column)
    {
        return costPerTuple(unit.predicates, residual, available, column);
    }

    template <typename Streams>
    Carried carried(Residual residual, const Streams & streams, MapSet available) const
    {
        if (residual.isFalse())
            return {};
        return columns.carried(expression.outstanding(residual) | streams.getPending(), available);
    }

    double probability(const Unit & unit, Residual residual)
    {
        if (const auto known = probabilities.find(unit.predicates); known != probabilities.end())
            return known->second;
        const double result = probability(unit.node, residual.leaves & unit.predicates);
        probabilities.emplace(unit.predicates, result);
        return result;
    }

    Residual outcome(Residual residual, const Unit & unit, bool value) const
    {
        if (extensions.composite_joins && unit.composite && !value)
            return expression.assign(residual, lowestMember(unit.inner), false);
        return force(unit.node, unit.predicates, value, residual);
    }

private:
    static constexpr double infinity = std::numeric_limits<double>::infinity();

    template <typename Streams>
    auto joinKey(const Unit & unit, Residual residual, const Streams & streams) const
    {
        const auto both = static_cast<RelationSet>(unit.component | unit.partner);
        PredicateSet guards = 0;
        for (int literal : members(streams.getPending()))
        {
            if (isSubset(query.predicates[literal].relations, both))
                guards |= predicateBit(literal);
        }
        const auto [pending_units, pending_factor] = streams.pendingUnits(unit.component, unit.partner);
        const JoinUnitKey key{
            both,
            unit.component,
            static_cast<UInt16>(unit.predicates),
            static_cast<UInt16>(guards | pending_units),
            static_cast<UInt16>(streams.getPending()),
            pending_factor,
            streams.getAvailable(),
            residual.leaves,
            streams.rowsOf(unit.component),
            streams.rowsOf(unit.partner)};
        return key;
    }

    struct JoinUnitKey
    {
        RelationSet relations;
        RelationSet component;
        UInt16 predicates;
        UInt16 guards;
        UInt16 pending;
        double pending_factor;
        MapSet available;
        LeafSet residual;
        double component_rows;
        double partner_rows;

        bool operator==(const JoinUnitKey &) const = default;

        friend UInt64 memoHash(const JoinUnitKey & key)
        {
            UInt64 hash = (UInt64{key.component} << 32 | key.relations) * 0x9E3779B97F4A7C15ull;
            for (const UInt64 part :
                 {UInt64{key.predicates} << 32 | UInt64{key.guards} << 16 | key.pending,
                  static_cast<UInt64>(key.available),
                  static_cast<UInt64>(key.residual),
                  std::bit_cast<UInt64>(key.component_rows),
                  std::bit_cast<UInt64>(key.partner_rows),
                  std::bit_cast<UInt64>(key.pending_factor)})
            {
                hash = (hash ^ part) * 0xC2B2AE3D27D4EB4Full;
            }
            return hash;
        }
    };

    /// The slack keeps plans that cost exactly the limit.
    static double remaining(double limit, double spent) { return limit - spent + 1e-12 * limit; }

    /// The cost is exact if it is at most the budget; else the lower bound exceeds the budget.
    template <bool complements, typename Streams>
    Bounded innerCost(
        PredicateSet predicates,
        RelationSet both,
        Residual residual,
        const Streams & streams,
        Assignment assignment,
        PredicateSet outstanding,
        double budget)
    {
        const auto left = static_cast<PredicateSet>(predicates & outstanding);
        double best = infinity;
        double bound = infinity;
        bool pruned = false;
        for (int predicate : members(left))
        {
            const Residual on_true = expression.assign(residual, predicate, true);
            const Residual on_false = expression.assign(residual, predicate, false);
            const PredicateSet true_outstanding = expression.outstanding(on_true);
            const PredicateSet false_outstanding = expression.outstanding(on_false);
            const MapSet maps = streams.getAvailable() | query.predicates[predicate].maps;
            const bool join = streams.connectsComponents(query, predicate);
            const Carried true_values = join ? carried(on_true, true_outstanding, streams, maps) : Carried{};
            const double evaluation = streams.evaluationCost(query, costs, predicate, true_values);
            double complement = infinity;
            if constexpr (complements)
            {
                if (join)
                {
                    double lower = 0.0;
                    if constexpr (std::is_same_v<Costs, CostModel>)
                    {
                        lower = costs.combine * streams.joinPairs(query, predicate);
                    }
                    if (lower > std::min(budget, best))
                    {
                        bound = std::min(bound, lower);
                        pruned = true;
                    }
                    else
                    {
                        complement = streams.complementJoinCost(
                            query, costs, predicate, true_values, carried(on_false, false_outstanding, streams, maps), evaluation);
                    }
                }
            }
            const double cheapest = std::min(evaluation, complement);
            if (cheapest > std::min(budget, best))
            {
                bound = std::min(bound, cheapest);
                pruned = true;
                continue;
            }
            const Bounded shared = childCost<complements>(
                predicates,
                both,
                on_true,
                true_outstanding,
                streams,
                predicate,
                true,
                false,
                assignment.with(predicate, true),
                remaining(std::min(budget, best), cheapest));
            if (!shared.found())
            {
                bound = std::min(bound, cheapest + shared.lower_bound);
                pruned = true;
                continue;
            }
            for (const bool complemented : {false, true})
            {
                if (complemented && std::isinf(complement))
                    break;
                const double limit = std::min(budget, best);
                const double before = (complemented ? complement : evaluation) + shared.cost;
                if (before > limit)
                {
                    bound = std::min(bound, before);
                    pruned = true;
                    continue;
                }
                const Bounded rest = childCost<complements>(
                    predicates,
                    both,
                    on_false,
                    false_outstanding,
                    streams,
                    predicate,
                    false,
                    complemented,
                    assignment.with(predicate, false),
                    remaining(limit, before));
                if (!rest.found())
                {
                    bound = std::min(bound, before + rest.lower_bound);
                    pruned = true;
                    continue;
                }
                best = std::min(best, before + rest.cost);
                bound = std::min(bound, best);
            }
        }
        if (best <= budget || !pruned)
            return {best, best};
        return {infinity, std::max(bound, budget)};
    }

    template <bool complements, typename Streams>
    Bounded childCost(
        PredicateSet predicates,
        RelationSet both,
        Residual residual,
        PredicateSet outstanding,
        const Streams & streams,
        int predicate,
        bool value,
        bool complement,
        Assignment assignment,
        double budget)
    {
        if (residual.isFalse())
            return {0.0, 0.0};
        const auto remaining = static_cast<PredicateSet>(predicates & outstanding);
        if (!remaining && (value || complement) && streams.connectsComponents(query, predicate))
            return {0.0, 0.0};
        const PredicateSet pending = streams.pendingAfter(query, predicate, value, complement);
        const auto key = assignment.key(static_cast<PredicateSet>(pending & predicates));
        if (const JoinCost & entry = inner_costs.findOrInsert(key); entry.known())
        {
            return {entry.cost(), entry.cost()};
        }
        else if (entry.exceeds(budget))
        {
            return {infinity, entry.lowerBound()};
        }
        const Streams next = streams.after(query, predicate, value, complement);
        Bounded result;
        if (!remaining)
        {
            const double cost = next.pairingCost(query, costs, both, carried(residual, outstanding, next, next.getAvailable()));
            result = {cost, cost};
        }
        else if (std::has_single_bit(remaining) && isSubset(both, next.componentOf(lowestMember(both))))
        {
            const double cost = next.evaluationCost(query, costs, lowestMember(remaining), {});
            result = {cost, cost};
        }
        else
        {
            result = innerCost<complements>(predicates, both, residual, next, assignment, outstanding, budget);
        }
        /// The table may have grown during the recursion.
        JoinCost & entry = inner_costs.findOrInsert(key);
        if (result.found())
            entry.record(result.cost);
        else
            entry.recordFailure(budget, result.lower_bound);
        return result;
    }

    template <typename Streams>
    Carried carried(Residual residual, PredicateSet outstanding, const Streams & streams, MapSet available) const
    {
        if (residual.isFalse())
            return {};
        return columns.carried(outstanding | streams.getPending(), available);
    }

    /// Open addressing, emptied in constant time by a new stamp.
    class InnerCosts
    {
    public:
        void clear()
        {
            if (++stamp == 0)
            {
                for (Slot & slot : slots)
                    slot.stamp = 0;
                stamp = 1;
            }
            size = 0;
        }

        JoinCost & findOrInsert(AssignmentKey key)
        {
            if ((size + 1) * 2 > slots.size())
                grow();
            const size_t mask = slots.size() - 1;
            for (size_t at = memoHash(key) >> shift;; at = (at + 1) & mask)
            {
                Slot & slot = slots[at];
                if (slot.stamp != stamp)
                {
                    slot = {key, stamp, JoinCost{}};
                    ++size;
                    return slot.cost;
                }
                if (slot.key == key)
                    return slot.cost;
            }
        }

    private:
        struct Slot
        {
            AssignmentKey key = 0;
            UInt32 stamp = 0;
            JoinCost cost;
        };

        void grow()
        {
            std::vector<Slot> previous(slots.empty() ? 64 : slots.size() * 2);
            previous.swap(slots);
            shift = 64 - std::countr_zero(slots.size());
            const UInt32 old_stamp = stamp;
            stamp = 1;
            size = 0;
            for (const Slot & slot : previous)
            {
                if (slot.stamp == old_stamp)
                    findOrInsert(slot.key) = slot.cost;
            }
        }

        std::vector<Slot> slots;
        UInt32 stamp = 1;
        int shift = 64;
        size_t size = 0;
    };

    /// Skips a node with a single live operand, whose own node yields the same unit.
    template <typename Streams, typename Add>
    void collectGroups(Residual residual, const Streams & streams, PredicateSet eligible, const Add & add) const
    {
        const auto & operators = expression.getOperators();
        for (size_t node = 0; node < operators.size(); ++node)
        {
            if (std::popcount(leaves[node] & eligible) < 2)
                continue;
            const std::vector<BooleanExpression::Operand> & operands = operators[node].operands;
            int live_operands = 0;
            for (const BooleanExpression::Operand & operand : operands)
                live_operands += (operand.leaves & residual.leaves) != 0;
            if (live_operands < 2)
                continue;
            size_t groups = 0;
            for (size_t i = 0; i < operands.size(); ++i)
            {
                const LeafSet live = operands[i].leaves & residual.leaves;
                if (live == 0 || (live & ~LeafSet{eligible}) != 0)
                    continue;
                const auto predicates = static_cast<PredicateSet>(live);
                const RelationSet relations = live == operands[i].leaves ? operand_relations[node][i] : relationsOf(predicates);
                RelationSet component = streams.componentOf(lowestMember(relations));
                const auto rest = static_cast<RelationSet>(relations & ~component);
                RelationSet partner = rest == 0 ? 0 : streams.componentOf(lowestMember(rest));
                if (!isSubset(rest, partner) || (!extensions.join_units && partner != 0))
                    continue;
                if (partner != 0 && lowestMember(partner) < lowestMember(component))
                    std::swap(component, partner);
                size_t group = 0;
                while (group < groups && (group_buffer[group].component != component || group_buffer[group].partner != partner))
                {
                    ++group;
                }
                if (group == groups)
                    group_buffer[groups++] = {0, component, static_cast<int>(node), partner};
                group_buffer[group].predicates |= predicates;
            }
            for (size_t group = 0; group < groups; ++group)
            {
                const Unit & unit = group_buffer[group];
                if (unit.partner == 0)
                {
                    if constexpr (extensions.local_units)
                        add(unit);
                    continue;
                }
                add(unit);
                Unit extended = unit;
                for (size_t local = 0; local < groups; ++local)
                {
                    const Unit & other = group_buffer[local];
                    if (other.partner == 0 && (other.component == unit.component || other.component == unit.partner))
                    {
                        extended.predicates |= other.predicates;
                    }
                }
                if (extended.predicates != unit.predicates)
                    add(extended);
            }
        }
    }

    /// Takes the keys of an AND, or a key under an OR, and those of every AND around it between the same two components.
    template <typename Streams, typename Add>
    void collectComposites(const Streams & streams, PredicateSet eligible, const Add & add) const
    {
        const auto & operators = expression.getOperators();
        for (size_t node = 0; node < operators.size(); ++node)
        {
            for (int predicate : members(join_leaves[node] & eligible))
            {
                const auto [component, partner] = keyPair(predicate, streams);
                if (partner == 0)
                    continue;
                Unit unit{predicateBit(predicate), component, static_cast<int>(node), partner, true, 0};
                if (operators[node].is_conjunction)
                {
                    unit.predicates = keysOn(static_cast<int>(node), component, partner, streams, eligible);
                    if (lowestMember(unit.predicates) != predicate)
                        continue;
                    unit.inner = unit.predicates;
                    add(unit);
                }
                unit.inner = unit.predicates;
                for (int ancestor = parents[node]; ancestor >= 0; ancestor = parents[ancestor])
                {
                    if (!operators[ancestor].is_conjunction)
                        continue;
                    const PredicateSet outer = keysOn(ancestor, component, partner, streams, eligible);
                    if (outer == 0)
                        continue;
                    unit.predicates |= outer;
                    unit.node = ancestor;
                    add(unit);
                }
            }
        }
    }

    template <typename Streams>
    std::pair<RelationSet, RelationSet> keyPair(int predicate, const Streams & streams) const
    {
        const RelationSet relations = query.predicates[predicate].relations;
        RelationSet first = streams.componentOf(lowestMember(relations));
        if (isSubset(relations, first))
            return {0, 0};
        RelationSet second = streams.componentOf(lowestMember(static_cast<RelationSet>(relations & ~first)));
        if (lowestMember(second) < lowestMember(first))
            std::swap(first, second);
        return {first, second};
    }

    template <typename Streams>
    PredicateSet keysOn(int node, RelationSet component, RelationSet partner, const Streams & streams, PredicateSet eligible) const
    {
        PredicateSet keys = 0;
        for (int predicate : members(join_leaves[node] & eligible))
        {
            const auto pair = keyPair(predicate, streams);
            if (pair.first == component && pair.second == partner)
                keys |= predicateBit(predicate);
        }
        return keys;
    }

    MapSet mapsOf(int predicate) const { return query.predicates[predicate].maps; }

    RelationSet relationsOf(PredicateSet predicates) const
    {
        RelationSet relations = 0;
        for (int predicate : members(predicates))
            relations |= query.predicates[predicate].relations;
        return relations;
    }

    double costPerTuple(PredicateSet predicates, Residual residual, MapSet available, double column)
    {
        if (predicates == 0)
            return 0.0;
        MapSet needed = 0;
        for (int predicate : members(predicates))
            needed |= mapsOf(predicate);
        const TupleKey key{predicates, static_cast<MapSet>(needed & available), column};
        if (const auto known = costs_per_tuple.find(key); known != costs_per_tuple.end())
            return known->second;
        double best = std::numeric_limits<double>::infinity();
        for (int predicate : members(predicates))
        {
            const Predicate & evaluated = query.predicates[predicate];
            double total = costs.selection(1.0, evaluated);
            for (int added : members(static_cast<MapSet>(mapsOf(predicate) & ~available)))
            {
                total += query.maps[added].column ? column : costs.map(1.0, query.maps[added]);
            }
            for (const bool value : {true, false})
            {
                const Residual next = expression.assign(residual, predicate, value);
                const auto left = static_cast<PredicateSet>(predicates & expression.outstanding(next));
                total += (value ? evaluated.selectivity : 1.0 - evaluated.selectivity)
                    * costPerTuple(left, next, available | mapsOf(predicate), column);
            }
            best = std::min(best, total);
        }
        costs_per_tuple.emplace(key, best);
        return best;
    }

    struct TupleKey
    {
        PredicateSet predicates;
        MapSet available;
        double column;

        bool operator==(const TupleKey &) const = default;
    };

    struct TupleHash
    {
        size_t operator()(const TupleKey & key) const
        {
            const UInt64 hash = (static_cast<UInt64>(key.predicates) * 0x9E3779B97F4A7C15ull)
                ^ (static_cast<UInt64>(key.available) * 0xC2B2AE3D27D4EB4Full);
            return (hash ^ std::bit_cast<UInt64>(key.column)) * 0x165667B19E3779F9ull;
        }
    };

    double probability(int node, UInt64 live) const
    {
        const BooleanExpression::Operator & evaluated = expression.getOperators()[node];
        double result = evaluated.is_conjunction ? 1.0 : 0.0;
        for (const BooleanExpression::Operand & operand : evaluated.operands)
        {
            if ((operand.leaves & live) == 0)
                continue;
            const double operand_probability
                = operand.node < 0 ? query.predicates[operand.predicate].selectivity : probability(operand.node, live);
            result = evaluated.is_conjunction ? result * operand_probability : result + operand_probability - result * operand_probability;
        }
        return result;
    }

    Residual force(int node, UInt64 scope, bool value, Residual residual) const
    {
        const BooleanExpression::Operator & forced = expression.getOperators()[node];
        const bool every_operand = forced.is_conjunction == value;
        for (const BooleanExpression::Operand & operand : forced.operands)
        {
            if ((operand.leaves & scope & residual.leaves) == 0)
                continue;
            residual
                = operand.node < 0 ? expression.assign(residual, operand.predicate, value) : force(operand.node, scope, value, residual);
            if (!every_operand)
                break;
        }
        return residual;
    }

    const Query & query;
    const BooleanExpression & expression;
    const Costs & costs;
    ColumnUse columns;
    std::vector<RelationSets> operand_relations;
    std::vector<int> parents;
    std::vector<LeafSet> leaves;
    PredicateSets join_leaves;
    PredicateSet joins = 0;
    PredicateSet conjuncts = 0;
    mutable std::array<Unit, MAX_RELATIONS> group_buffer{};
    std::unordered_map<TupleKey, double, TupleHash> costs_per_tuple;
    std::unordered_map<PredicateSet, double> probabilities;
    JoinCostCache<JoinUnitKey> join_costs;
    InnerCosts inner_costs;
};

}
