#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/CostModel.h>
#include <tdbypass/Expression.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

namespace baseline_detail
{

inline void collectConjuncts(const Formula & formula, Formulas & conjuncts)
{
    if (formula.getKind() != Formula::Kind::And)
    {
        conjuncts.push_back(formula);
        return;
    }
    for (const Formula & operand : formula.getOperands())
        collectConjuncts(operand, conjuncts);
}

inline Formulas conjunctsOf(const Formula & formula)
{
    Formulas conjuncts;
    collectConjuncts(formula, conjuncts);
    return conjuncts;
}

inline void collectOperands(const Formula & formula, Formula::Kind kind, FormulaPointers & operands)
{
    for (const Formula & operand : formula.getOperands())
    {
        if (operand.getKind() == kind)
            collectOperands(operand, kind, operands);
        else
            operands.push_back(&operand);
    }
}

inline PredicateSet predicatesOf(const Formula & formula)
{
    if (formula.getKind() == Formula::Kind::Predicate)
        return predicateBit(formula.getPredicateIndex());
    PredicateSet predicates = 0;
    for (const Formula & operand : formula.getOperands())
        predicates |= predicatesOf(operand);
    return predicates;
}

inline RelationSet relationsOf(const Query & query, PredicateSet predicates)
{
    RelationSet relations = 0;
    for (int predicate : members(predicates))
        relations |= query.predicates[predicate].relations;
    return relations;
}

inline double probabilityOf(const Query & query, const Formula & formula)
{
    return formula.probability(0, 0, [&](int predicate) { return query.predicates[predicate].selectivity; });
}

}

template <typename Costs = CostModel>
class TaggedExecution
{
public:
    explicit TaggedExecution(const Query & query_, Costs costs_ = {})
        : query(query_)
        , costs(costs_)
        , expression(query_.condition, query_.predicateCount())
    {
        for (const MapOperator & map : query_.maps)
        {
            if (!map.column)
                throw std::invalid_argument("Tagged execution does not model map operators");
        }
        for (const Predicate & predicate : query_.predicates)
            columns |= predicate.maps;
        for (const Formula & conjunct : baseline_detail::conjunctsOf(query_.condition))
        {
            if (conjunct.getKind() == Formula::Kind::Predicate && query_.predicates[conjunct.getPredicateIndex()].isJoin())
            {
                constraints |= predicateBit(conjunct.getPredicateIndex());
            }
        }
        for (int predicate = 0; predicate < query_.predicateCount(); ++predicate)
        {
            if ((constraints & predicateBit(predicate)) == 0)
                tagged_filters.push_back(predicate);
        }
        parents.assign(query_.predicateCount(), -1);
        if (query_.condition.getKind() != Formula::Kind::Predicate)
            addTreeNode(query_.condition);
    }

    /// Tagged execution has only hash joins on conjuncts and filters on single relations; the joins must connect all relations.
    bool supports() const
    {
        RelationSet all = 0;
        RelationSet reached = query.relationCount() > 0 ? relationBit(0) : 0;
        for (int relation = 0; relation < query.relationCount(); ++relation)
            all |= relationBit(relation);
        for (bool grown = true; grown;)
        {
            grown = false;
            for (int predicate : members(constraints))
            {
                const RelationSet relations = query.predicates[predicate].relations;
                if ((relations & reached) == 0 || isSubset(relations, reached))
                    continue;
                reached |= relations;
                grown = true;
            }
        }
        const bool filters_on_one_relation = std::none_of(
            tagged_filters.begin(), tagged_filters.end(), [&](int predicate) { return query.predicates[predicate].isJoin(); });
        return filters_on_one_relation && reached == all;
    }

    /// The cheapest of the four plans, with the tag overhead. Infinity if tagged execution cannot evaluate the query.
    double optimize() const
    {
        if (!supports())
            return std::numeric_limits<double>::infinity();
        double scans = 0.0;
        for (int relation = 0; relation < query.relationCount(); ++relation)
        {
            scans += costs.scan_read * query.relations[relation].cardinality * width(relationBit(relation));
        }
        return costs.tag_overhead * (scans + std::min({pushdown(), pullup(), iterpush(), pushconj()}));
    }

private:
    static constexpr int at_root = 1 << 20;

    struct Slice
    {
        Residual residual;
        Assignment tag;
        double rows;
    };

    using Slices = std::vector<Slice>;

    struct Tagged
    {
        RelationSet relations = 0;
        Slices slices;
        std::vector<std::pair<int, int>> waiting;
    };

    using TaggedInputs = std::vector<Tagged>;
    using InputPair = std::pair<size_t, size_t>;
    using RelationPair = std::pair<RelationSet, RelationSet>;
    using JoinTree = std::vector<RelationPair>;

    struct Plan
    {
        std::vector<int> lift;
        std::vector<int> sequence;
    };

    struct Outcome
    {
        double cost = 0.0;
        int root = 0;
        std::vector<int> node_of;
        std::vector<std::vector<int>> chains;
    };

    struct TreeNode
    {
        bool is_conjunction;
        PredicateSet below = 0;
    };

    int addTreeNode(const Formula & formula)
    {
        const int node = static_cast<int>(tree_nodes.size());
        tree_nodes.push_back({formula.getKind() == Formula::Kind::And, 0});
        FormulaPointers operands;
        baseline_detail::collectOperands(formula, formula.getKind(), operands);
        PredicateSet below = 0;
        for (const Formula * operand : operands)
        {
            if (operand->getKind() == Formula::Kind::Predicate)
            {
                parents[operand->getPredicateIndex()] = node;
                below |= predicateBit(operand->getPredicateIndex());
            }
            else
            {
                below |= tree_nodes[addTreeNode(*operand)].below;
            }
        }
        tree_nodes[node].below = below;
        return node;
    }

    double benefit(int predicate, const std::vector<int> & unapplied) const
    {
        const int parent = parents[predicate];
        if (parent < 0)
            return 0.0;
        const double selectivity = query.predicates[predicate].selectivity;
        const double per_filter = tree_nodes[parent].is_conjunction ? 1.0 - selectivity : selectivity;
        double total = 0.0;
        for (int other : unapplied)
        {
            if (other != predicate && (tree_nodes[parent].below & predicateBit(other)) != 0)
                total += per_filter;
        }
        return total;
    }

    std::vector<int> benefitingOrder(std::vector<int> filters) const
    {
        std::vector<double> score(query.predicateCount(), 0.0);
        for (int filter : filters)
            score[filter] = benefit(filter, filters) / query.predicates[filter].evaluation_cost;
        std::stable_sort(filters.begin(), filters.end(), [&](int a, int b) { return score[a] > score[b]; });
        return filters;
    }

    static void mergeEqualTags(Slices & slices)
    {
        std::unordered_map<UInt64, size_t> index;
        Slices merged;
        merged.reserve(slices.size());
        for (const Slice & slice : slices)
        {
            const auto [position, inserted] = index.try_emplace(slice.residual.leaves, merged.size());
            if (inserted)
                merged.push_back(slice);
            else
                merged[position->second].rows += slice.rows;
        }
        slices = std::move(merged);
    }

    double applyFilter(Tagged & tagged, int predicate) const
    {
        const Predicate & filter = query.predicates[predicate];
        double cost = 0.0;
        Slices next;
        for (const Slice & slice : tagged.slices)
        {
            if ((expression.outstanding(slice.residual) & predicateBit(predicate)) == 0)
            {
                next.push_back(slice);
                continue;
            }
            cost += costs.selection(slice.rows, filter);
            /// A tuple sets its bit in the bitmap of every output slice [Kim and Madden, SIGMOD 2024, Sec. 2.5.2].
            for (const bool value : {true, false})
            {
                const Residual residual = expression.assign(slice.residual, predicate, value);
                if (residual.isFalse())
                    continue;
                const double share = value ? filter.selectivity : 1.0 - filter.selectivity;
                cost += costs.tag * slice.rows * share;
                next.push_back({residual, slice.tag.with(predicate, value), slice.rows * share});
            }
        }
        tagged.slices = std::move(next);
        mergeEqualTags(tagged.slices);
        return cost;
    }

    PredicateSet spanningConstraints(RelationSet left, RelationSet right) const
    {
        PredicateSet spanning = 0;
        for (int predicate : members(constraints))
        {
            const RelationSet relations = query.predicates[predicate].relations;
            if (isSubset(relations, left | right) && !isSubset(relations, left) && !isSubset(relations, right))
            {
                spanning |= predicateBit(predicate);
            }
        }
        return spanning;
    }

    std::pair<Tagged, double> join(const Tagged & left, const Tagged & right) const
    {
        const PredicateSet constraint = spanningConstraints(left.relations, right.relations);
        Predicate key{"", static_cast<RelationSet>(left.relations | right.relations), 1.0, 0.0};
        PredicateSet held = 0;
        for (int predicate : members(constraints))
        {
            const RelationSet relations = query.predicates[predicate].relations;
            if (isSubset(relations, left.relations) || isSubset(relations, right.relations))
                held |= predicateBit(predicate);
        }
        for (int predicate : members(constraint))
        {
            key.selectivity *= selectivityGiven(query, predicate, held);
            key.evaluation_cost += query.predicates[predicate].evaluation_cost;
            held |= predicateBit(predicate);
        }
        Tagged joined{key.relations, {}, {}};
        std::vector<bool> left_used(left.slices.size());
        std::vector<bool> right_used(right.slices.size());
        for (size_t l = 0; l < left.slices.size(); ++l)
        {
            for (size_t r = 0; r < right.slices.size(); ++r)
            {
                Residual residual = left.slices[l].residual;
                Assignment tag = left.slices[l].tag;
                const Assignment & other = right.slices[r].tag;
                for (int predicate : members(other.assigned))
                {
                    const bool value = (other.satisfied & predicateBit(predicate)) != 0;
                    residual = expression.assign(residual, predicate, value);
                    tag = tag.with(predicate, value);
                }
                for (int predicate : members(constraint))
                {
                    residual = expression.assign(residual, predicate, true);
                    tag = tag.with(predicate, true);
                }
                if (residual.isFalse())
                    continue;
                left_used[l] = right_used[r] = true;
                joined.slices.push_back({residual, tag, left.slices[l].rows * right.slices[r].rows * key.selectivity});
            }
        }
        mergeEqualTags(joined.slices);
        double left_rows = 0.0;
        double right_rows = 0.0;
        for (size_t l = 0; l < left.slices.size(); ++l)
            left_rows += left_used[l] ? left.slices[l].rows : 0.0;
        for (size_t r = 0; r < right.slices.size(); ++r)
            right_rows += right_used[r] ? right.slices[r].rows : 0.0;
        /// Always a hash join, whose matches are all tagged [Kim and Madden, SIGMOD 2024, Sec. 2.5.3].
        const double matches = left_rows * right_rows * key.selectivity;
        const double cost = costs.hashJoin(left_rows, right_rows, matches, key.evaluation_cost, 1)
            + costs.hashPayload(left_rows, right_rows, matches, width(left.relations), width(right.relations))
            + costs.tag * (std::min(left_rows, right_rows) + totalRows(joined));
        return {std::move(joined), cost};
    }

    static double totalRows(const Tagged & tagged)
    {
        double rows = 0.0;
        for (const Slice & slice : tagged.slices)
            rows += slice.rows;
        return rows;
    }

    int width(RelationSet relations) const
    {
        return std::popcount(query.mapsOn(columns, relations)) + std::popcount(static_cast<RelationSet>(query.projection() & relations));
    }

    void admit(Tagged & tagged, PredicateSet available, const Plan & plan, std::vector<int> & due) const
    {
        for (int predicate : members(available))
        {
            if (plan.lift[predicate] == 0)
                due.push_back(predicate);
            else
                tagged.waiting.push_back({predicate, plan.lift[predicate]});
        }
    }

    /// The hash join with the smallest result comes next [Kim and Madden, SIGMOD 2024, Sec. 4.2].
    InputPair greedyJoin(const TaggedInputs & parts) const
    {
        InputPair best{0, 1};
        double best_rows = std::numeric_limits<double>::infinity();
        for (size_t i = 0; i < parts.size(); ++i)
        {
            for (size_t j = i + 1; j < parts.size(); ++j)
            {
                if (spanningConstraints(parts[i].relations, parts[j].relations) == 0)
                    continue;
                if (const double rows = totalRows(join(parts[i], parts[j]).first); rows < best_rows)
                {
                    best_rows = rows;
                    best = {i, j};
                }
            }
        }
        return best;
    }

    static InputPair recordedJoin(const TaggedInputs & parts, const RelationPair & step)
    {
        size_t left = 0;
        size_t right = 0;
        for (size_t i = 0; i < parts.size(); ++i)
        {
            if (parts[i].relations == step.first)
                left = i;
            if (parts[i].relations == step.second)
                right = i;
        }
        return {std::min(left, right), std::max(left, right)};
    }

    PredicateSet newlyAvailable(RelationSet relations, RelationSet left, RelationSet right) const
    {
        PredicateSet available = 0;
        for (int predicate = 0; predicate < query.predicateCount(); ++predicate)
        {
            const RelationSet needed = query.predicates[predicate].relations;
            if (isSubset(needed, relations) && !isSubset(needed, left) && !isSubset(needed, right))
            {
                available |= predicateBit(predicate);
            }
        }
        return available;
    }

    std::vector<int> ordered(std::vector<int> due, const std::vector<int> & sequence) const
    {
        std::sort(due.begin(), due.end());
        std::vector<int> absent;
        std::vector<int> present;
        for (int predicate : due)
        {
            const bool listed = std::find(sequence.begin(), sequence.end(), predicate) != sequence.end();
            (listed ? present : absent).push_back(predicate);
        }
        absent = benefitingOrder(std::move(absent));
        const auto position = [&](int predicate) { return std::find(sequence.begin(), sequence.end(), predicate) - sequence.begin(); };
        std::stable_sort(present.begin(), present.end(), [&](int a, int b) { return position(a) < position(b); });
        absent.insert(absent.end(), present.begin(), present.end());
        return absent;
    }

    double applyAt(Tagged & tagged, int node, std::vector<int> due, const Plan & plan, Outcome & outcome) const
    {
        due = ordered(std::move(due), plan.sequence);
        double cost = 0.0;
        for (int predicate : due)
        {
            cost += applyFilter(tagged, predicate);
            outcome.node_of[predicate] = node;
        }
        outcome.chains[node] = std::move(due);
        return cost;
    }

    Outcome evaluate(const Plan & plan, JoinTree & tree) const
    {
        const int relation_count = query.relationCount();
        Outcome outcome{
            0.0,
            relation_count > 1 ? 2 * relation_count - 2 : 0,
            std::vector<int>(query.predicateCount(), -1),
            std::vector<std::vector<int>>(std::max(1, 2 * relation_count - 1))};
        PredicateSet filters = 0;
        for (int predicate : tagged_filters)
            filters |= predicateBit(predicate);
        TaggedInputs parts;
        for (int relation = 0; relation < relation_count; ++relation)
        {
            Tagged base{relationBit(relation), {{expression.getInitial(), {}, query.relations[relation].cardinality}}, {}};
            std::vector<int> due;
            admit(base, newlyAvailable(base.relations, 0, 0) & filters, plan, due);
            if (relation_count == 1)
            {
                for (const auto & [predicate, lift] : base.waiting)
                    due.push_back(predicate);
                base.waiting.clear();
            }
            outcome.cost += applyAt(base, relation, std::move(due), plan, outcome);
            parts.push_back(std::move(base));
        }
        for (size_t step = 0; parts.size() > 1; ++step)
        {
            if (tree.size() <= step)
            {
                const auto [i, j] = greedyJoin(parts);
                tree.push_back({parts[i].relations, parts[j].relations});
            }
            const auto [i, j] = recordedJoin(parts, tree[step]);
            auto [joined, join_cost] = join(parts[i], parts[j]);
            outcome.cost += join_cost;
            const bool is_root = parts.size() == 2;
            std::vector<int> due;
            for (const Tagged * input : {&parts[i], &parts[j]})
            {
                for (const auto & [predicate, lift] : input->waiting)
                {
                    if (lift == 1 || is_root)
                        due.push_back(predicate);
                    else
                        joined.waiting.push_back({predicate, lift - 1});
                }
            }
            admit(joined, newlyAvailable(joined.relations, parts[i].relations, parts[j].relations) & filters, plan, due);
            if (is_root)
            {
                for (const auto & [predicate, lift] : joined.waiting)
                    due.push_back(predicate);
                joined.waiting.clear();
            }
            outcome.cost += applyAt(joined, relation_count + static_cast<int>(step), std::move(due), plan, outcome);
            parts.erase(parts.begin() + static_cast<std::ptrdiff_t>(j));
            parts[i] = std::move(joined);
        }
        for (const Slice & slice : parts.front().slices)
        {
            if (slice.residual.isTrue())
            {
                outcome.cost += (costs.output + costs.output_value * query.projectedCount()) * slice.rows;
            }
        }
        return outcome;
    }

    Plan uniformPlan(int lift) const { return {std::vector<int>(query.predicateCount(), lift), {}}; }

    static void moveToFront(std::vector<int> & sequence, int predicate)
    {
        sequence.erase(std::find(sequence.begin(), sequence.end(), predicate));
        sequence.insert(sequence.begin(), predicate);
    }

    static bool canPullUp(const Outcome & outcome, int filter)
    {
        return outcome.node_of[filter] != outcome.root || outcome.chains[outcome.root].back() != filter;
    }

    static void pullUp(Plan & plan, const Outcome & outcome, int filter)
    {
        const std::vector<int> & chain = outcome.chains[outcome.node_of[filter]];
        const auto at = std::find(chain.begin(), chain.end(), filter);
        if (at + 1 != chain.end())
        {
            std::iter_swap(
                std::find(plan.sequence.begin(), plan.sequence.end(), filter),
                std::find(plan.sequence.begin(), plan.sequence.end(), *(at + 1)));
            return;
        }
        ++plan.lift[filter];
        moveToFront(plan.sequence, filter);
    }

    double pushdown() const
    {
        JoinTree tree;
        return evaluate(uniformPlan(0), tree).cost;
    }

    double pullup() const
    {
        JoinTree tree;
        Plan best = uniformPlan(0);
        Outcome best_outcome = evaluate(best, tree);
        for (const std::vector<int> & chain : best_outcome.chains)
        {
            best.sequence.insert(best.sequence.end(), chain.begin(), chain.end());
        }
        const std::vector<int> order = benefitingOrder(tagged_filters);
        for (auto filter = order.rbegin(); filter != order.rend(); ++filter)
        {
            Plan plan = best;
            Outcome outcome = best_outcome;
            while (canPullUp(outcome, *filter))
            {
                pullUp(plan, outcome, *filter);
                outcome = evaluate(plan, tree);
                if (outcome.cost < best_outcome.cost)
                {
                    best = plan;
                    best_outcome = outcome;
                }
            }
        }
        return best_outcome.cost;
    }

    double iterpush() const
    {
        JoinTree tree;
        Plan best = uniformPlan(at_root);
        const Outcome base = evaluate(best, tree);
        best.sequence = base.chains[base.root];
        double best_cost = base.cost;
        for (int filter : base.chains[base.root])
        {
            Plan plan = best;
            plan.lift[filter] = 0;
            plan.sequence.erase(std::find(plan.sequence.begin(), plan.sequence.end(), filter));
            if (const double cost = evaluate(plan, tree).cost; cost < best_cost)
            {
                best = std::move(plan);
                best_cost = cost;
            }
        }
        return best_cost;
    }

    double pushconj() const
    {
        Plan plan = uniformPlan(at_root);
        std::vector<std::pair<double, std::vector<int>>> remaining;
        for (const Formula & conjunct : baseline_detail::conjunctsOf(query.condition))
        {
            const PredicateSet predicates = baseline_detail::predicatesOf(conjunct) & ~constraints;
            if (predicates == 0)
                continue;
            if (std::popcount(baseline_detail::relationsOf(query, predicates)) == 1)
            {
                for (int predicate : members(predicates))
                    plan.lift[predicate] = 0;
                continue;
            }
            std::vector<int> inner;
            for (int predicate : members(predicates))
                inner.push_back(predicate);
            remaining.push_back({baseline_detail::probabilityOf(query, conjunct), benefitingOrder(inner)});
        }
        std::stable_sort(remaining.begin(), remaining.end(), [](const auto & a, const auto & b) { return a.first < b.first; });
        for (const auto & [probability, inner] : remaining)
        {
            plan.sequence.insert(plan.sequence.end(), inner.begin(), inner.end());
        }
        JoinTree tree;
        return evaluate(plan, tree).cost;
    }

    const Query & query;
    Costs costs;
    BooleanExpression expression;
    PredicateSet constraints = 0;
    MapSet columns = 0;
    std::vector<int> tagged_filters;
    std::vector<int> parents;
    std::vector<TreeNode> tree_nodes;
};

template <typename Costs = CostModel>
class DuckDBRules
{
public:
    explicit DuckDBRules(const Query & query_, Costs costs_ = {})
        : query(query_)
        , costs(costs_)
    {
    }

    double optimize()
    {
        place(withJoinDependentFilters(baseline_detail::conjunctsOf(query.condition)));
        double cost = 0.0;
        const Stream result = planPrefix(query.relationCount() - 1, cost);
        return cost + (costs.output + costs.output_value * query.projectedCount()) * totalRows(result);
    }

private:
    static constexpr int approximate_threshold = 12;
    using UnitSet = RelationSet;
    using UnitSets = std::vector<UnitSet>;

    enum class NodeKind
    {
        CrossProduct,
        ComparisonJoin,
        AnyJoin
    };

    struct Conjunct
    {
        Formula expression;
        RelationSet relations;
        bool comparison;
    };

    struct Stream
    {
        RelationSet relations = 0;
        std::vector<std::pair<Assignment, double>> rows;
    };

    struct Plan
    {
        double cardinality = 0.0;
        double cost = 0.0;
        UnitSet left = 0;
        UnitSet right = 0;
    };

    struct Problem
    {
        std::vector<Stream> units;
        std::vector<int> edges;
        std::vector<const Conjunct *> filters;
        std::vector<std::pair<int, int>> cross_products;
        std::vector<int> component;
        bool cross_products_active = false;
        std::unordered_map<UnitSet, Plan> plans;
        std::unordered_map<UnitSet, double> cardinalities;
    };

    struct Statistics
    {
        double cost;
        double probability;
    };

    RelationSet relationsOf(const Formula & formula) const
    {
        return baseline_detail::relationsOf(query, baseline_detail::predicatesOf(formula));
    }

    void singleTableConjuncts(const Formula & formula, std::unordered_map<RelationSet, Formulas> & found) const
    {
        if (formula.getKind() == Formula::Kind::And)
        {
            for (const Formula & operand : formula.getOperands())
                singleTableConjuncts(operand, found);
        }
        else if (const RelationSet relations = relationsOf(formula); std::popcount(relations) == 1)
        {
            found[relations].push_back(formula);
        }
    }

    Formulas withJoinDependentFilters(Formulas conjuncts) const
    {
        const size_t original = conjuncts.size();
        for (size_t c = 0; c < original; ++c)
        {
            if (conjuncts[c].getKind() != Formula::Kind::Or)
                continue;
            FormulaPointers children;
            baseline_detail::collectOperands(conjuncts[c], Formula::Kind::Or, children);
            const bool eligible = std::any_of(
                children.begin(),
                children.end(),
                [&](const Formula * child) { return child->getKind() == Formula::Kind::And && std::popcount(relationsOf(*child)) > 1; });
            if (!eligible)
                continue;
            std::vector<std::unordered_map<RelationSet, Formulas>> per_child(children.size());
            for (size_t i = 0; i < children.size(); ++i)
                singleTableConjuncts(*children[i], per_child[i]);
            for (int relation = 0; relation < query.relationCount(); ++relation)
            {
                Formulas alternatives;
                for (const auto & found : per_child)
                {
                    const auto entry = found.find(relationBit(relation));
                    if (entry == found.end())
                        break;
                    alternatives.push_back(entry->second.size() == 1 ? entry->second.front() : Formula::allOf(entry->second));
                }
                if (alternatives.size() == children.size())
                    conjuncts.push_back(Formula::anyOf(std::move(alternatives)));
            }
        }
        return conjuncts;
    }

    void place(const Formulas & conjuncts)
    {
        at_scan.assign(query.relationCount(), {});
        at_node.assign(query.relationCount(), {});
        std::vector<int> occurrences(query.predicateCount(), 0);
        for (const Formula & conjunct : conjuncts)
        {
            MapSet columns = 0;
            for (int predicate : members(baseline_detail::predicatesOf(conjunct)))
            {
                ++occurrences[predicate];
                columns |= query.predicates[predicate].maps;
            }
            const RelationSet relations = relationsOf(conjunct);
            reads.push_back({relations, query.columnsOf(columns)});
            const bool comparison
                = conjunct.getKind() == Formula::Kind::Predicate && query.predicates[conjunct.getPredicateIndex()].isJoin();
            if (std::popcount(relations) == 1)
                at_scan[lowestMember(relations)].push_back({conjunct, relations, false});
            else
                at_node[std::bit_width(relations) - 1].push_back({conjunct, relations, comparison});
        }
        for (int predicate = 0; predicate < query.predicateCount(); ++predicate)
        {
            if (occurrences[predicate] > 1)
                shared |= predicateBit(predicate);
        }
    }

    NodeKind kindOf(int node) const
    {
        if (at_node[node].empty())
            return NodeKind::CrossProduct;
        const bool comparison
            = std::any_of(at_node[node].begin(), at_node[node].end(), [](const Conjunct & conjunct) { return conjunct.comparison; });
        return comparison ? NodeKind::ComparisonJoin : NodeKind::AnyJoin;
    }

    static double rank(const Statistics & statistics, bool conjunction)
    {
        const double decisive = conjunction ? 1.0 - statistics.probability : statistics.probability;
        return decisive > 0.0 ? statistics.cost / decisive : std::numeric_limits<double>::infinity();
    }

    Statistics statistics(const Formula & formula, const Assignment * fixed) const
    {
        if (formula.getKind() == Formula::Kind::Predicate)
        {
            const int predicate = formula.getPredicateIndex();
            const Predicate & evaluated = query.predicates[predicate];
            const double cost = query.expressionCost(evaluated);
            if (fixed != nullptr && (fixed->assigned & predicateBit(predicate)) != 0)
            {
                return {cost, (fixed->satisfied & predicateBit(predicate)) != 0 ? 1.0 : 0.0};
            }
            return {cost, evaluated.selectivity};
        }
        FormulaPointers operands;
        baseline_detail::collectOperands(formula, formula.getKind(), operands);
        return sequence(operands, formula.getKind() == Formula::Kind::And, fixed);
    }

    Statistics sequence(const FormulaPointers & operands, bool conjunction, const Assignment * fixed) const
    {
        std::vector<std::pair<double, const Formula *>> ranked;
        for (const Formula * operand : operands)
            ranked.push_back({rank(statistics(*operand, nullptr), conjunction), operand});
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto & a, const auto & b) { return a.first < b.first; });
        double cost = 0.0;
        double reaching = 1.0;
        for (const auto & [ignored, operand] : ranked)
        {
            const Statistics child = statistics(*operand, fixed);
            cost += reaching * child.cost;
            reaching *= conjunction ? child.probability : 1.0 - child.probability;
        }
        return {cost, conjunction ? reaching : 1.0 - reaching};
    }

    double filter(Stream & stream, const FormulaPointers & due) const
    {
        if (due.empty())
            return 0.0;
        double cost = 0.0;
        for (auto & [assignment, rows] : stream.rows)
        {
            const Statistics evaluated = sequence(due, true, &assignment);
            cost += rows * evaluated.cost;
            rows *= evaluated.probability;
        }
        return cost;
    }

    static double totalRows(const Stream & stream)
    {
        double rows = 0.0;
        for (const auto & entry : stream.rows)
            rows += entry.second;
        return rows;
    }

    PredicateSet equalitiesWithin(RelationSet relations) const
    {
        PredicateSet within = 0;
        for (int predicate : members(query.equalities))
        {
            if (isSubset(query.predicates[predicate].relations, relations))
                within |= predicateBit(predicate);
        }
        return within;
    }

    static Stream product(const Stream & left, const Stream & right, double selectivity)
    {
        Stream joined{static_cast<RelationSet>(left.relations | right.relations), {}};
        for (const auto & [left_assignment, left_rows] : left.rows)
        {
            for (const auto & [right_assignment, right_rows] : right.rows)
            {
                const Assignment combined{
                    left_assignment.assigned | right_assignment.assigned, left_assignment.satisfied | right_assignment.satisfied};
                joined.rows.push_back({combined, left_rows * right_rows * selectivity});
            }
        }
        return joined;
    }

    int width(RelationSet side, RelationSet inside) const
    {
        auto [known, inserted] = read_outside.try_emplace(inside, 0);
        if (inserted)
        {
            for (const auto & [relations, columns] : reads)
            {
                if (!isSubset(relations, inside))
                    known->second |= columns;
            }
        }
        return std::popcount(query.mapsOn(known->second, side)) + std::popcount(static_cast<RelationSet>(query.projection() & side));
    }

    double payload(
        RelationSet left, RelationSet right, double left_rows, double right_rows, double copies, double store, bool after_condition) const
    {
        const auto building = [&](RelationSet stored, RelationSet streamed, double rows)
        {
            const RelationSet copied = after_condition ? static_cast<RelationSet>(left | right) : 0;
            return store * rows * width(stored, stored)
                + copies * (costs.gather * width(stored, copied | stored) + costs.probe_value * width(streamed, copied | streamed));
        };
        if (!costs.tied(left_rows, right_rows))
        {
            return left_rows < right_rows ? building(left, right, left_rows) : building(right, left, right_rows);
        }
        return std::min(building(left, right, left_rows), building(right, left, right_rows));
    }

    Stream scan(int relation, double & cost) const
    {
        cost += costs.scan_read * query.relations[relation].cardinality * width(relationBit(relation), 0);
        Stream stream{relationBit(relation), {{Assignment{}, query.relations[relation].cardinality}}};
        for (int predicate : members(shared))
        {
            if (query.predicates[predicate].relations != relationBit(relation))
                continue;
            const double selectivity = query.predicates[predicate].selectivity;
            std::vector<std::pair<Assignment, double>> split;
            for (const auto & [assignment, rows] : stream.rows)
            {
                split.push_back({assignment.with(predicate, true), rows * selectivity});
                split.push_back({assignment.with(predicate, false), rows * (1.0 - selectivity)});
            }
            stream.rows = std::move(split);
        }
        FormulaPointers due;
        for (const Conjunct & conjunct : at_scan[relation])
            due.push_back(&conjunct.expression);
        cost += filter(stream, due);
        return stream;
    }

    Stream anyJoin(const Stream & left, const Stream & right, int node, double & cost) const
    {
        Stream joined = product(left, right, 1.0);
        cost += costs.nestedLoop(totalRows(left), totalRows(right), 0.0);
        FormulaPointers condition;
        for (const Conjunct & conjunct : at_node[node])
            condition.push_back(&conjunct.expression);
        cost += filter(joined, condition);
        cost += payload(
            left.relations, right.relations, totalRows(left), totalRows(right), totalRows(joined), costs.materialize_value, true);
        return joined;
    }

    Stream planPrefix(int last, double & cost) const
    {
        if (last == 0)
            return scan(0, cost);
        int any = last;
        while (any >= 1 && kindOf(any) != NodeKind::AnyJoin)
            --any;
        Problem problem;
        int first = 1;
        if (any >= 1)
        {
            const Stream left = planPrefix(any - 1, cost);
            problem.units.push_back(anyJoin(left, scan(any, cost), any, cost));
            first = any + 1;
        }
        else
        {
            problem.units.push_back(scan(0, cost));
        }
        for (int node = first; node <= last; ++node)
        {
            problem.units.push_back(scan(node, cost));
            for (const Conjunct & conjunct : at_node[node])
            {
                if (conjunct.comparison)
                    problem.edges.push_back(conjunct.expression.getPredicateIndex());
                else
                    problem.filters.push_back(&conjunct);
            }
            if (kindOf(node) == NodeKind::CrossProduct)
            {
                const int right = node - first + 1;
                for (int left = 0; left < right; ++left)
                    problem.cross_products.push_back({left, right});
            }
        }
        return solve(problem, cost);
    }

    UnitSet unitsOf(const Problem & problem, RelationSet relations) const
    {
        UnitSet units = 0;
        for (size_t unit = 0; unit < problem.units.size(); ++unit)
        {
            if ((problem.units[unit].relations & relations) != 0)
                units |= UnitSet{1} << unit;
        }
        return units;
    }

    void findComponents(Problem & problem) const
    {
        problem.component.resize(problem.units.size());
        for (size_t unit = 0; unit < problem.units.size(); ++unit)
            problem.component[unit] = static_cast<int>(unit);
        for (bool changed = true; changed;)
        {
            changed = false;
            for (int predicate : problem.edges)
            {
                const UnitSet units = unitsOf(problem, query.predicates[predicate].relations);
                int smallest = std::numeric_limits<int>::max();
                for (int unit : members(units))
                    smallest = std::min(smallest, problem.component[unit]);
                for (int unit : members(units))
                {
                    if (problem.component[unit] != smallest)
                    {
                        problem.component[unit] = smallest;
                        changed = true;
                    }
                }
            }
        }
        std::erase_if(
            problem.cross_products,
            [&](const std::pair<int, int> & pair) { return problem.component[pair.first] == problem.component[pair.second]; });
    }

    bool connected(const Problem & problem, UnitSet left, UnitSet right) const
    {
        for (int predicate : problem.edges)
        {
            const UnitSet units = unitsOf(problem, query.predicates[predicate].relations);
            if ((units & left) != 0 && (units & right) != 0)
                return true;
        }
        if (!problem.cross_products_active)
            return false;
        for (const auto & [a, b] : problem.cross_products)
        {
            const UnitSet pair = (UnitSet{1} << a) | (UnitSet{1} << b);
            if ((pair & left) != 0 && (pair & right) != 0 && (pair & ~(left | right)) == 0)
                return true;
        }
        return false;
    }

    Stream joinedStream(const Problem & problem, UnitSet units) const
    {
        Stream stream{0, {{Assignment{}, 1.0}}};
        PredicateSet held = 0;
        for (int unit : members(units))
        {
            stream = product(stream, problem.units[unit], 1.0);
            held |= equalitiesWithin(problem.units[unit].relations);
        }
        for (int predicate : problem.edges)
        {
            if (isSubset(query.predicates[predicate].relations, stream.relations))
            {
                const double selectivity = selectivityGiven(query, predicate, held);
                held |= predicateBit(predicate);
                for (auto & entry : stream.rows)
                    entry.second *= selectivity;
            }
        }
        FormulaPointers due;
        for (const Conjunct * conjunct : problem.filters)
        {
            if (isSubset(conjunct->relations, stream.relations))
                due.push_back(&conjunct->expression);
        }
        for (auto & [assignment, rows] : stream.rows)
            rows *= sequence(due, true, &assignment).probability;
        return stream;
    }

    double cardinality(Problem & problem, UnitSet units) const
    {
        const auto cached = problem.cardinalities.find(units);
        if (cached != problem.cardinalities.end())
            return cached->second;
        const double rows = totalRows(joinedStream(problem, units));
        problem.cardinalities.emplace(units, rows);
        return rows;
    }

    UnitSet neighbors(const Problem & problem, UnitSet node, UnitSet exclusion) const
    {
        UnitSet found = 0;
        for (size_t unit = 0; unit < problem.units.size(); ++unit)
        {
            const UnitSet candidate = UnitSet{1} << unit;
            if ((candidate & (exclusion | node)) == 0 && connected(problem, node, candidate))
                found |= candidate;
        }
        return found;
    }

    static UnitSets neighborSubsets(UnitSet neighbors)
    {
        UnitSets subsets;
        UnitSets added;
        for (int unit : members(neighbors))
            added.push_back(UnitSet{1} << unit);
        subsets = added;
        while (!added.empty())
        {
            UnitSets larger;
            for (UnitSet set : added)
            {
                const int highest = std::bit_width(set) - 1;
                for (int unit : members(neighbors))
                {
                    if (unit > highest)
                        larger.push_back(set | (UnitSet{1} << unit));
                }
            }
            subsets.insert(subsets.end(), larger.begin(), larger.end());
            added = std::move(larger);
        }
        return subsets;
    }

    void emitPair(Problem & problem, UnitSet left, UnitSet right) const
    {
        const Plan & left_plan = problem.plans.at(left);
        const Plan & right_plan = problem.plans.at(right);
        const UnitSet set = left | right;
        const double rows = cardinality(problem, set);
        const Plan candidate{rows, rows + left_plan.cost + right_plan.cost, left, right};
        const auto existing = problem.plans.find(set);
        if (existing == problem.plans.end() || candidate.cost < existing->second.cost)
        {
            problem.plans[set] = candidate;
        }
        else if (candidate.cost == existing->second.cost && right_plan.cardinality > problem.plans.at(existing->second.right).cardinality)
        {
            problem.plans[set] = candidate;
        }
    }

    void emitCSG(Problem & problem, UnitSet node) const
    {
        if (std::popcount(node) == static_cast<int>(problem.units.size()))
            return;
        const UnitSet exclusion = node | ((UnitSet{1} << lowestMember(node)) - 1);
        const UnitSet found = neighbors(problem, node, exclusion);
        if (found == 0)
            return;
        UnitSet excluded = exclusion | found;
        std::vector<int> descending;
        for (int unit : members(found))
            descending.insert(descending.begin(), unit);
        for (int unit : descending)
        {
            const UnitSet neighbor = UnitSet{1} << unit;
            if (connected(problem, node, neighbor))
                emitPair(problem, node, neighbor);
            enumerateCMP(problem, node, neighbor, excluded);
            excluded &= ~neighbor;
        }
    }

    void enumerateCMP(Problem & problem, UnitSet left, UnitSet right, UnitSet exclusion) const
    {
        const UnitSet found = neighbors(problem, right, exclusion);
        if (found == 0)
            return;
        UnitSets unions;
        for (UnitSet subset : neighborSubsets(found))
        {
            const UnitSet combined = right | subset;
            if (problem.plans.count(combined) != 0 && connected(problem, left, combined))
                emitPair(problem, left, combined);
            unions.push_back(combined);
        }
        for (UnitSet combined : unions)
            enumerateCMP(problem, left, combined, exclusion | found);
    }

    void enumerateCSG(Problem & problem, UnitSet node, UnitSet exclusion) const
    {
        const UnitSet found = neighbors(problem, node, exclusion);
        if (found == 0)
            return;
        UnitSets unions;
        for (UnitSet subset : neighborSubsets(found))
        {
            const UnitSet combined = node | subset;
            if (problem.plans.count(combined) != 0)
                emitCSG(problem, combined);
            unions.push_back(combined);
        }
        for (UnitSet combined : unions)
            enumerateCSG(problem, combined, exclusion | found);
    }

    void solveExactly(Problem & problem) const
    {
        for (int unit = static_cast<int>(problem.units.size()) - 1; unit >= 0; --unit)
        {
            emitCSG(problem, UnitSet{1} << unit);
            enumerateCSG(problem, UnitSet{1} << unit, (UnitSet{1} << (unit + 1)) - 1);
        }
    }

    void solveGreedily(Problem & problem) const
    {
        UnitSets parts;
        for (size_t unit = 0; unit < problem.units.size(); ++unit)
            parts.push_back(UnitSet{1} << unit);
        while (parts.size() > 1)
        {
            bool found = false;
            double best_cost = 0.0;
            size_t best_i = 0;
            size_t best_j = 0;
            for (size_t i = 0; i < parts.size(); ++i)
            {
                for (size_t j = i + 1; j < parts.size(); ++j)
                {
                    if (!connected(problem, parts[i], parts[j]))
                        continue;
                    emitPair(problem, parts[i], parts[j]);
                    const double cost = problem.plans.at(parts[i] | parts[j]).cost;
                    if (!found || cost < best_cost)
                    {
                        found = true;
                        best_cost = cost;
                        best_i = i;
                        best_j = j;
                    }
                }
            }
            if (!found)
            {
                if (problem.cross_products_active)
                    throw std::logic_error("Greedy join ordering found no connected pair");
                problem.cross_products_active = true;
                continue;
            }
            parts[best_i] |= parts[best_j];
            parts.erase(parts.begin() + static_cast<std::ptrdiff_t>(best_j));
        }
    }

    Stream solve(Problem & problem, double & cost) const
    {
        findComponents(problem);
        for (size_t unit = 0; unit < problem.units.size(); ++unit)
        {
            problem.plans[UnitSet{1} << unit] = {totalRows(problem.units[unit]), 0.0, 0, 0};
        }
        const auto all = static_cast<UnitSet>((UInt64{1} << problem.units.size()) - 1);
        if (problem.units.size() >= approximate_threshold)
        {
            solveGreedily(problem);
        }
        else
        {
            solveExactly(problem);
            if (problem.plans.count(all) == 0 && !problem.cross_products.empty())
            {
                problem.cross_products_active = true;
                solveExactly(problem);
            }
            if (problem.plans.count(all) == 0)
                solveGreedily(problem);
        }
        return build(problem, all, cost);
    }

    Stream build(const Problem & problem, UnitSet units, double & cost) const
    {
        const Plan & plan = problem.plans.at(units);
        if (plan.left == 0)
            return problem.units[lowestMember(units)];
        const Stream left = build(problem, plan.left, cost);
        const Stream right = build(problem, plan.right, cost);
        const auto relations = static_cast<RelationSet>(left.relations | right.relations);
        std::vector<int> keys;
        for (int predicate : problem.edges)
        {
            const RelationSet own = query.predicates[predicate].relations;
            if ((own & left.relations) != 0 && (own & right.relations) != 0)
                keys.push_back(predicate);
        }
        FormulaPointers due;
        for (const Conjunct * conjunct : problem.filters)
        {
            const RelationSet own = conjunct->relations;
            if (isSubset(own, relations) && !isSubset(own, left.relations) && !isSubset(own, right.relations))
            {
                due.push_back(&conjunct->expression);
            }
        }
        const double left_rows = totalRows(left);
        const double right_rows = totalRows(right);
        if (keys.empty())
        {
            Stream joined = product(left, right, 1.0);
            cost += costs.nestedLoop(left_rows, right_rows, 0.0)
                + payload(left.relations, right.relations, left_rows, right_rows, left_rows * right_rows, costs.materialize_value, false)
                + filter(joined, due);
            return joined;
        }
        /// One hash join on all equality conditions; the other conjuncts filter the matches. CSE covers no join.
        double selectivity = 1.0;
        double comparisons = 0.0;
        double key_maps = 0.0;
        PredicateSet held = equalitiesWithin(left.relations) | equalitiesWithin(right.relations);
        for (const int key : keys)
        {
            const Predicate & predicate = query.predicates[key];
            selectivity *= selectivityGiven(query, key, held);
            held |= predicateBit(key);
            comparisons += predicate.evaluation_cost;
            key_maps += left_rows * query.mapCost(query.mapsOn(predicate.maps, left.relations))
                + right_rows * query.mapCost(query.mapsOn(predicate.maps, right.relations));
        }
        Stream joined = product(left, right, selectivity);
        cost += costs.hashJoin(left_rows, right_rows, left_rows * right_rows * selectivity, comparisons, static_cast<int>(keys.size()))
            + key_maps
            + payload(
                    left.relations, right.relations, left_rows, right_rows, left_rows * right_rows * selectivity, costs.build_value, false)
            + filter(joined, due);
        return joined;
    }

    const Query & query;
    Costs costs;
    std::vector<std::vector<Conjunct>> at_scan;
    std::vector<std::vector<Conjunct>> at_node;
    PredicateSet shared = 0;
    std::vector<std::pair<RelationSet, MapSet>> reads;
    mutable std::unordered_map<RelationSet, MapSet> read_outside;
};

}
