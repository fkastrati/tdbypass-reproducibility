#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <tdbypass/Bits.h>
#include <tdbypass/Cardinalities.h>
#include <tdbypass/ColumnUse.h>
#include <tdbypass/Completion.h>
#include <tdbypass/CostModel.h>
#include <tdbypass/DerivedFilters.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

/// A false join becomes a pending literal or forms the complement.
enum class FalseJoin
{
    Pending,
    Complement
};

/// The component key uses four bits per relation.
inline constexpr int MAX_CROSS_PRODUCT_RELATIONS = 16;

template <
    FalseJoin false_join,
    bool with_units = false,
    bool with_filters = false,
    bool with_cross_products = false,
    bool with_counts = false>
class BasicBundle
{
public:
    /// `cardinalities` must outlive all bundles.
    explicit BasicBundle(const Query & query, const Cardinalities * cardinalities_ = nullptr)
        : component_count(query.relationCount())
        , cardinalities(cardinalities_)
    {
        if constexpr (with_cross_products)
        {
            if (component_count > MAX_CROSS_PRODUCT_RELATIONS)
                throw std::length_error("Cross products support at most 16 relations");
            for (int relation = 0; relation < component_count; ++relation)
                partition |= static_cast<UInt64>(relation) << (4 * relation);
        }
        for (int relation = 0; relation < MAX_RELATIONS; ++relation)
            slot_of[relation] = static_cast<UInt8>(relation);
        for (int relation = 0; relation < component_count; ++relation)
        {
            components[relation] = {query.relations[relation].cardinality, 0, relationBit(relation), 0, 0};
            present_relations |= relationBit(relation);
        }
        for (int map = 0; map < query.mapCount(); ++map)
            components[query.maps[map].relation].maps |= mapBit(map);
        for (int predicate = 0; predicate < query.predicateCount(); ++predicate)
        {
            if (!query.predicates[predicate].isJoin())
                continue;
            for (int relation : members(query.predicates[predicate].relations))
                components[relation].joins |= predicateBit(predicate);
        }
    }

    BasicBundle(const BasicBundle & other)
        : slot_of(other.slot_of)
        , component_count(other.component_count)
        , cardinalities(other.cardinalities)
        , pending_predicates(other.pending_predicates)
        , satisfied(other.satisfied)
        , available_maps(other.available_maps)
        , present_relations(other.present_relations)
        , unit_factors(other.unit_factors)
        , filter_state(other.filter_state)
        , is_crossed(other.is_crossed)
        , partition(other.partition)
        , count_state(other.count_state)
    {
        for (int slot = 0; slot < component_count; slot += copied_components)
        {
            memcpy(&components[slot], &other.components[slot], copied_components * sizeof(Component));
        }
    }

    BasicBundle & operator=(const BasicBundle & other)
    {
        if (this != &other)
            std::construct_at(this, other);
        return *this;
    }

    bool connectsComponents(const Query & query, int predicate) const
    {
        const auto [left, right] = slotsOf(query.predicates[predicate]);
        return left != right;
    }

    /// The outstanding maps come first (Sec. 4.1).
    template <typename Costs, typename CarriedOf>
    [[gnu::always_inline]] double
    evaluationCost(const Query & query, const Costs & costs, const MapPrices & prices, int predicate, const CarriedOf & carried_of) const
    {
        const double maps = mapCost(prices, query.predicates[predicate].maps);
        return evaluationCost(query, costs, maps, predicate, carried_of);
    }

    template <typename Costs>
    double evaluationCost(const Query & query, const Costs & costs, int predicate, const Carried & carried) const
    {
        const double maps = mapCost(query, costs, query.predicates[predicate].maps);
        return evaluationCost(query, costs, maps, predicate, [&carried](MapSet) { return carried; });
    }

    /// The cheaper of a hash join on all keys and a nested loop that tests them in ascending order of cost / (1 - selectivity).
    template <typename Costs>
    double compositeJoinCost(const Query & query, const Costs & costs, PredicateSet keys, const Carried & carried) const
    {
        std::array<int, MAX_PREDICATES> order;
        int count = 0;
        RelationSet relations = 0;
        MapSet maps = 0;
        double selectivity = 1.0;
        double keyed = 0.0;
        PredicateSet held = satisfied;
        for (int key : members(keys))
        {
            const Predicate & evaluated = query.predicates[key];
            order[count++] = key;
            relations |= evaluated.relations;
            maps |= evaluated.maps;
            selectivity *= selectivityGiven(query, key, held);
            held |= predicateBit(key);
            keyed += evaluated.evaluation_cost;
        }
        const auto rank = [&](int key)
        {
            const Predicate & evaluated = query.predicates[key];
            return evaluated.evaluation_cost / (1.0 - evaluated.selectivity);
        };
        std::sort(order.begin(), order.begin() + count, [&](int a, int b) { return rank(a) < rank(b); });
        double per_pair = 0.0;
        double reaching = 1.0;
        held = satisfied;
        for (int at = 0; at < count; ++at)
        {
            per_pair += reaching * query.predicates[order[at]].evaluation_cost;
            reaching *= selectivityGiven(query, order[at], held);
            held |= predicateBit(order[at]);
        }
        const auto [left, right] = pairOf(relations);
        const double matches = left.rows * right.rows * selectivity;
        const Pending pending = pendingBetween(query, left, right);
        const int left_width = width(carried, left);
        const int right_width = width(carried, right);
        return mapCost(query, costs, maps)
            + std::min(
                   costs.hashJoin(left.rows, right.rows, matches, keyed, count)
                       + costs.hashPayload(left.rows, right.rows, matches, left_width, right_width),
                   costs.nestedLoop(left.rows, right.rows, per_pair)
                       + costs.loopPayload(left.rows, right.rows, matches, left_width, right_width))
            + costs.guards(left.rows, right.rows, matches, pending.literals, pending.count) + matches * costs.guard * pending.units;
    }

    template <typename Costs>
    double mapCost(const Query & query, const Costs & costs, MapSet maps) const
    {
        double cost = 0.0;
        for (int added : members(outstandingMaps(maps)))
        {
            const MapOperator & map = query.maps[added];
            cost += costs.mapOrColumn(components[slot_of[map.relation]].rows, map);
        }
        return cost;
    }

    /// The number of outstanding maps is hard to predict, so the first two are added without a branch.
    [[gnu::always_inline]] double mapCost(const MapPrices & prices, MapSet maps) const
    {
        MapSet outstanding = outstandingMaps(maps);
        double cost = 0.0;
        const auto add_next = [&]
        {
            const MapPrices::Price & price = prices[lowestMember(outstanding)];
            cost += components[slot_of[price.relation]].rows * price.per_tuple;
            outstanding &= outstanding - 1;
        };
        add_next();
        add_next();
        while (outstanding != 0)
            add_next();
        return cost;
    }

    MapSet getAvailable() const { return available_maps; }

    /// Buffers the smaller component and tests the predicate and the pending literals on every pair.
    template <typename Costs>
    double complementCost(const Query & query, const Costs & costs, int predicate, const Carried & carried) const
    {
        const Predicate & evaluated = query.predicates[predicate];
        const auto [left, right] = pairOf(evaluated.relations);
        const double pairs = left.rows * right.rows;
        return costs.completion(
                   pairs, pairs * (evaluated.evaluation_cost + pendingCost(query, left, right)), 0.0, std::min(left.rows, right.rows))
            + costs.loopPayload(
                left.rows,
                right.rows,
                pairs * (1.0 - selectivityGiven(query, predicate, satisfied)),
                width(carried, left),
                width(carried, right));
    }

    /// The cheaper of a join followed by the complement and a nested loop that routes every pair to one of the two outputs.
    template <typename Costs>
    double
    complementJoinCost(const Query & query, const Costs & costs, int predicate, const Carried & on_true, const Carried & on_false) const
    {
        return complementJoinCost(query, costs, predicate, on_true, on_false, evaluationCost(query, costs, predicate, on_true));
    }

    template <typename Costs>
    double complementJoinCost(
        const Query & query, const Costs & costs, int predicate, const Carried & on_true, const Carried & on_false, double joined) const
    {
        const Predicate & evaluated = query.predicates[predicate];
        const auto [left, right] = pairOf(evaluated.relations);
        const double pairs = left.rows * right.rows;
        double loop
            = costs.nestedLoop(left.rows, right.rows, evaluated.evaluation_cost) + costs.guard * pairs * pendingCost(query, left, right);
        for (int added : members(outstandingMaps(evaluated.maps)))
        {
            const MapOperator & map = query.maps[added];
            const double rows = components[slot_of[map.relation]].rows;
            loop += map.column ? costs.column(std::min(rows, pairs)) : costs.map(std::min(rows, pairs), map);
        }
        const Carried both{on_true.values | on_false.values, static_cast<RelationSet>(on_true.rids | on_false.rids)};
        const double matches = pairs * selectivityGiven(query, predicate, satisfied);
        const double failing = pairs - matches;
        const auto routed = [&](const Component & buffered, const Component & streamed)
        {
            return costs.materialize_value * buffered.rows * width(both, buffered)
                + matches * (costs.gather * width(on_true, buffered) + costs.probe_value * width(on_true, streamed))
                + failing * (costs.gather * width(on_false, buffered) + costs.probe_value * width(on_false, streamed));
        };
        loop += !costs.tied(left.rows, right.rows) ? (left.rows < right.rows ? routed(left, right) : routed(right, left))
                                                   : std::min(routed(left, right), routed(right, left));
        return std::min(joined + complementCost(query, costs, predicate, on_false), loop);
    }

    template <typename Costs>
    double falseOutputCost(const Query & query, const Costs & costs, int predicate, const Carried & on_true, const Carried & on_false) const
    {
        if (false_join == FalseJoin::Pending || !connectsComponents(query, predicate))
            return 0.0;
        return complementJoinCost(query, costs, predicate, on_true, on_false) - evaluationCost(query, costs, predicate, on_true);
    }

    double joinPairs(const Query & query, int predicate) const
    {
        const auto [left, right] = pairOf(query.predicates[predicate].relations);
        return left.rows * right.rows;
    }

    PredicateSet getPending() const { return pending_predicates; }

    PredicateSet pendingOutside(const Query & query, RelationSet component) const
    {
        return pending_predicates & ~pendingWithin(query, component);
    }

    PredicateSet pendingAfter(const Query & query, int predicate, bool value, bool complement) const
    {
        const auto [left, right] = slotsOf(query.predicates[predicate]);
        if (left == right)
            return pending_predicates;
        if (!value && !complement)
            return pending_predicates | predicateBit(predicate);
        return pending_predicates & ~literalsBetween(components[left], components[right]);
    }

    BasicBundle after(const Query & query, int predicate, bool value, bool complement = false_join == FalseJoin::Complement) const
    {
        BasicBundle next = *this;
        const PredicateSet bit = predicateBit(predicate);
        if (value)
            next.satisfied |= bit;
        const Predicate & evaluated = query.predicates[predicate];
        next.available_maps |= evaluated.maps;
        const auto [left, right] = slotsOf(evaluated);
        if (left == right)
        {
            Component & component = next.components[left];
            component.inside |= bit;
            component.rows = next.derivedRows(query, component);
            return next;
        }
        if (!value && !complement)
        {
            next.pending_predicates |= bit;
            return next;
        }
        next.merge(query, left, right, bit);
        return next;
    }

    BasicBundle afterUnit(const Query & query, RelationSet component, int leader, double factor) const
    requires with_units
    {
        BasicBundle next = *this;
        const int slot = lowestMember(component);
        next.unit_factors.leaders |= predicateBit(leader);
        next.unit_factors.relation[leader] = static_cast<Int8>(slot);
        next.unit_factors.factor[leader] = factor;
        next.components[slot].rows = next.derivedRows(query, next.components[slot]);
        return next;
    }

    BasicBundle afterJoinUnit(const Query & query, RelationSet left, RelationSet right, int leader, double factor) const
    requires with_units
    {
        BasicBundle next = *this;
        next.unit_factors.leaders |= predicateBit(leader);
        next.unit_factors.relation[leader] = static_cast<Int8>(lowestMember(static_cast<RelationSet>(left | right)));
        next.unit_factors.factor[leader] = factor;
        next.merge(query, lowestMember(left), lowestMember(right), 0);
        return next;
    }

    /// A false composite join stays pending between its two components.
    BasicBundle afterPendingUnit(const Query & query, PredicateSet keys, int leader, double factor) const
    requires with_units
    {
        BasicBundle next = *this;
        RelationSet relations = 0;
        for (int key : members(keys))
            relations |= query.predicates[key].relations;
        const RelationSet first = componentOf(lowestMember(relations));
        next.unit_factors.leaders |= predicateBit(leader);
        next.unit_factors.pending |= predicateBit(leader);
        next.unit_factors.relation[leader] = static_cast<Int8>(lowestMember(relations));
        next.unit_factors.partner[leader] = static_cast<Int8>(lowestMember(static_cast<RelationSet>(relations & ~first)));
        next.unit_factors.factor[leader] = factor;
        next.unit_factors.test[leader] = conjunctionTestCost(query, keys);
        return next;
    }

    static double conjunctionTestCost(const Query & query, PredicateSet keys)
    {
        std::array<int, MAX_PREDICATES> order;
        int count = 0;
        for (int key : members(keys))
            order[count++] = key;
        const auto rank = [&](int key) { return query.predicates[key].evaluation_cost / (1.0 - query.predicates[key].selectivity); };
        std::sort(order.begin(), order.begin() + count, [&](int a, int b) { return rank(a) < rank(b); });
        double cost = 0.0;
        double reaching = 1.0;
        for (int at = 0; at < count; ++at)
        {
            cost += reaching * query.predicates[order[at]].evaluation_cost;
            reaching *= query.predicates[order[at]].selectivity;
        }
        return cost;
    }

    BasicBundle afterFilter(const Query & query, const DerivedFilters & filters, int index) const
    requires with_filters
    {
        BasicBundle next = *this;
        next.filter_state.applied |= UInt32{1} << index;
        next.filter_state.source = &filters;
        Component & component = next.components[slot_of[filters[index].relation]];
        component.rows = next.derivedRows(query, component);
        return next;
    }

    UInt32 appliedFilters() const
    {
        if constexpr (with_filters)
            return filter_state.applied;
        return 0;
    }

    BasicBundle afterCrossProduct(const Query & query, RelationSet left, RelationSet right) const
    requires with_cross_products
    {
        BasicBundle next = *this;
        next.merge(query, lowestMember(left), lowestMember(right), 0);
        next.is_crossed = true;
        return next;
    }

    bool hasCrossProduct() const
    {
        if constexpr (with_cross_products)
            return is_crossed;
        return false;
    }

    /// The key after the components in `merged` are merged.
    UInt64 componentKey(RelationSet merged = 0) const
    {
        if constexpr (with_cross_products)
        {
            if (merged == 0)
                return partition;
            const UInt64 leader = lowestMember(merged);
            UInt64 updated = partition;
            for (int r : members(merged))
            {
                updated = (updated & ~(UInt64{15} << (4 * r))) | (leader << (4 * r));
            }
            return updated;
        }
        UInt64 key = 0;
        for (int relation : members(present_relations))
        {
            const int slot = (merged & relationBit(relation)) != 0 ? lowestMember(merged) : slot_of[relation];
            key |= static_cast<UInt64>(slot) << (4 * relation);
        }
        return key;
    }

    int pendingUnitCount() const
    {
        if constexpr (with_units)
            return std::popcount(unit_factors.pending);
        return 0;
    }

    std::pair<PredicateSet, double> pendingUnits(RelationSet left, RelationSet right) const
    {
        PredicateSet leaders = 0;
        double product = 1.0;
        if constexpr (with_units)
        {
            for (int leader : members(unit_factors.pending))
            {
                if (!separates(leader, left, right))
                    continue;
                leaders |= predicateBit(leader);
                product *= unit_factors.factor[leader];
            }
        }
        return {leaders, product};
    }

    template <typename Costs>
    double pairingCost(const Query & query, const Costs & costs, RelationSet relations, const Carried & carried) const
    {
        if (isSubset(relations, componentOf(lowestMember(relations))))
            return 0.0;
        const auto [left, right] = pairOf(relations);
        const double pairs = left.rows * right.rows;
        return costs.completion(pairs, pairs * pendingCost(query, left, right), 0.0, std::min(left.rows, right.rows))
            + costs.loopPayload(left.rows, right.rows, pairs, width(carried, left), width(carried, right));
    }

    /// The projected columns are fetched before the completion or for the result rows, whichever reads fewer.
    template <typename Costs>
    double completionCost(const Query & query, const Costs & costs) const
    {
        if constexpr (with_cross_products && !with_counts)
        {
            if (present_relations != 0 && components[0].relations == present_relations)
            {
                const double rows = components[0].rows;
                const int projected = query.projectedCount();
                return costs.completion(0.0, 0.0, rows, 0.0) + projected * costs.column(rows) + costs.values(rows, projected, 0.0);
            }
        }
        const CompletionWork work = completionWork(query);
        double emitted = work.emitted;
        double hashed = 0.0;
        if constexpr (with_counts)
        {
            if (query.distinct)
                hashed = costs.distinct * work.emitted;
            else
                emitted *= multiplicityOf(present_relations);
        }
        const Carried carried = terminalCarried(query);
        double buffered = 0.0;
        double fetched = 0.0;
        double unbuffered = 0.0;
        double smallest = 0.0;
        bool first = true;
        for (RelationSet rest = present_relations; rest != 0;)
        {
            const Component & component = components[lowestMember(rest)];
            rest &= ~component.relations;
            const double values = component.rows * width(carried, component);
            buffered += values;
            /// The smallest component is not buffered; among equal sizes, the widest.
            const bool tie = !first && costs.tied(component.rows, smallest);
            if (first || (tie ? values > unbuffered : component.rows < smallest))
            {
                smallest = component.rows;
                unbuffered = values;
                first = false;
            }
            fetched += std::popcount(static_cast<RelationSet>(component.relations & query.projection()))
                * costs.column(std::min(component.rows, work.emitted));
        }
        return costs.completion(work.candidates, work.tests, emitted, work.buffered) + hashed + fetched
            + costs.values(emitted, query.projectedCount(), buffered - unbuffered);
    }

    CompletionWork completionWork(const Query & query) const
    {
        Completion completion;
        std::array<int, MAX_RELATIONS> index;
        for (RelationSet rest = present_relations; rest != 0;)
        {
            const int slot = lowestMember(rest);
            index[slot] = completion.addComponent(components[slot].rows);
            rest &= ~components[slot].relations;
        }
        for (int literal : members(pending_predicates))
        {
            const Predicate & pending = query.predicates[literal];
            const auto [first, second] = slotsOf(pending);
            completion.addLiteral(index[first], index[second], pending.selectivity, pending.evaluation_cost);
        }
        if constexpr (with_units)
        {
            for (int leader : members(unit_factors.pending))
            {
                const int first = slot_of[unit_factors.relation[leader]];
                const int second = slot_of[unit_factors.partner[leader]];
                if (first != second)
                {
                    completion.addLiteral(index[first], index[second], 1.0 - unit_factors.factor[leader], unit_factors.test[leader]);
                }
            }
        }
        return completion.work();
    }

    RelationSet getRelations() const { return present_relations; }

    RelationSet componentOf(int relation) const { return components[slot_of[relation]].relations; }

    double rowsOf(RelationSet component) const
    {
        assert(component != 0);
        return components[lowestMember(component)].rows;
    }

    double bagOf(RelationSet component) const { return rowsOf(component) * multiplicityOf(component); }

    /// The component that a counting semijoin on the predicate can drop, or zero (Sec. 5.3).
    RelationSet droppable(const Query & query, int predicate) const
    {
        const auto [first, second] = slotsOf(query.predicates[predicate]);
        if (first == second)
            return 0;
        const RelationSet left = components[first].relations;
        const RelationSet right = components[second].relations;
        const bool left_projected = (left & query.projected) != 0;
        if (left_projected == ((right & query.projected) != 0))
            return 0;
        const RelationSet dropped = left_projected ? right : left;
        for (int literal : members(pending_predicates))
        {
            if ((query.predicates[literal].relations & dropped) != 0)
                return 0;
        }
        return dropped;
    }

    /// Relative to the input: the fraction of the stored tuples kept and the factor of their mean multiplicity.
    struct CountOutput
    {
        double kept = 0.0;
        double multiplicity = 1.0;
    };

    CountOutput countOutput(const Query & query, int predicate, bool value, RelationSet dropped) const
    {
        const double selectivity = query.predicates[predicate].selectivity;
        const double stored = rowsOf(dropped);
        const auto none_of = [stored](double probability) { return stored > 0.0 ? std::exp(stored * std::log(probability)) : 1.0; };
        const double without_partner = none_of(1.0 - selectivity);
        CountOutput output;
        if (query.distinct)
        {
            output.kept = value ? 1.0 - without_partner : without_partner;
            return output;
        }
        output.kept = value ? 1.0 - without_partner : 1.0 - none_of(selectivity);
        const double copies = (value ? selectivity : 1.0 - selectivity) * bagOf(dropped);
        output.multiplicity = output.kept > 0.0 ? copies / output.kept : 0.0;
        return output;
    }

    template <typename Costs>
    double countingCost(
        const Query & query,
        const Costs & costs,
        int predicate,
        RelationSet dropped,
        bool on_true,
        bool on_false,
        const Carried & true_values,
        const Carried & false_values) const
    {
        const Predicate & evaluated = query.predicates[predicate];
        const Component & kept = components[slot_of[lowestMember(static_cast<RelationSet>(evaluated.relations & ~dropped))]];
        double cost = evaluationCost(query, costs, predicate, on_true ? Carried{} : true_values);
        Carried stored;
        double copied = 0.0;
        for (const bool value : {true, false})
        {
            if (!(value ? on_true : on_false))
                continue;
            const Carried & carried = value ? true_values : false_values;
            const double outputs = kept.rows * countOutput(query, predicate, value, dropped).kept;
            cost += costs.output * outputs;
            copied += outputs * width(carried, kept);
            stored = {stored.values | carried.values, static_cast<RelationSet>(stored.rids | carried.rids)};
        }
        if (on_false && query.distinct)
            cost += costs.combine;
        return cost + costs.semijoinPayload(kept.rows, rowsOf(dropped), width(stored, kept), copied);
    }

    BasicBundle afterCount(const Query & query, int predicate, bool value, RelationSet dropped) const
    requires with_counts
    {
        BasicBundle next = *this;
        const PredicateSet bit = predicateBit(predicate);
        if (value)
            next.satisfied |= bit;
        const Predicate & evaluated = query.predicates[predicate];
        const int anchor = lowestMember(static_cast<RelationSet>(evaluated.relations & ~dropped));
        Component & kept = next.components[slot_of[anchor]];
        const CountOutput output = countOutput(query, predicate, value, dropped);
        next.count_state.counted |= bit;
        next.count_state.dropped |= dropped;
        next.count_state.anchor[predicate] = static_cast<Int8>(anchor);
        next.count_state.kept[predicate] = output.kept;
        next.count_state.multiplicity[predicate] = output.multiplicity;
        next.present_relations &= ~dropped;
        next.components[lowestMember(dropped)].relations = 0;
        next.available_maps |= evaluated.maps;
        next.available_maps &= ~query.mapsOn(next.available_maps, dropped);
        kept.rows = next.derivedRows(query, kept);
        return next;
    }

    UInt64 countKey() const
    {
        if constexpr (with_counts)
            return UInt64{count_state.counted} | UInt64{count_state.dropped} << 32;
        return 0;
    }

private:
    static constexpr int copied_components = 4;

    /// A component is stored in the slot of its lowest relation.
    struct Component
    {
        double rows;
        MapSet maps;
        RelationSet relations;
        /// The evaluated predicates inside the component.
        PredicateSet inside;
        PredicateSet joins;
    };

    std::pair<int, int> slotsOf(const Predicate & predicate) const
    {
        return {slot_of[lowestMember(predicate.relations)], slot_of[std::bit_width(predicate.relations) - 1]};
    }

    template <typename Costs, typename CarriedOf>
    [[gnu::always_inline]] double
    evaluationCost(const Query & query, const Costs & costs, double maps, int predicate, const CarriedOf & carried_of) const
    {
        const Predicate & evaluated = query.predicates[predicate];
        const auto [first, second] = slotsOf(evaluated);
        const Component & left = components[first];
        if (first == second)
            return maps + costs.selection(left.rows, evaluated);
        const Component & right = components[second];
        const double matches = left.rows * right.rows * selectivityGiven(query, predicate, satisfied);
        const Pending pending = pendingBetween(query, left, right);
        const Carried carried = carried_of(static_cast<MapSet>(left.maps | right.maps));
        const double joined = costs.join(
            left.rows, right.rows, matches, pending.literals, pending.count, evaluated, width(carried, left), width(carried, right));
        return with_units ? maps + joined + matches * costs.guard * pending.units : maps + joined;
    }

    std::pair<const Component &, const Component &> pairOf(RelationSet relations) const
    {
        const Component & left = components[slot_of[lowestMember(relations)]];
        return {left, components[slot_of[lowestMember(static_cast<RelationSet>(relations & ~left.relations))]]};
    }

    static int width(const Carried & carried, const Component & component)
    {
        return std::popcount(static_cast<RelationSet>(carried.rids & component.relations))
            + popcount(static_cast<MapSet>(carried.values & component.maps));
    }

    static int popcount(MapSet set) { return std::popcount(set); }

    PredicateSet literalsBetween(const Component & left, const Component & right) const
    {
        return pending_predicates & left.joins & right.joins;
    }

    void merge(const Query & query, int left, int right, PredicateSet bit)
    {
        const int slot = std::min(left, right);
        const int other = std::max(left, right);
        Component & merged = components[slot];
        const Component & absorbed = components[other];
        const PredicateSet guards = literalsBetween(merged, absorbed);
        for (UInt8 & at : slot_of)
            at = at == other ? static_cast<UInt8>(slot) : at;
        merged.maps |= absorbed.maps;
        merged.relations |= absorbed.relations;
        if constexpr (with_cross_products)
            partition = componentKey(merged.relations);
        merged.inside |= absorbed.inside | bit | guards;
        merged.joins |= absorbed.joins;
        merged.rows = derivedRows(query, merged);
        pending_predicates &= ~guards;
    }

    double derivedRows(const Query & query, const Component & of) const
    {
        const RelationSet component = of.relations;
        const auto inside = static_cast<PredicateSet>(of.inside & ~query.equalities);
        double rows = cardinalities != nullptr ? cardinalities->rows(query, component, inside, satisfied)
                                               : Cardinalities::rowsWithoutTables(query, component, inside, satisfied);
        if ((of.inside & query.equalities) != 0)
            rows *= equalitiesFactor(query, of.inside, satisfied);
        if constexpr (with_filters)
        {
            for (int index : members(filter_state.applied))
            {
                const DerivedFilter & filter = (*filter_state.source)[index];
                if ((component & relationBit(filter.relation)) == 0)
                    continue;
                rows *= filter.formula.probability(
                    static_cast<PredicateSet>(of.inside & filter.predicates),
                    satisfied,
                    [&](int predicate) { return query.predicates[predicate].selectivity; });
            }
        }
        if constexpr (with_units)
        {
            for (int leader : members(unit_factors.leaders))
            {
                const bool apart
                    = (unit_factors.pending & predicateBit(leader)) != 0 && (component & relationBit(unit_factors.partner[leader])) == 0;
                if ((component & relationBit(unit_factors.relation[leader])) != 0 && !apart)
                    rows *= unit_factors.factor[leader];
            }
        }
        if constexpr (with_counts)
        {
            for (int predicate : members(count_state.counted))
            {
                if ((component & relationBit(count_state.anchor[predicate])) != 0)
                    rows *= count_state.kept[predicate];
            }
        }
        return rows;
    }

    double multiplicityOf([[maybe_unused]] RelationSet component) const
    {
        double multiplicity = 1.0;
        if constexpr (with_counts)
        {
            for (int predicate : members(count_state.counted))
            {
                if ((component & relationBit(count_state.anchor[predicate])) != 0)
                    multiplicity *= count_state.multiplicity[predicate];
            }
        }
        return multiplicity;
    }

    MapSet outstandingMaps(MapSet maps) const { return static_cast<MapSet>(maps & ~available_maps); }

    Carried terminalCarried(const Query & query) const
    {
        Carried carried{0, static_cast<RelationSet>(query.projection() & present_relations)};
        for (int literal : members(pending_predicates))
            carried.values |= query.topMaps(query.predicates[literal].maps);
        carried.values &= available_maps;
        return carried;
    }

    bool separates(int leader, RelationSet left, RelationSet right) const
    {
        if constexpr (with_units)
        {
            const RelationSet first = relationBit(unit_factors.relation[leader]);
            const RelationSet second = relationBit(unit_factors.partner[leader]);
            return ((first & left) != 0 && (second & right) != 0) || ((first & right) != 0 && (second & left) != 0);
        }
        return false;
    }

    struct Pending
    {
        double literals = 0.0;
        int count = 0;
        double units = 0.0;
    };

    Pending pendingBetween(const Query & query, const Component & left, const Component & right) const
    {
        Pending pending;
        for (int literal : members(literalsBetween(left, right)))
        {
            pending.literals += query.predicates[literal].evaluation_cost;
            ++pending.count;
        }
        if constexpr (with_units)
        {
            for (int leader : members(unit_factors.pending))
            {
                if (separates(leader, left.relations, right.relations))
                    pending.units += unit_factors.test[leader];
            }
        }
        return pending;
    }

    double pendingCost(const Query & query, const Component & left, const Component & right) const
    {
        const Pending pending = pendingBetween(query, left, right);
        return pending.literals + pending.units;
    }

    PredicateSet pendingWithin(const Query & query, RelationSet relations) const
    {
        PredicateSet literals = 0;
        for (int literal : members(pending_predicates))
        {
            if (isSubset(query.predicates[literal].relations, relations))
                literals |= predicateBit(literal);
        }
        return literals;
    }

    struct NoUnits
    {
    };

    struct NoFilters
    {
    };

    struct NoCrossProducts
    {
    };

    struct NoPartition
    {
    };

    struct NoCounts
    {
    };

    struct Counts
    {
        PredicateSet counted = 0;
        RelationSet dropped = 0;
        std::array<Int8, MAX_PREDICATES> anchor{};
        std::array<double, MAX_PREDICATES> kept{};
        std::array<double, MAX_PREDICATES> multiplicity{};
    };

    struct AppliedFilters
    {
        UInt32 applied = 0;
        const DerivedFilters * source = nullptr;
    };

    static constexpr int max_unit_leaders = 16;

    struct UnitFactors
    {
        PredicateSet leaders = 0;
        PredicateSet pending = 0;
        std::array<Int8, max_unit_leaders> relation{};
        std::array<Int8, max_unit_leaders> partner{};
        std::array<double, max_unit_leaders> factor{};
        std::array<double, max_unit_leaders> test{};
    };

    std::array<UInt8, MAX_RELATIONS> slot_of;
    int component_count = 0;
    const Cardinalities * cardinalities = nullptr;
    PredicateSet pending_predicates = 0;
    PredicateSet satisfied = 0;
    MapSet available_maps = 0;
    RelationSet present_relations = 0;
    [[no_unique_address]] std::conditional_t<with_units, UnitFactors, NoUnits> unit_factors;
    [[no_unique_address]] std::conditional_t<with_filters, AppliedFilters, NoFilters> filter_state;
    [[no_unique_address]] std::conditional_t<with_cross_products, bool, NoCrossProducts> is_crossed{};
    [[no_unique_address]] std::conditional_t<with_cross_products, UInt64, NoPartition> partition{};
    [[no_unique_address]] std::conditional_t<with_counts, Counts, NoCounts> count_state;
    std::array<Component, MAX_RELATIONS / copied_components * copied_components + copied_components> components;
};

using Bundle = BasicBundle<FalseJoin::Pending>;

}
