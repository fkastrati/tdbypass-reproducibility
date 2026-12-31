#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/Bundle.h>
#include <tdbypass/Cardinalities.h>
#include <tdbypass/ColumnUse.h>
#include <tdbypass/CostModel.h>
#include <tdbypass/Expression.h>
#include <tdbypass/MemoTable.h>
#include <tdbypass/Pruning.h>
#include <tdbypass/Query.h>
#include <tdbypass/SubplanSharing.h>
#include <tdbypass/Symmetry.h>

namespace tdbypass
{

struct SearchStatistics
{
    UInt64 expansions = 0;
    UInt64 memo_entries = 0;
};

inline constexpr double BUDGET_ROUNDING_SLACK = 1.0 + 1e-9;

/// The default is vanilla TDBypass, which instantiates none of the extensions.
template <PruningOptions options, typename Costs = CostModel, Extensions extensions = extensions::VANILLA>
class TDBypass
{
    static_assert(options.isConsistent());
    /// With all extensions, the search also prunes by the pair costs of CostModel.
    static constexpr bool bounded_all = extensions == extensions::ALL
        && std::is_same_v<Costs, CostModel> && (options == pruning::FULL || options == pruning::FULL_RISING_BUDGET);
    /// A candidate's predicate is -1 for a unit, -2 - i for the derived filter i, and -40 for a cross product.
    static constexpr int first_filter = -2;
    static constexpr int cross_product_choice = -40;
    using FirstCosts = std::array<double, MAX_UNIT_PREDICATES>;
    static constexpr bool with_complements = extensions.complements;
    static constexpr bool with_units = extensions.anyUnits();
    static constexpr bool with_composites = extensions.composite_joins;
    static constexpr bool with_filters = extensions.derived_filters;
    static constexpr bool with_cross_products = extensions.cross_products;
    static constexpr bool with_implications = extensions.implications;
    static constexpr bool with_counting = extensions.counting_semijoins;

    struct NoUnits
    {
    };

    struct NoPair
    {
    };

    struct NoDrop
    {
    };

    struct NoImplied
    {
    };

    struct NoDefer
    {
    };

    /// The cost of a join unit is found only when it is tried.
    static constexpr bool defers_units = extensions.join_units && options.cost_bounding;
    using Implied = std::conditional_t<with_implications, PredicateSet, NoImplied>;
    using Streams = BasicBundle<FalseJoin::Pending, with_units, with_filters, with_cross_products, with_counting>;
    using UnitKey = std::conditional_t<
        with_filters || with_cross_products || with_implications,
        ExtendedKey<BasicUnitKey<with_composites>, with_filters, with_cross_products, with_implications>,
        BasicUnitKey<with_composites>>;
    using PlainKey = std::conditional_t<
        with_cross_products || with_implications || with_counting,
        ExtendedKey<AssignmentKey, false, with_cross_products, with_implications, with_counting>,
        AssignmentKey>;
    using Key = std::conditional_t<with_units, UnitKey, PlainKey>;
    /// The key is known before the streams are derived.
    static constexpr bool key_is_assignment = std::is_same_v<Key, AssignmentKey> && !with_complements && !with_filters;
    using Decisions = std::conditional_t<with_units, BasicUnitDecisions<with_composites>, NoUnits>;
    using UnitChoice = std::conditional_t<with_units, Unit, NoUnits>;
    using Units = std::conditional_t<with_units, UnitEvaluator<Costs, extensions>, NoUnits>;
    static_assert(
        !with_counting || !(with_units || with_filters || with_cross_products || with_implications),
        "Counting semijoins combine with map operators and join complements only");

public:
    explicit TDBypass(const Query & query_, Costs costs_ = {})
        : query(withinLimits(query_))
        , costs(costs_)
        , expression(query_.condition, query_.predicateCount())
        , columns(query_)
        , map_prices(query_, costs)
        , cardinalities(query_)
        , symmetry(
              (with_implications && !query_.implications.empty()) || !query_.classes.empty() ? SymmetryClasses{}
                                                                                             : buildSymmetry(query, costs))
        , memo(memoSizingCount())
        , units(makeUnits())
        , derived_filters(makeFilters())
    {
        candidates.reserve(static_cast<size_t>(query_.predicateCount()) * query_.predicateCount());
        if constexpr (with_cross_products && options.symmetry)
        {
            if (!symmetry.getClasses().empty())
                addRelationPreservingClasses();
        }
    }

    double optimize()
    {
        const SearchState state = initialState();
        if (state.residual.isConstant())
            return terminalCost(state);
        double budget = UNLIMITED;
        if constexpr (options.initial_upper_bound)
            budget = greedyCost(state) * BUDGET_ROUNDING_SLACK;
        double cost = expand(state, budget).cost;
        if (cost == NO_PLAN)
            cost = expand(state, UNLIMITED).cost;
        statistics.memo_entries = memo.size();
        return cost;
    }

    const SearchStatistics & getStatistics() const { return statistics; }

private:
    static const Query & withinLimits(const Query & query_)
    {
        if (query_.predicateCount() > MAX_PREDICATES || query_.relationCount() > MAX_RELATIONS)
        {
            throw std::length_error(
                "TDBypass supports at most " + std::to_string(MAX_PREDICATES) + " predicates and " + std::to_string(MAX_RELATIONS)
                + " relations");
        }
        if (with_units && query_.predicateCount() > MAX_UNIT_PREDICATES)
        {
            throw std::length_error("Units support at most " + std::to_string(MAX_UNIT_PREDICATES) + " predicates");
        }
        const auto relations = static_cast<RelationSet>((UInt64{1} << query_.relationCount()) - 1);
        for (const Predicate & predicate : query_.predicates)
        {
            const int arity = std::popcount(predicate.relations);
            if (arity < 1 || arity > 2 || !isSubset(predicate.relations, relations))
            {
                throw std::invalid_argument("Each predicate must reference one or two relations in the query");
            }
        }
        if (with_cross_products && query_.relationCount() > MAX_CROSS_PRODUCT_RELATIONS)
        {
            throw std::length_error("Cross products support at most " + std::to_string(MAX_CROSS_PRODUCT_RELATIONS) + " relations");
        }
        if (!query_.mapsAreValid())
            throw std::invalid_argument("Invalid map operators");
        return query_;
    }

    static SymmetryClasses buildSymmetry(const Query & query_, const Costs & costs_)
    {
        if constexpr (!options.symmetry)
        {
            return {};
        }
        else if constexpr (std::is_same_v<Costs, CostModel>)
        {
            return SymmetryClasses(query_);
        }
        else if constexpr (requires(std::span<const int> predicates, std::span<const int> relations) {
                               { costs_.certifiesSymmetry(query_, predicates, relations) } -> std::same_as<bool>;
                           })
        {
            return SymmetryClasses(
                query_,
                [&](std::span<const int> predicates, std::span<const int> relations)
                { return costs_.certifiesSymmetry(query_, predicates, relations); });
        }
        else
        {
            return {};
        }
    }

    void addRelationPreservingClasses()
    {
        if constexpr (std::is_same_v<Costs, CostModel>)
        {
            symmetry.addRelationPreservingClasses(query, [](std::span<const int>, std::span<const int>) { return true; });
        }
        else if constexpr (requires(std::span<const int> predicates, std::span<const int> relations) {
                               { costs.certifiesSymmetry(query, predicates, relations) } -> std::same_as<bool>;
                           })
        {
            symmetry.addRelationPreservingClasses(
                query,
                [&](std::span<const int> predicates, std::span<const int> relations)
                { return costs.certifiesSymmetry(query, predicates, relations); });
        }
    }

    Units makeUnits() const
    {
        if constexpr (with_units)
            return Units(query, expression, costs);
        else
            return {};
    }

    auto makeFilters() const
    {
        if constexpr (with_filters)
            return DerivedFilters(query);
        else
            return NoUnits{};
    }

    int memoSizingCount() const
    {
        const PredicateSet outstanding = expression.outstanding(expression.getInitial());
        if constexpr (options.symmetry)
        {
            if (std::has_single_bit(symmetry.representatives(outstanding)))
                return 1;
        }
        return std::popcount(outstanding);
    }

    struct SearchState
    {
        SearchState(
            Residual residual_,
            const Assignment & assignment_,
            const Streams & bundle_,
            const Decisions & decisions_,
            const Implied & implied_)
            : residual(residual_)
            , assignment(assignment_)
            , bundle(bundle_)
            , decisions(decisions_)
            , implied(implied_)
        {
        }

        /// Derives the streams in place; aggregate initialization would first clear the whole object.
        template <std::invocable DeriveStreams>
        SearchState(
            Residual residual_,
            const Assignment & assignment_,
            const DeriveStreams & derive_streams,
            const Decisions & decisions_,
            const Implied & implied_)
            : residual(residual_)
            , assignment(assignment_)
            , bundle(derive_streams())
            , decisions(decisions_)
            , implied(implied_)
        {
        }

        Residual residual;
        Assignment assignment;
        Streams bundle;
        [[no_unique_address]] Decisions decisions;
        [[no_unique_address]] Implied implied;
    };

    Carried carriedAfter(const SearchState & state, int predicate, bool value) const
    {
        return carriedAfter(state, predicate, expression.assign(state.residual, predicate, value), ~MapSet{0});
    }

    Carried carriedNow(const SearchState & state) const
    {
        return columns.carried(expression.outstanding(state.residual) | state.bundle.getPending(), state.bundle.getAvailable());
    }

    [[gnu::always_inline]] Carried carriedAfter(const SearchState & state, int predicate, Residual residual, MapSet within) const
    {
        if (residual.isFalse())
            return {};
        return columns.carried(
            expression.outstanding(residual) | state.bundle.getPending(),
            state.bundle.getAvailable() | query.predicates[predicate].maps,
            within);
    }

    struct Branch
    {
        Residual residual;
        Assignment assignment;
        [[no_unique_address]] Decisions decisions;
        [[no_unique_address]] Implied implied{};
        bool is_terminal = false;
        double plan_cost = NO_PLAN;
        double failed_budget = NEVER_FAILED;
        double lower_bound = 0.0;
    };

    /// A counting semijoin drops a component on the true branch (bit 0 of `drop`), the false branch (bit 1) or both.
    struct Candidate
    {
        int predicate;
        bool complement;
        double operator_cost;
        Residual if_true;
        Residual if_false;
        [[no_unique_address]] UnitChoice unit;
        [[no_unique_address]] std::conditional_t<with_cross_products, RelationSet, NoPair> pair;
        [[no_unique_address]] std::conditional_t<with_counting, UInt8, NoDrop> drop;
        [[no_unique_address]] std::conditional_t<defers_units, bool, NoDefer> deferred;
    };

    static bool drops([[maybe_unused]] const Candidate & candidate, [[maybe_unused]] bool value)
    {
        if constexpr (with_counting)
            return ((candidate.drop >> (value ? 0 : 1)) & 1) != 0;
        else
            return false;
    }

    class CandidateStack
    {
    public:
        void reserve(size_t count)
        {
            const size_t size = this->size();
            if (size + count <= stored.size())
                return;
            stored.resize(std::max(size + count, 2 * stored.size()));
            top = stored.data() + size;
        }

        size_t size() const { return static_cast<size_t>(top - stored.data()); }

        void resize(size_t size) { top = stored.data() + size; }

        Candidate & operator[](size_t at) { return stored[at]; }

        /// The place of the next candidate, which must be reserved.
        Candidate & next() { return *top; }

        void keepNext(bool kept) { top += kept; }

        Candidate & emplace_back()
        {
            reserve(1);
            return *top++ = Candidate{};
        }

    private:
        std::vector<Candidate> stored;
        Candidate * top = nullptr;
    };

    struct Outcome
    {
        double cost;
        double lower_bound;

        bool found() const { return cost != NO_PLAN; }
    };

    SearchState initialState() const
    {
        SearchState root(expression.getInitial(), Assignment{}, [&] { return Streams(query, &cardinalities); }, Decisions{}, Implied{});
        imply(root.residual, root.assignment, root.implied, 0);
        return root;
    }

    static constexpr bool isFilter(int predicate) { return with_filters && predicate <= first_filter && predicate > cross_product_choice; }

    static constexpr int filterOf(int predicate) { return first_filter - predicate; }

    Key keyOf(const SearchState & state) const
    {
        return keyFor(
            state.assignment,
            with_complements ? state.bundle.getPending() : 0,
            state.decisions,
            state.bundle.appliedFilters(),
            componentsOf(state.bundle),
            state.implied,
            state.bundle.countKey());
    }

    /// Without units, the applied filters take the free bits above the n predicates.
    Key keyFor(
        const Assignment & assignment,
        PredicateSet pending,
        [[maybe_unused]] const Decisions & decisions,
        [[maybe_unused]] UInt32 filters,
        [[maybe_unused]] UInt64 components,
        [[maybe_unused]] Implied implied,
        [[maybe_unused]] UInt64 counts) const
    {
        if constexpr (with_units)
        {
            const auto key = decisions.key(assignment.key(pending));
            if constexpr (with_filters || with_cross_products || with_implications)
            {
                UnitKey extended{key};
                if constexpr (with_filters)
                    extended.filters = filters;
                if constexpr (with_cross_products)
                    extended.components = components;
                if constexpr (with_implications)
                    extended.implied = implied;
                return extended;
            }
            else
            {
                return key;
            }
        }
        else
        {
            AssignmentKey key = assignment.key(pending);
            if constexpr (with_filters)
            {
                if (filters != 0)
                    key |= UInt64{filters} << (32 + query.predicateCount());
            }
            if constexpr (with_cross_products || with_implications || with_counting)
            {
                PlainKey extended{key};
                if constexpr (with_cross_products)
                    extended.components = components;
                if constexpr (with_implications)
                    extended.implied = implied;
                if constexpr (with_counting)
                    extended.counts = counts;
                return extended;
            }
            else
            {
                return key;
            }
        }
    }

    static UInt64 componentsOf([[maybe_unused]] const Streams & streams)
    {
        if constexpr (with_cross_products)
            return streams.componentKey();
        else
            return 0;
    }

    UInt64 componentsAfter(const SearchState & state, [[maybe_unused]] int predicate, [[maybe_unused]] bool merges) const
    {
        if constexpr (with_cross_products)
        {
            if (!merges || !state.bundle.connectsComponents(query, predicate))
                return state.bundle.componentKey();
            RelationSet merged = 0;
            for (int relation : members(query.predicates[predicate].relations))
            {
                merged |= state.bundle.componentOf(relation);
            }
            return state.bundle.componentKey(merged);
        }
        else
        {
            return 0;
        }
    }

    /// Assigns what the implications and the applied filters force, until nothing changes (Sec. 5.4).
    void imply(
        [[maybe_unused]] Residual & residual,
        [[maybe_unused]] Assignment & assignment,
        [[maybe_unused]] Implied & implied,
        [[maybe_unused]] UInt32 filters) const
    {
        if constexpr (with_implications)
        {
            bool changed = true;
            const auto settle = [&](int predicate, bool value)
            {
                const PredicateSet bit = predicateBit(predicate);
                if ((assignment.assigned & bit) != 0)
                    return ((assignment.satisfied & bit) != 0) == value;
                residual = expression.assign(residual, predicate, value);
                assignment = assignment.with(predicate, value);
                implied |= bit;
                changed = true;
                return true;
            };
            while (changed)
            {
                changed = false;
                for (const Implication & rule : query.implications)
                {
                    if ((rule.premises & ~assignment.assigned) != 0 || ((rule.satisfied ^ assignment.satisfied) & rule.premises) != 0)
                    {
                        continue;
                    }
                    if (!settle(rule.predicate, rule.value))
                    {
                        residual = Residual::constant(false);
                        return;
                    }
                }
                if constexpr (with_filters)
                {
                    for (int index : members(filters))
                    {
                        const Formula & formula = derived_filters[index].formula;
                        if (formula.evaluate(assignment.assigned, assignment.satisfied).value == false)
                        {
                            residual = Residual::constant(false);
                            return;
                        }
                        for (int predicate : members(static_cast<PredicateSet>(derived_filters[index].predicates & ~assignment.assigned)))
                        {
                            const Assignment without = assignment.with(predicate, false);
                            if (formula.evaluate(without.assigned, without.satisfied).value == false)
                                settle(predicate, true);
                        }
                    }
                }
            }
        }
    }

    std::pair<RelationSet, RelationSet> crossedComponents(const SearchState & state, RelationSet pair) const
    {
        const int first = lowestMember(pair);
        return {
            state.bundle.componentOf(first), state.bundle.componentOf(lowestMember(static_cast<RelationSet>(pair & ~relationBit(first))))};
    }

    Streams crossedStreams(const SearchState & state, [[maybe_unused]] RelationSet pair) const
    {
        if constexpr (with_cross_products)
        {
            const auto [left, right] = crossedComponents(state, pair);
            return state.bundle.afterCrossProduct(query, left, right);
        }
        else
        {
            return state.bundle;
        }
    }

    double evaluationCost(const SearchState & state, int predicate) const
    {
        return evaluationCost(state, predicate, expression.assign(state.residual, predicate, true));
    }

    [[gnu::always_inline]] double evaluationCost(const SearchState & state, int predicate, Residual on_true) const
    {
        return state.bundle.evaluationCost(
            query, costs, map_prices, predicate, [&](MapSet within) { return carriedAfter(state, predicate, on_true, within); });
    }

    double countingCost(const SearchState & state, int predicate, RelationSet dropped, unsigned drop) const
    {
        return state.bundle.countingCost(
            query,
            costs,
            predicate,
            dropped,
            (drop & 1) != 0,
            (drop & 2) != 0,
            carriedAfter(state, predicate, true),
            carriedAfter(state, predicate, false));
    }

    Streams streamsAfter(const SearchState & state, const Candidate & candidate, bool value) const
    {
        if (drops(candidate, value))
            return countedStreams(state, candidate.predicate, value);
        if constexpr (with_cross_products)
        {
            if (candidate.predicate == cross_product_choice)
                return crossedStreams(state, candidate.pair);
        }
        if (isFilter(candidate.predicate))
            return filteredStreams(state, filterOf(candidate.predicate));
        if constexpr (with_units)
        {
            if (candidate.predicate < 0)
                return unitStreams(state, candidate.unit, value);
        }
        return state.bundle.after(query, candidate.predicate, value, with_complements && !value && candidate.complement);
    }

    Streams unitStreams(const SearchState & state, const UnitChoice & unit, bool value) const
    {
        const double probability = units.probability(unit, state.residual);
        const double factor = value ? probability : 1.0 - probability;
        if (with_composites && unit.composite && !value)
        {
            return state.bundle.afterPendingUnit(query, unit.predicates, lowestMember(unit.inner), factor);
        }
        if (unit.partner != 0)
        {
            return state.bundle.afterJoinUnit(query, unit.component, unit.partner, unit.leader(), factor);
        }
        return state.bundle.afterUnit(query, unit.component, unit.leader(), factor);
    }

    double unitCost(const SearchState & state, const UnitChoice & unit) const
    {
        if (with_composites && unit.composite)
        {
            return state.bundle.compositeJoinCost(
                query,
                costs,
                unit.predicates,
                units.carried(units.outcome(state.residual, unit, true), state.bundle, state.bundle.getAvailable()));
        }
        if (unit.partner != 0)
        {
            return units.template joinCostWithin<with_complements>(unit, state.residual, state.bundle, UNLIMITED).cost;
        }
        return state.bundle.rowsOf(unit.component)
            * units.costPerTuple(unit, state.residual, state.bundle.getAvailable(), columnPerTuple(state, unit.component));
    }

    double columnPerTuple(const SearchState & state, RelationSet component) const
    {
        const double rows = state.bundle.rowsOf(component);
        return rows > 0.0 ? costs.column(rows) / rows : 0.0;
    }

    Streams filteredStreams(const SearchState & state, [[maybe_unused]] int index) const
    {
        if constexpr (with_filters)
            return state.bundle.afterFilter(query, derived_filters, index);
        else
            return state.bundle;
    }

    double filterCost(const SearchState & state, [[maybe_unused]] int index) const
    {
        if constexpr (with_filters)
        {
            const RelationSet relation = relationBit(derived_filters[index].relation);
            return state.bundle.rowsOf(relation)
                * derived_filters.costPerTuple(index, state.bundle.getAvailable(), costs, columnPerTuple(state, relation));
        }
        else
        {
            return 0.0;
        }
    }

    Streams countedStreams(const SearchState & state, [[maybe_unused]] int predicate, [[maybe_unused]] bool value) const
    {
        if constexpr (with_counting)
        {
            return state.bundle.afterCount(query, predicate, value, state.bundle.droppable(query, predicate));
        }
        else
        {
            return state.bundle;
        }
    }

    double terminalCost(const SearchState & state, int predicate, bool value, Residual residual, bool complement) const
    {
        if (residual.isFalse())
            return 0.0;
        return state.bundle.after(query, predicate, value, with_complements && complement).completionCost(query, costs);
    }

    double terminalCost(const SearchState & state) const
    {
        return state.residual.isTrue() ? state.bundle.completionCost(query, costs) : 0.0;
    }

    Branch branchOf(const SearchState & state, const Candidate & candidate, bool value) const
    {
        if (drops(candidate, value))
            return countBranch(state, candidate.predicate, value);
        if constexpr (with_cross_products)
        {
            if (candidate.predicate == cross_product_choice)
                return crossBranch(state, candidate.pair, value);
        }
        if (isFilter(candidate.predicate))
            return filterBranch(state, filterOf(candidate.predicate), value);
        if constexpr (with_units)
        {
            if (candidate.predicate < 0)
                return unitBranch(state, candidate.unit, value);
        }
        return branch(state, candidate.predicate, value, value ? candidate.if_true : candidate.if_false, !value && candidate.complement);
    }

    Branch filterBranch(const SearchState & state, int index, bool value) const
    {
        Branch result{state.residual, state.assignment, state.decisions, state.implied};
        if (!value)
        {
            result.is_terminal = true;
            result.plan_cost = 0.0;
            return result;
        }
        const UInt32 filters = state.bundle.appliedFilters() | UInt32{1} << index;
        imply(result.residual, result.assignment, result.implied, filters);
        if (result.residual.isConstant())
        {
            result.is_terminal = true;
            result.plan_cost = result.residual.isFalse() ? 0.0 : filteredStreams(state, index).completionCost(query, costs);
            result.lower_bound = result.plan_cost;
            return result;
        }
        const Key key = keyFor(
            result.assignment,
            with_complements ? state.bundle.getPending() : 0,
            result.decisions,
            filters,
            componentsOf(state.bundle),
            result.implied,
            state.bundle.countKey());
        if (const auto * known = memo.find(key))
        {
            result.plan_cost = known->plan_cost;
            result.failed_budget = known->failed_budget;
            if constexpr (options.lower_bounds)
                result.lower_bound = known->lower_bound;
        }
        return result;
    }

    Branch crossBranch(const SearchState & state, RelationSet pair, bool value) const
    {
        Branch result{state.residual, state.assignment, state.decisions, state.implied};
        if (!value)
        {
            result.is_terminal = true;
            result.plan_cost = 0.0;
            return result;
        }
        const auto [left, right] = crossedComponents(state, pair);
        const RelationSet merged = left | right;
        const PredicateSet pending = with_complements ? state.bundle.pendingOutside(query, merged) : 0;
        const Key key = keyFor(
            result.assignment,
            pending,
            result.decisions,
            state.bundle.appliedFilters(),
            state.bundle.componentKey(merged),
            result.implied,
            state.bundle.countKey());
        if (const auto * known = memo.find(key))
        {
            result.plan_cost = known->plan_cost;
            result.failed_budget = known->failed_budget;
            if constexpr (options.lower_bounds)
                result.lower_bound = known->lower_bound;
        }
        return result;
    }

    Branch unitBranch(const SearchState & state, const UnitChoice & unit, bool value) const
    {
        Branch result{units.outcome(state.residual, unit, value), state.assignment, state.decisions.with(unit, value), state.implied};
        if (result.residual.isConstant())
        {
            result.is_terminal = true;
            result.plan_cost = result.residual.isFalse() ? 0.0 : unitStreams(state, unit, value).completionCost(query, costs);
            result.lower_bound = result.plan_cost;
            return result;
        }
        const bool joins = unit.partner != 0 && (!unit.composite || value);
        const RelationSet merged = joins ? unit.component | unit.partner : 0;
        UInt64 components = 0;
        if constexpr (with_cross_products)
            components = state.bundle.componentKey(merged);
        PredicateSet pending = 0;
        if constexpr (with_complements)
            pending = joins ? state.bundle.pendingOutside(query, merged) : state.bundle.getPending();
        const Key key = keyFor(
            result.assignment,
            pending,
            result.decisions,
            state.bundle.appliedFilters(),
            components,
            result.implied,
            state.bundle.countKey());
        if (const auto * known = memo.find(key))
        {
            result.plan_cost = known->plan_cost;
            result.failed_budget = known->failed_budget;
            if constexpr (options.lower_bounds)
                result.lower_bound = known->lower_bound;
        }
        return result;
    }

    Branch branch(const SearchState & state, int predicate, bool value, Residual residual, bool complement) const
    {
        Branch result{residual, state.assignment.with(predicate, value), state.decisions, state.implied};
        imply(result.residual, result.assignment, result.implied, state.bundle.appliedFilters());
        if (result.residual.isConstant())
        {
            result.is_terminal = true;
            result.plan_cost = terminalCost(state, predicate, value, result.residual, complement);
            result.lower_bound = result.plan_cost;
            return result;
        }
        PredicateSet pending = 0;
        if constexpr (with_complements)
            pending = state.bundle.pendingAfter(query, predicate, value, complement);
        const Key key = keyFor(
            result.assignment,
            pending,
            state.decisions,
            state.bundle.appliedFilters(),
            componentsAfter(state, predicate, value || (with_complements && complement)),
            result.implied,
            state.bundle.countKey());
        const auto & known = memo.probe(key);
        result.plan_cost = known.plan_cost;
        result.failed_budget = known.failed_budget;
        if constexpr (options.lower_bounds)
            result.lower_bound = known.lower_bound;
        return result;
    }

    Branch countBranch(const SearchState & state, int predicate, bool value) const
    {
        Branch result{
            expression.assign(state.residual, predicate, value), state.assignment.with(predicate, value), state.decisions, state.implied};
        const Streams next = countedStreams(state, predicate, value);
        if (result.residual.isConstant())
        {
            result.is_terminal = true;
            result.plan_cost = result.residual.isFalse() ? 0.0 : next.completionCost(query, costs);
            result.lower_bound = result.plan_cost;
            return result;
        }
        const Key key
            = keyFor(result.assignment, with_complements ? next.getPending() : 0, result.decisions, 0, 0, result.implied, next.countKey());
        if (const auto * known = memo.find(key))
        {
            result.plan_cost = known->plan_cost;
            result.failed_budget = known->failed_budget;
            if constexpr (options.lower_bounds)
                result.lower_bound = known->lower_bound;
        }
        return result;
    }

    [[gnu::always_inline]] Outcome
    request(const SearchState & state, const Candidate & candidate, bool value, const Branch & branch, double budget)
    {
        if (branch.plan_cost != NO_PLAN)
        {
            return {branch.plan_cost <= budget ? branch.plan_cost : NO_PLAN, branch.plan_cost};
        }
        if (budget < 0.0)
            return {NO_PLAN, branch.lower_bound};
        if (options.failed_budgets && branch.failed_budget >= budget)
            return {NO_PLAN, branch.lower_bound};
        if (options.lower_bounds && branch.lower_bound > budget)
            return {NO_PLAN, branch.lower_bound};
        if (options.rising_budget && branch.failed_budget != NEVER_FAILED)
        {
            /// Doubling could admit many cross products that the parent cannot afford.
            constexpr double growth = bounded_all ? 1.01 : 2.0;
            budget = std::max(budget, growth * branch.failed_budget);
        }
        return explore(state, candidate, value, branch, budget);
    }

    [[gnu::noinline]] Outcome
    explore(const SearchState & state, const Candidate & candidate, bool value, const Branch & branch, double budget)
    {
        if constexpr (key_is_assignment)
        {
            if (memo.outgrowsCache())
                prefetchBranches(branch.residual, branch.assignment);
        }
        const SearchState next(
            branch.residual, branch.assignment, [&] { return streamsAfter(state, candidate, value); }, branch.decisions, branch.implied);
        return expand(next, budget);
    }

    Outcome attempt(const SearchState & state, const Candidate & candidate, double limit, double best_cost)
    {
        if (options.cost_bounding && candidate.operator_cost > limit)
            return {NO_PLAN, candidate.operator_cost};
        return attempt(state, candidate, branchOf(state, candidate, true), branchOf(state, candidate, false), limit, best_cost);
    }

    Outcome attempt(
        const SearchState & state,
        const Candidate & candidate,
        const Branch & true_branch,
        const Branch & false_branch,
        double limit,
        double best_cost)
    {
        double true_bound = true_branch.lower_bound;
        double false_bound = false_branch.lower_bound;
        const auto failed = [&] { return Outcome{NO_PLAN, candidate.operator_cost + true_bound + false_bound}; };

        if constexpr (options.lower_bounds)
        {
            const double cheapest_completion = candidate.operator_cost + true_bound + false_bound;
            if (cheapest_completion > limit || cheapest_completion >= best_cost)
                return failed();
        }
        /// The false branch goes first if it can discard a subexpression, unless a pending join removes only its own leaf.
        bool true_first = true;
        if constexpr (bounded_all)
        {
            true_first = candidate.predicate >= 0 && state.bundle.connectsComponents(query, candidate.predicate)
                && std::popcount(false_branch.residual.leaves) + 1 >= std::popcount(state.residual.leaves);
            if (false_branch.plan_cost != NO_PLAN)
                true_first = true;
        }
        const Branch & first = true_first ? true_branch : false_branch;
        const Branch & second = true_first ? false_branch : true_branch;
        const double reserved = options.reservation ? second.lower_bound : 0.0;
        const Outcome first_result = request(state, candidate, true_first, first, limit - candidate.operator_cost - reserved);
        (true_first ? true_bound : false_bound) = first_result.lower_bound;
        if (!first_result.found())
            return failed();
        if (options.reservation && candidate.operator_cost + first_result.cost + reserved > limit)
            return failed();

        const Outcome second_result = request(state, candidate, !true_first, second, limit - candidate.operator_cost - first_result.cost);
        (true_first ? false_bound : true_bound) = second_result.lower_bound;
        if (!second_result.found())
            return failed();
        /// The summation order does not depend on which branch was searched first.
        const double true_cost = true_first ? first_result.cost : second_result.cost;
        const double false_cost = true_first ? second_result.cost : first_result.cost;
        const double total_cost = candidate.operator_cost + true_cost + false_cost;
        return {total_cost, total_cost};
    }

    Outcome expand(const SearchState & state, double budget)
    {
        ++statistics.expansions;
        const size_t first = candidates.size();
        double cheapest_completion = collectCandidates(state, options.cost_bounding ? budget : UNLIMITED);
        const size_t last = candidates.size();

        double best_cost = NO_PLAN;
        Candidate best{-1, false, 0.0, {}, {}, {}, {}, {}, {}};
        bool found = false;
        for (size_t i = first; i < last; ++i)
        {
            if constexpr (defers_units)
            {
                if (!withinLimit(state, candidates[i], std::min(budget, best_cost)))
                {
                    if constexpr (bounded_all)
                    {
                        cheapest_completion = std::min(cheapest_completion, candidates[i].operator_cost);
                    }
                    continue;
                }
            }
            /// A copy, because deeper searches may reallocate the stack.
            const Candidate candidate = candidates[i];
            const double limit = options.cost_bounding ? std::min(budget, best_cost) : UNLIMITED;
            const Outcome outcome = attempt(state, candidate, limit, best_cost);
            cheapest_completion = std::min(cheapest_completion, outcome.lower_bound);
            if (outcome.found() && outcome.cost <= budget && outcome.cost < best_cost)
            {
                best_cost = outcome.cost;
                best = candidate;
                found = true;
            }
        }
        if constexpr (defers_units && !bounded_all)
        {
            for (size_t i = first; i < last && !found; ++i)
            {
                if (candidates[i].deferred && candidates[i].operator_cost < cheapest_completion)
                {
                    const auto bounded = units.template joinCostWithin<with_complements>(
                        candidates[i].unit, state.residual, state.bundle, cheapest_completion);
                    if (bounded.found())
                        cheapest_completion = std::min(cheapest_completion, bounded.cost);
                }
            }
        }
        candidates.resize(first);

        const Key key = keyOf(state);
        if (!found)
            return {NO_PLAN, recordFailure(key, budget, cheapest_completion)};
        auto & entry = memo.findOrInsert(key);
        PredicateSet stored = 0;
        if constexpr (with_units)
            stored = best.predicate == -1 ? best.unit.predicates : 0;
        if constexpr (with_cross_products)
        {
            if (best.predicate == cross_product_choice)
                stored = best.pair;
        }
        if constexpr (with_counting)
            stored = best.drop;
        entry.setPlan(best_cost, {best.predicate, best.complement, stored});
        return {best_cost, best_cost};
    }

    /// After cross products, only predicates exchanged with every relation kept are exchangeable.
    PredicateSet tried([[maybe_unused]] const SearchState & state, PredicateSet outstanding) const
    {
        if constexpr (with_cross_products && options.symmetry)
        {
            if (state.bundle.appliedFilters() == 0)
                return symmetry.relationPreservingRepresentatives(outstanding);
        }
        return outstanding;
    }

    /// Computes the cost of a deferred join unit if it is at most `limit`, and improves its lower bound otherwise.
    bool withinLimit(const SearchState & state, Candidate & candidate, double limit)
    {
        if (!candidate.deferred)
            return true;
        if (candidate.operator_cost > limit)
            return false;
        const auto bounded = units.template joinCostWithin<with_complements>(candidate.unit, state.residual, state.bundle, limit);
        candidate.operator_cost = bounded.found() ? bounded.cost : bounded.lower_bound;
        candidate.deferred = !bounded.found();
        return bounded.found();
    }

    /// Independent predicates on one stream form one selection unit, whose search considers every order.
    bool collectSelectionSuffix(const SearchState & state, PredicateSet outstanding)
    {
        if (state.bundle.componentOf(0) != state.bundle.getRelations() || derived_filters.size() != 0 || !query.implications.empty()
            || query.equalities != 0 || expression.getSharedLeaves() != 0)
            return false;
        if (std::has_single_bit(outstanding))
        {
            const int predicate = lowestMember(outstanding);
            writeCandidate(
                candidates.emplace_back(),
                predicate,
                false,
                evaluationCost(state, predicate),
                expression.assign(state.residual, predicate, true),
                expression.assign(state.residual, predicate, false));
        }
        else
        {
            found_units.clear();
            units.collect(state.residual, state.bundle, found_units);
            const auto full
                = std::find_if(found_units.begin(), found_units.end(), [&](const Unit & unit) { return unit.predicates == outstanding; });
            if (full == found_units.end())
                return false;
            Candidate & added = candidates.emplace_back();
            added.predicate = -1;
            added.unit = *full;
            added.operator_cost = unitCost(state, *full);
        }
        return true;
    }

    void chooseFirst(const SearchState & state, size_t first)
    {
        double best = NO_PLAN;
        auto next = first;
        for (size_t i = first; i < candidates.size(); ++i)
        {
            const auto & candidate = candidates[i];
            if (candidate.operator_cost >= best)
                continue;
            const Residual rejected = candidate.predicate < 0 ? units.outcome(state.residual, candidate.unit, false)
                                                              : expression.assign(state.residual, candidate.predicate, false);
            const double rank = candidate.operator_cost * (rejected.isFalse() ? 1.0 : 2.0);
            if (rank < best)
            {
                best = rank;
                next = i;
            }
        }
        if (next != first)
            std::swap(candidates[next], candidates[first]);
    }

    /// Returns the cheapest operator over the budget, a lower bound for the predicates left out.
    double collectCandidates(const SearchState & state, double budget)
    {
        const size_t first = candidates.size();
        const PredicateSet outstanding = expression.outstanding(state.residual);
        if constexpr (bounded_all)
        {
            if (collectSelectionSuffix(state, outstanding))
                return NO_PLAN;
        }
        FirstCosts prices;
        /// An applied filter may tell exchangeable predicates apart.
        const bool symmetric = options.symmetry && state.bundle.appliedFilters() == 0 && !state.bundle.hasCrossProduct();
        const PredicateSet predicates_tried = symmetric ? symmetry.representatives(outstanding) : tried(state, outstanding);
        if constexpr (bounded_all)
        {
            if (predicates_tried != outstanding)
                prices.fill(0.0);
        }
        double cheapest_left_out = NO_PLAN;
        /// Written in any case and then kept or not without a branch, since the outcome is hard to predict.
        const auto add = [&](int predicate, bool complement, double operator_cost, Residual if_true, Residual if_false)
        {
            writeCandidate(candidates.next(), predicate, complement, operator_cost, if_true, if_false);
            static constexpr std::array<double, 2> added_cost{0.0, NO_PLAN};
            const bool kept = operator_cost <= budget;
            cheapest_left_out = std::min(cheapest_left_out, operator_cost + added_cost[kept]);
            candidates.keepNext(kept);
        };
        if constexpr (!with_counting)
        {
            candidates.reserve(static_cast<size_t>(std::popcount(predicates_tried)) * (with_complements ? 2 : 1));
        }
        for (int predicate : members(predicates_tried))
        {
            if constexpr (with_counting)
                candidates.reserve(2);
            const Residual if_true = expression.assignOutstanding(state.residual, predicate, true);
            const Residual if_false = expression.assignOutstanding(state.residual, predicate, false);
            if constexpr (with_complements)
            {
                const bool join = state.bundle.connectsComponents(query, predicate);
                const Carried on_true = join ? carriedAfter(state, predicate, if_true, ~MapSet{0}) : Carried{};
                const double operator_cost = state.bundle.evaluationCost(query, costs, predicate, on_true);
                if constexpr (!key_is_assignment && !bounded_all)
                    prefetchBranches(state, predicate);
                if constexpr (bounded_all)
                    prices[predicate] = operator_cost;
                add(predicate, false, operator_cost, if_true, if_false);
                /// Even with a dead false branch, the loop may be cheaper, since it can evaluate the maps on the pairs.
                if (join)
                {
                    if constexpr (bounded_all)
                    {
                        const double bound = costs.combine * state.bundle.joinPairs(query, predicate);
                        if (bound > budget)
                        {
                            cheapest_left_out = std::min(cheapest_left_out, bound);
                            prices[predicate] = std::min(operator_cost, bound);
                            continue;
                        }
                    }
                    const double other = state.bundle.complementJoinCost(
                        query, costs, predicate, on_true, carriedAfter(state, predicate, if_false, ~MapSet{0}), operator_cost);
                    if constexpr (bounded_all)
                        prices[predicate] = std::min(operator_cost, other);
                    add(predicate, true, other, if_true, if_false);
                }
            }
            else
            {
                const double operator_cost = evaluationCost(state, predicate, if_true);
                if constexpr (!key_is_assignment)
                    prefetchBranches(state, predicate);
                add(predicate, false, operator_cost, if_true, if_false);
            }
            if constexpr (with_counting)
                addCountingSemijoins(state, predicate, if_true, if_false);
        }
        if constexpr (with_units)
        {
            /// A composite join can fit even if no single test does, since all its keys reduce the matches together.
            if (!bounded_all
                || (!std::has_single_bit(outstanding)
                    && (predicates_tried != outstanding || first != candidates.size() || units.canHaveComposites(outstanding))))
            {
                collectUnits(state, prices);
            }
        }
        if constexpr (bounded_all)
            chooseFirst(state, first);
        if constexpr (with_filters)
            collectFilters(state, outstanding);
        if constexpr (with_cross_products)
        {
            if (!bounded_all || state.bundle.componentOf(0) != state.bundle.getRelations())
            {
                collectCrossProducts(state, budget, cheapest_left_out);
            }
        }
        return cheapest_left_out;
    }

    /// One alternative for every nonempty set of branches that can drop the component (Sec. 5.3).
    void addCountingSemijoins(const SearchState & state, int predicate, Residual if_true, Residual if_false)
    {
        const RelationSet dropped = state.bundle.droppable(query, predicate);
        if (dropped == 0)
            return;
        unsigned possible = 0;
        for (const bool value : {true, false})
        {
            const Residual residual = value ? if_true : if_false;
            if (residual.isFalse())
                continue;
            bool referenced = false;
            for (int other : members(expression.outstanding(residual)))
            {
                referenced |= (query.predicates[other].relations & dropped) != 0;
            }
            if (!referenced)
                possible |= value ? 1u : 2u;
        }
        for (unsigned drop = 1; drop <= 3; ++drop)
        {
            if ((drop & ~possible) != 0)
                continue;
            Candidate & added = candidates.emplace_back();
            writeCandidate(added, predicate, false, countingCost(state, predicate, dropped, drop), if_true, if_false);
            if constexpr (with_counting)
                added.drop = static_cast<UInt8>(drop);
        }
    }

    void collectUnits(const SearchState & state, [[maybe_unused]] const FirstCosts & prices)
    {
        found_units.clear();
        units.collect(state.residual, state.bundle, found_units);
        for (const Unit & unit : found_units)
        {
            if (overlapsFilters(state, unit.predicates))
                continue;
            Candidate & added = candidates.emplace_back();
            added.predicate = -1;
            added.complement = with_composites && unit.composite;
            added.unit = unit;
            if constexpr (defers_units)
            {
                if (unit.partner != 0 && !(with_composites && unit.composite))
                {
                    added.operator_cost = 0.0;
                    if constexpr (bounded_all)
                    {
                        /// The cheapest first step inside the unit bounds its cost.
                        added.operator_cost = NO_PLAN;
                        for (int p : members(unit.predicates))
                            added.operator_cost = std::min(added.operator_cost, prices[p]);
                    }
                    added.deferred = true;
                    continue;
                }
                added.deferred = false;
            }
            added.operator_cost = unitCost(state, unit);
        }
    }

    void collectFilters(const SearchState & state, PredicateSet outstanding)
    {
        for (int index = 0; index < derived_filters.size(); ++index)
        {
            if (!applicable(state, index, outstanding))
                continue;
            writeCandidate(candidates.emplace_back(), first_filter - index, false, filterCost(state, index), {}, {});
        }
    }

    bool applicable(const SearchState & state, [[maybe_unused]] int index, [[maybe_unused]] PredicateSet outstanding) const
    {
        if constexpr (with_filters)
        {
            const DerivedFilter & filter = derived_filters[index];
            return (state.bundle.appliedFilters() >> index & 1) == 0 && (filter.predicates & ~outstanding) == 0
                && state.bundle.componentOf(filter.relation) == relationBit(filter.relation);
        }
        else
        {
            return false;
        }
    }

    void collectCrossProducts(const SearchState & state, double budget, double & lower)
    {
        const Carried carried = carriedNow(state);
        for (RelationSet rest = state.bundle.getRelations(); rest != 0;)
        {
            const RelationSet left = state.bundle.componentOf(lowestMember(rest));
            rest &= ~left;
            for (RelationSet others = rest; others != 0;)
            {
                const RelationSet right = state.bundle.componentOf(lowestMember(others));
                others &= ~right;
                if constexpr (bounded_all)
                {
                    const double bound = costs.combine * (state.bundle.rowsOf(left) * state.bundle.rowsOf(right));
                    if (bound > budget)
                    {
                        lower = std::min(lower, bound);
                        continue;
                    }
                }
                Candidate & added = candidates.emplace_back();
                added.predicate = cross_product_choice;
                added.complement = false;
                added.operator_cost = state.bundle.pairingCost(query, costs, static_cast<RelationSet>(left | right), carried);
                if constexpr (with_cross_products)
                    added.pair = relationBit(lowestMember(left)) | relationBit(lowestMember(right));
            }
        }
    }

    /// Unit probabilities ignore applied filters.
    bool overlapsFilters(const SearchState & state, [[maybe_unused]] PredicateSet predicates) const
    {
        if constexpr (with_filters)
        {
            for (int index : members(state.bundle.appliedFilters()))
            {
                if ((derived_filters[index].predicates & predicates) != 0)
                    return true;
            }
        }
        return false;
    }

    void prefetchBranches(const SearchState & state, int predicate) const
    {
        const PredicateSet pending = with_complements ? state.bundle.pendingAfter(query, predicate, false, false) : 0;
        const UInt32 filters = state.bundle.appliedFilters();
        memo.prefetch(keyFor(
            state.assignment.with(predicate, true),
            0,
            state.decisions,
            filters,
            componentsAfter(state, predicate, true),
            state.implied,
            state.bundle.countKey()));
        memo.prefetch(keyFor(
            state.assignment.with(predicate, false),
            pending,
            state.decisions,
            filters,
            componentsAfter(state, predicate, false),
            state.implied,
            state.bundle.countKey()));
    }

    void prefetchBranches(Residual residual, const Assignment & assignment) const
    {
        const PredicateSet outstanding = expression.outstanding(residual);
        for (int predicate : members(options.symmetry ? symmetry.representatives(outstanding) : outstanding))
        {
            memo.prefetch(assignment.with(predicate, true).key(0));
            memo.prefetch(assignment.with(predicate, false).key(0));
        }
    }

    /// In place: a temporary would be copied as a whole, which stalls.
    static void writeCandidate(Candidate & added, int predicate, bool complement, double operator_cost, Residual if_true, Residual if_false)
    {
        added.predicate = predicate;
        added.complement = complement;
        added.operator_cost = operator_cost;
        added.if_true = if_true;
        added.if_false = if_false;
        if constexpr (with_counting)
            added.drop = 0;
        if constexpr (defers_units)
            added.deferred = false;
    }

    double recordFailure(const Key & key, double budget, double cheapest_completion)
    {
        const double proven = options.lower_bounds ? std::max(budget, cheapest_completion) : budget;
        if constexpr (options.failed_budgets || options.lower_bounds)
        {
            auto & entry = memo.findOrInsert(key);
            /// A solved state stores its choice in place of the failed budget.
            if (options.failed_budgets && !entry.hasPlan())
                entry.failed_budget = budget;
            if constexpr (options.lower_bounds)
                entry.lower_bound = std::max(entry.lower_bound, proven);
        }
        return proven;
    }

    double greedyCost(const SearchState & state) const
    {
        const int chosen = greedyChoice(state);
        if (chosen < 0)
            return UNLIMITED;
        double total_cost = evaluationCost(state, chosen);
        for (const bool value : {true, false})
        {
            Residual residual = expression.assign(state.residual, chosen, value);
            Assignment assignment = state.assignment.with(chosen, value);
            Implied implied = state.implied;
            imply(residual, assignment, implied, state.bundle.appliedFilters());
            if (residual.isConstant())
            {
                total_cost += terminalCost(state, chosen, value, residual, false);
            }
            else
            {
                total_cost += greedyCost({residual, assignment, state.bundle.after(query, chosen, value), state.decisions, implied});
            }
        }
        return total_cost;
    }

    int greedyChoice(const SearchState & state) const
    {
        int best = -1;
        double best_cost = NO_PLAN;
        for (int predicate : members(expression.outstanding(state.residual)))
        {
            const double operator_cost = evaluationCost(state, predicate);
            if (operator_cost < best_cost)
            {
                best_cost = operator_cost;
                best = predicate;
            }
        }
        return best;
    }

    const Query & query;
    Costs costs;
    BooleanExpression expression;
    ColumnUse columns;
    MapPrices map_prices;
    Cardinalities cardinalities;
    SymmetryClasses symmetry;
    BasicMemoTable<Key> memo;
    mutable Units units;
    mutable std::conditional_t<with_filters, DerivedFilters, NoUnits> derived_filters;
    SearchStatistics statistics;
    CandidateStack candidates;
    std::vector<Unit> found_units;
};

}
