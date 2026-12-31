#pragma once

#include <algorithm>
#include <bit>
#include <limits>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include <tdbypass/CostModel.h>
#include <tdbypass/Expression.h>
#include <tdbypass/Query.h>
#include <tdbypass/RDBMS.h>
#include <tdbypass/TaggedAndDuckDB.h>

namespace tdbypass
{

/// Enumerates left-deep trees depth-first from the smallest filtered table and aborts at the best cost so far [US patent 6,377,943].
template <typename Costs = CostModel>
class OracleBlockPlanner : public ConjunctivePlanner<Costs>
{
    using Base = ConjunctivePlanner<Costs>;
    using typename Base::Entry;
    using typename Base::Node;
    using typename Base::Stream;

public:
    /// _optimizer_max_permutations and _optimizer_search_limit.
    static constexpr int max_permutations = 2000;
    static constexpr int search_limit = 5;

    OracleBlockPlanner(const Query & query_, Formulas conjuncts_, Costs costs = {}, Formulas excluded = {})
        : Base(query_, std::move(conjuncts_), QualOrder::ConjunctRank, costs, std::move(excluded))
    {
        this->reevaluates_keys = false;
    }

    double optimize()
    {
        const int count = this->query.relationCount();
        std::vector<double> filtered_rows(count);
        initial.resize(count);
        std::iota(initial.begin(), initial.end(), 0);
        for (int relation = 0; relation < count; ++relation)
        {
            Entry entry;
            entry.stream = this->scan(relation, entry.node.cost);
            entry.cost = entry.node.cost;
            filtered_rows[relation] = this->total(entry.stream);
            this->plans.emplace(relationBit(relation), std::move(entry));
        }
        std::stable_sort(initial.begin(), initial.end(), [&](int a, int b) { return filtered_rows[a] < filtered_rows[b]; });
        for (int first = 0; first < count; ++first)
        {
            allowed = std::max(permutations + 1, max_permutations - (count - 1 - first));
            order.assign(1, initial[first]);
            extend(relationBit(initial[first]), this->plans.at(relationBit(initial[first])).cost);
        }
        RelationSet joined = relationBit(best_order.front());
        for (int position = 1; position < count; ++position)
        {
            const RelationSet next = relationBit(best_order[position]);
            Stream ignored;
            this->plans.at(joined | next).node = this->joinNode(joined, next, ignored);
            joined |= next;
        }
        this->total_rows = this->total(this->plans.at(this->all).stream);
        return best;
    }

private:
    void extend(RelationSet joined, double cost)
    {
        if (cost > best || joined == this->all)
        {
            ++permutations;
            if (cost < best)
            {
                best = cost;
                best_order = order;
            }
            return;
        }
        std::vector<int> next;
        for (const int relation : initial)
        {
            if ((joined & relationBit(relation)) == 0 && joinable(joined, relation))
                next.push_back(relation);
        }
        if (next.empty() || this->query.relationCount() <= search_limit)
        {
            next.clear();
            for (const int relation : initial)
            {
                if ((joined & relationBit(relation)) == 0)
                    next.push_back(relation);
            }
        }
        for (const int relation : next)
        {
            if (permutations >= allowed)
                return;
            order.push_back(relation);
            extend(joined | relationBit(relation), cost + step(joined, relation));
            order.pop_back();
        }
    }

    bool joinable(RelationSet joined, int relation) const
    {
        return std::any_of(
            this->conjuncts.begin(),
            this->conjuncts.end(),
            [&](const auto & conjunct)
            { return !conjunct.negated && (conjunct.relations & joined) != 0 && (conjunct.relations & relationBit(relation)) != 0; });
    }

    double step(RelationSet joined, int relation)
    {
        std::vector<double> & known = steps[joined];
        if (known.empty())
            known.assign(this->query.relationCount(), -1.0);
        if (known[relation] < 0.0)
        {
            const RelationSet next = relationBit(relation);
            Stream stream;
            const double cost = this->plans.at(next).cost + this->joinNode(joined, next, stream).cost;
            const auto [position, inserted] = this->plans.try_emplace(joined | next);
            if (inserted)
            {
                this->forget(stream, joined | next);
                position->second.stream = std::move(stream);
            }
            known[relation] = cost;
        }
        return known[relation];
    }

    std::vector<int> initial;
    std::vector<int> order;
    std::vector<int> best_order;
    double best = std::numeric_limits<double>::infinity();
    int permutations = 0;
    int allowed = 0;
    std::unordered_map<RelationSet, std::vector<double>> steps;
};

namespace oracle_detail
{

/// Only for disjunctions of conjunctions of predicates and ORs of predicates (Oracle8i, Designing and Tuning for Performance, Ch. 4).
inline Formula eliminateCommonSubexpressions(const Formula & condition)
{
    const auto simple = [](const Formula & formula) { return formula.getKind() == Formula::Kind::Predicate; };
    const auto simple_or = [&](const Formula & formula)
    {
        return simple(formula)
            || (formula.getKind() == Formula::Kind::Or && std::all_of(formula.getOperands().begin(), formula.getOperands().end(), simple));
    };
    if (condition.getKind() != Formula::Kind::Or)
        return condition;
    for (const Formula & branch : condition.getOperands())
    {
        if (simple(branch))
            continue;
        if (branch.getKind() != Formula::Kind::And)
            return condition;
        if (!std::all_of(branch.getOperands().begin(), branch.getOperands().end(), simple_or))
            return condition;
    }
    return rdbms_detail::processDuplicateORs(condition.getOperands());
}

inline Formula conjunction(PredicateSet term)
{
    Formulas predicates;
    for (const int predicate : members(term))
        predicates.push_back(Formula::predicate(predicate));
    return rdbms_detail::combined(Formula::Kind::And, std::move(predicates));
}

}

/// The cheapest of the query as written, its OR expansion and the union-all duplicator [Ahmed et al., PVLDB 17(12), 2024, Sec. 4].
template <typename Costs = CostModel>
class OracleRules
{
public:
    static constexpr size_t max_terms = 4096;

    using Terms = PredicateSets;
    /// The DNF terms of each UNION ALL branch.
    using State = std::vector<std::vector<size_t>>;

    struct Block
    {
        Formulas conjuncts;
        Formulas excluded;
    };

    struct RewrittenQuery
    {
        Query query;
        Formulas conjuncts;
    };

    /// A conjunct p(T1) OR T1.y = T2.y next to a join predicate between T1 and T2.
    struct Duplication
    {
        size_t conjunct = 0;
        Formula filter;
        int join = 0;
        int filtered = 0;
        int duplicated = 0;
    };

    using Duplications = std::vector<Duplication>;

    explicit OracleRules(const Query & query_, Costs costs_ = {})
        : query(query_)
        , costs(costs_)
        , conjuncts(baseline_detail::conjunctsOf(oracle_detail::eliminateCommonSubexpressions(query_.condition)))
    {
    }

    double optimize() const
    {
        const double output = costs.output + costs.output_value * query.projectedCount();
        double rows = conditionProbability(query);
        for (const Relation & relation : query.relations)
            rows *= relation.cardinality;
        const double written = asWritten();
        return std::min({written, duplicated(written), expanded(written)}) + output * rows;
    }

    double asWritten() const { return OracleBlockPlanner<Costs>(query, conjuncts, costs).optimize(); }

    std::optional<Terms> terms() const { return rdbms_detail::normalForm(query.condition, Formula::Kind::Or, max_terms); }

    static State fullyExpanded(size_t terms)
    {
        State state;
        for (size_t term = 0; term < terms; ++term)
            state.push_back({term});
        return state;
    }

    /// The full expansion, or for 3 or 4 terms a linear search [US patent 9,870,390]; infinity if it is not cheaper than `written`.
    double expanded(double written, State * chosen = nullptr) const
    {
        constexpr double none = std::numeric_limits<double>::infinity();
        const std::optional<Terms> found = terms();
        if (!found || found->size() < 2)
            return none;
        const size_t count = found->size();
        const double full = expansionCost(*found, fullyExpanded(count), written);
        double best = std::min(written, full);
        State state = fullyExpanded(count);
        if (full >= written)
        {
            state.assign(1, {});
            for (size_t term = 0; term < count; ++term)
                state[0].push_back(term);
        }
        const auto consider = [&](State next)
        {
            const double cost = expansionCost(*found, next, best);
            if (cost >= best)
                return;
            best = cost;
            state = std::move(next);
        };
        if (count == 3 || count == 4)
        {
            if (full < written)
            {
                for (size_t term = count - 1; term-- > 0;)
                    consider(fused(state, term));
            }
            else
            {
                for (size_t term = 0; term < count && state.back().size() > 1; ++term)
                    consider(splitOff(state, term));
            }
        }
        if (best >= written)
            return none;
        if (chosen != nullptr)
            *chosen = state;
        return best;
    }

    double expansionCost(const Terms & terms, const State & state, double limit = std::numeric_limits<double>::infinity()) const
    {
        double cost = 0.0;
        for (size_t branch = 0; branch < state.size(); ++branch)
        {
            const Block planned = block(terms, state, branch);
            cost += OracleBlockPlanner<Costs>(query, planned.conjuncts, costs, planned.excluded).optimize();
            if (cost >= limit)
                return std::numeric_limits<double>::infinity();
        }
        return cost;
    }

    /// A branch excludes the rows of the earlier ones by LNNVL(term).
    Block block(const Terms & terms, const State & state, size_t branch) const
    {
        Formulas own;
        for (const size_t term : state[branch])
            own.push_back(oracle_detail::conjunction(terms[term]));
        const Formula condition = rdbms_detail::combined(Formula::Kind::Or, std::move(own));
        Block result{baseline_detail::conjunctsOf(oracle_detail::eliminateCommonSubexpressions(condition)), {}};
        for (size_t earlier = 0; earlier < branch; ++earlier)
        {
            for (const size_t term : state[earlier])
                result.excluded.push_back(oracle_detail::conjunction(terms[term]));
        }
        return result;
    }

    static State fused(State state, size_t term)
    {
        for (size_t branch = 0; branch + 1 < state.size(); ++branch)
        {
            if (std::find(state[branch].begin(), state[branch].end(), term) == state[branch].end())
                continue;
            state[branch].insert(state[branch].end(), state[branch + 1].begin(), state[branch + 1].end());
            state.erase(state.begin() + static_cast<std::ptrdiff_t>(branch) + 1);
            break;
        }
        return state;
    }

    static State splitOff(State state, size_t term)
    {
        std::erase(state.back(), term);
        state.insert(state.end() - 1, {term});
        return state;
    }

    Duplications duplications() const
    {
        Duplications found;
        for (size_t c = 0; c < conjuncts.size(); ++c)
        {
            if (conjuncts[c].getKind() != Formula::Kind::Or)
                continue;
            int join = -1;
            int joins = 0;
            Formulas filters;
            for (const Formula & arm : rdbms_detail::flattened(Formula::Kind::Or, conjuncts[c].getOperands()))
            {
                if (arm.getKind() == Formula::Kind::Predicate && query.predicates[arm.getPredicateIndex()].isJoin())
                {
                    join = arm.getPredicateIndex();
                    ++joins;
                }
                else
                {
                    filters.push_back(arm);
                }
            }
            if (joins != 1 || filters.empty())
                continue;
            Formula filter = rdbms_detail::combined(Formula::Kind::Or, std::move(filters));
            const RelationSet pair = query.predicates[join].relations;
            const RelationSet on = baseline_detail::relationsOf(query, baseline_detail::predicatesOf(filter));
            if (std::popcount(on) != 1 || !isSubset(on, pair) || !joined(pair) || !onlyIn(c))
                continue;
            found.push_back({c, std::move(filter), join, lowestMember(on), lowestMember(static_cast<RelationSet>(pair & ~on))});
        }
        return found;
    }

    /// T2 emits every row twice, once with T2.y and once with a constant that T1 computes as its key where p holds.
    RewrittenQuery withDuplicators(const Duplications & chosen) const
    {
        RewrittenQuery block{query, conjuncts};
        for (const Duplication & duplication : chosen)
        {
            const double passing = baseline_detail::probabilityOf(query, duplication.filter);
            Predicate & key = block.query.predicates[duplication.join];
            key.selectivity = (passing + (1.0 - passing) * key.selectivity) / 2.0;
            for (const int predicate : members(baseline_detail::predicatesOf(duplication.filter)))
            {
                key.maps |= query.predicates[predicate].maps;
            }
            block.query.relations[duplication.duplicated].cardinality *= 2.0;
            block.conjuncts[duplication.conjunct] = Formula::predicate(duplication.join);
        }
        return block;
    }

    /// CBQT's linear search decides one conjunct after another.
    double duplicated(double best) const
    {
        Duplications chosen;
        for (const Duplication & duplication : duplications())
        {
            chosen.push_back(duplication);
            const double cost = duplicatorCost(chosen);
            if (cost < best)
                best = cost;
            else
                chosen.pop_back();
        }
        return chosen.empty() ? std::numeric_limits<double>::infinity() : best;
    }

    double duplicatorCost(const Duplications & chosen) const
    {
        const RewrittenQuery block = withDuplicators(chosen);
        OracleBlockPlanner<Costs> planner(block.query, block.conjuncts, costs);
        double cost = planner.optimize();
        const auto nodes = planner.plan();
        for (int relation = 0; relation < query.relationCount(); ++relation)
        {
            const double copies = block.query.relations[relation].cardinality / query.relations[relation].cardinality;
            if (copies == 1.0)
                continue;
            cost -= nodes.at(relationBit(relation)).cost * (1.0 - 1.0 / copies);
            cost += costs.combine * copies * scannedRows(relation);
        }
        for (const Duplication & duplication : chosen)
        {
            for (const int predicate : members(baseline_detail::predicatesOf(duplication.filter)))
            {
                cost += scannedRows(duplication.filtered) * query.predicates[predicate].evaluation_cost;
            }
        }
        return cost;
    }

private:
    bool joined(RelationSet pair) const
    {
        return std::any_of(
            conjuncts.begin(),
            conjuncts.end(),
            [&](const Formula & conjunct)
            { return conjunct.getKind() == Formula::Kind::Predicate && query.predicates[conjunct.getPredicateIndex()].relations == pair; });
    }

    bool onlyIn(size_t conjunct) const
    {
        PredicateSet others = 0;
        for (size_t c = 0; c < conjuncts.size(); ++c)
        {
            if (c != conjunct)
                others |= baseline_detail::predicatesOf(conjuncts[c]);
        }
        return (others & baseline_detail::predicatesOf(conjuncts[conjunct])) == 0;
    }

    double scannedRows(int relation) const
    {
        Formulas filters;
        for (const Formula & conjunct : conjuncts)
        {
            const RelationSet on = baseline_detail::relationsOf(query, baseline_detail::predicatesOf(conjunct));
            if (on == relationBit(relation))
                filters.push_back(conjunct);
        }
        return query.relations[relation].cardinality * baseline_detail::probabilityOf(query, Formula::allOf(std::move(filters)));
    }

    const Query & query;
    Costs costs;
    Formulas conjuncts;
};

}
