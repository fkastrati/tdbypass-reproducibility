#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/CostModel.h>
#include <tdbypass/Expression.h>
#include <tdbypass/Query.h>
#include <tdbypass/TaggedAndDuckDB.h>

namespace tdbypass
{

namespace rdbms_detail
{

inline bool same(const Formula & a, const Formula & b)
{
    if (a.getKind() != b.getKind())
        return false;
    if (a.getKind() == Formula::Kind::Predicate)
        return a.getPredicateIndex() == b.getPredicateIndex();
    if (a.getOperands().size() != b.getOperands().size())
        return false;
    for (size_t i = 0; i < a.getOperands().size(); ++i)
    {
        if (!same(a.getOperands()[i], b.getOperands()[i]))
            return false;
    }
    return true;
}

inline bool contains(const Formulas & list, const Formula & formula)
{
    return std::any_of(list.begin(), list.end(), [&](const Formula & item) { return same(item, formula); });
}

inline Formulas flattened(Formula::Kind kind, const Formulas & items)
{
    Formulas flat;
    for (const Formula & item : items)
    {
        if (item.getKind() != kind)
        {
            flat.push_back(item);
            continue;
        }
        for (Formula & inner : flattened(kind, item.getOperands()))
            flat.push_back(std::move(inner));
    }
    return flat;
}

inline Formula combined(Formula::Kind kind, Formulas items)
{
    if (items.size() == 1)
        return std::move(items.front());
    return kind == Formula::Kind::And ? Formula::allOf(std::move(items)) : Formula::anyOf(std::move(items));
}

/// process_duplicate_ors of PostgreSQL's prepqual.c: pulls out the subclauses common to all arms of an OR.
inline Formula processDuplicateORs(const Formulas & orlist)
{
    if (orlist.size() == 1)
        return orlist.front();
    Formulas reference;
    bool found = false;
    for (const Formula & clause : orlist)
    {
        if (clause.getKind() != Formula::Kind::And)
        {
            reference = {clause};
            break;
        }
        if (!found || clause.getOperands().size() < reference.size())
            reference = clause.getOperands();
        found = true;
    }
    Formulas unique;
    for (const Formula & clause : reference)
    {
        if (!contains(unique, clause))
            unique.push_back(clause);
    }
    Formulas winners;
    for (const Formula & candidate : unique)
    {
        const bool in_all = std::all_of(
            orlist.begin(),
            orlist.end(),
            [&](const Formula & clause)
            { return clause.getKind() == Formula::Kind::And ? contains(clause.getOperands(), candidate) : same(candidate, clause); });
        if (in_all)
            winners.push_back(candidate);
    }
    if (winners.empty())
        return Formula::anyOf(orlist);
    Formulas remaining;
    bool degenerate = false;
    for (const Formula & clause : orlist)
    {
        Formulas rest;
        if (clause.getKind() == Formula::Kind::And)
        {
            for (const Formula & part : clause.getOperands())
            {
                if (!contains(winners, part))
                    rest.push_back(part);
            }
        }
        else if (!contains(winners, clause))
        {
            rest.push_back(clause);
        }
        if (rest.empty())
        {
            degenerate = true;
            break;
        }
        remaining.push_back(combined(Formula::Kind::And, std::move(rest)));
    }
    if (!degenerate)
    {
        winners.push_back(remaining.size() == 1 ? remaining.front() : Formula::anyOf(flattened(Formula::Kind::Or, remaining)));
    }
    if (winners.size() == 1)
        return winners.front();
    return Formula::allOf(flattened(Formula::Kind::And, winners));
}

/// find_duplicate_ors of PostgreSQL's prepqual.c.
inline Formula findDuplicateORs(const Formula & qual)
{
    if (qual.getKind() == Formula::Kind::Predicate || qual.getOperands().empty())
        return qual;
    Formulas operands;
    for (const Formula & operand : qual.getOperands())
        operands.push_back(findDuplicateORs(operand));
    operands = flattened(qual.getKind(), operands);
    if (qual.getKind() == Formula::Kind::Or)
        return processDuplicateORs(operands);
    return combined(Formula::Kind::And, std::move(operands));
}

/// PostgreSQL's clause_selectivity: the operands of AND and OR are taken as independent.
inline double estimatedSelectivity(const Query & query, const Formula & formula)
{
    if (formula.getKind() == Formula::Kind::Predicate)
        return query.predicates[formula.getPredicateIndex()].selectivity;
    double product = 1.0;
    for (const Formula & operand : formula.getOperands())
    {
        const double selectivity = estimatedSelectivity(query, operand);
        product *= formula.getKind() == Formula::Kind::And ? selectivity : 1.0 - selectivity;
    }
    return formula.getKind() == Formula::Kind::And ? product : 1.0 - product;
}

/// extract_or_clause of PostgreSQL's orclauses.c: the restriction on one relation implied by a join OR clause.
inline std::optional<Formula> extractORClause(const Query & query, const Formula & clause, int relation)
{
    const auto only_on = [&](const Formula & formula)
    { return baseline_detail::relationsOf(query, baseline_detail::predicatesOf(formula)) == relationBit(relation); };
    Formulas arms;
    for (const Formula & arm : clause.getOperands())
    {
        Formulas parts;
        if (arm.getKind() == Formula::Kind::And)
        {
            for (const Formula & part : arm.getOperands())
            {
                if (part.getKind() == Formula::Kind::Or)
                {
                    if (std::optional<Formula> inner = extractORClause(query, part, relation))
                        parts.push_back(*inner);
                }
                else if (only_on(part))
                {
                    parts.push_back(part);
                }
            }
        }
        else if (only_on(arm))
        {
            parts.push_back(arm);
        }
        if (parts.empty())
            return std::nullopt;
        Formula part = combined(Formula::Kind::And, std::move(parts));
        if (part.getKind() == Formula::Kind::Or)
            arms.insert(arms.end(), part.getOperands().begin(), part.getOperands().end());
        else
            arms.push_back(std::move(part));
    }
    return Formula::anyOf(std::move(arms));
}

inline void absorb(PredicateSets & sets)
{
    PredicateSets kept;
    for (const PredicateSet set : sets)
    {
        if (std::any_of(kept.begin(), kept.end(), [&](PredicateSet other) { return isSubset(other, set); }))
            continue;
        std::erase_if(kept, [&](PredicateSet other) { return isSubset(set, other); });
        kept.push_back(set);
    }
    sets = std::move(kept);
}

/// `outer` is AND for the CNF and OR for the DNF. Empty if it exceeds `limit` sets.
inline std::optional<PredicateSets> normalForm(const Formula & formula, Formula::Kind outer, size_t limit)
{
    if (formula.getKind() == Formula::Kind::Predicate)
        return PredicateSets{predicateBit(formula.getPredicateIndex())};
    PredicateSets result;
    if (formula.getKind() != outer)
        result.push_back(0);
    for (const Formula & operand : formula.getOperands())
    {
        const std::optional<PredicateSets> sets = normalForm(operand, outer, limit);
        if (!sets)
            return std::nullopt;
        if (formula.getKind() == outer)
        {
            result.insert(result.end(), sets->begin(), sets->end());
        }
        else
        {
            if (result.size() * sets->size() > 64 * limit)
                return std::nullopt;
            PredicateSets product;
            for (const PredicateSet left : result)
            {
                for (const PredicateSet right : *sets)
                    product.push_back(left | right);
            }
            result = std::move(product);
        }
        absorb(result);
        if (result.size() > limit)
            return std::nullopt;
    }
    return result;
}

}

enum class QualOrder
{
    /// PostgreSQL's order_qual_clauses: ascending cost per tuple.
    Cost,
    /// Ascending cost / decisive probability, also for the operands of every AND and OR.
    Rank,
    /// The same for the conjuncts only.
    ConjunctRank,
};

/// Plans a conjunction like PostgreSQL's join_search_one_level (joinrels.c), with exact cardinalities and our cost model.
template <typename Costs = CostModel>
class ConjunctivePlanner
{
public:
    struct Node
    {
        RelationSet left = 0;
        RelationSet right = 0;
        /// 0 for a nested loop.
        PredicateSet keys = 0;
        double cost = 0.0;
    };

    /// Each of the `excluded` conditions must be false.
    ConjunctivePlanner(const Query & query_, Formulas conjuncts_, QualOrder order, Costs costs_ = {}, Formulas excluded = {})
        : query(query_)
        , costs(costs_)
    {
        PredicateSet seen = 0;
        const size_t positive = conjuncts_.size();
        for (Formula & formula : excluded)
            conjuncts_.push_back(std::move(formula));
        for (size_t c = 0; c < conjuncts_.size(); ++c)
        {
            Formula & formula = conjuncts_[c];
            const bool negated = c >= positive;
            Statistics statistics;
            if (order == QualOrder::Rank)
                statistics = ranked(formula);
            if (order == QualOrder::ConjunctRank)
                statistics = estimate(formula);
            if (negated)
                std::swap(statistics.probability, statistics.complement);
            Conjunct conjunct{formula, 0, 0, false, 0.0, 0, negated};
            countOccurrences(formula, seen, tracked);
            conjunct.predicates = baseline_detail::predicatesOf(formula);
            conjunct.relations = baseline_detail::relationsOf(query_, conjunct.predicates);
            for (const int predicate : members(conjunct.predicates))
                conjunct.columns |= query_.predicates[predicate].maps;
            conjunct.columns = query_.columnsOf(conjunct.columns);
            conjunct.key
                = !negated && formula.getKind() == Formula::Kind::Predicate && query_.predicates[formula.getPredicateIndex()].isJoin();
            conjunct.order = order == QualOrder::Cost ? costPerTuple(formula) : rank(statistics, true);
            conjuncts.push_back(std::move(conjunct));
        }
        tracked &= ~query_.equalities;
        std::stable_sort(conjuncts.begin(), conjuncts.end(), [](const Conjunct & a, const Conjunct & b) { return a.order < b.order; });
        for (int relation = 0; relation < query_.relationCount(); ++relation)
            all |= relationBit(relation);
    }

    double optimize()
    {
        const int relation_count = query.relationCount();
        std::vector<RelationSets> levels(relation_count + 1);
        for (int relation = 0; relation < relation_count; ++relation)
        {
            Entry entry;
            entry.stream = scan(relation, entry.node.cost);
            entry.cost = entry.node.cost;
            plans.emplace(relationBit(relation), std::move(entry));
            levels[1].push_back(relationBit(relation));
        }
        for (int level = 2; level <= relation_count; ++level)
        {
            const RelationSets & initial = levels[1];
            for (size_t i = 0; i < levels[level - 1].size(); ++i)
            {
                const RelationSet old = levels[level - 1][i];
                const bool clauses = hasJoinClauses(old);
                const size_t first = clauses && level == 2 ? i + 1 : 0;
                for (size_t j = first; j < initial.size(); ++j)
                {
                    if ((initial[j] & old) == 0 && (!clauses || linked(old, initial[j])))
                        join(old, initial[j], levels);
                }
            }
            for (int k = 2; k <= level - k; ++k)
            {
                const int other = level - k;
                for (size_t i = 0; i < levels[k].size(); ++i)
                {
                    const RelationSet old = levels[k][i];
                    if (!hasJoinClauses(old))
                        continue;
                    for (size_t j = k == other ? i + 1 : 0; j < levels[other].size(); ++j)
                    {
                        const RelationSet partner = levels[other][j];
                        if ((partner & old) == 0 && linked(old, partner))
                            join(old, partner, levels);
                    }
                }
            }
            if (levels[level].empty())
            {
                for (size_t i = 0; i < levels[level - 1].size(); ++i)
                {
                    for (const RelationSet relation : initial)
                    {
                        if ((relation & levels[level - 1][i]) == 0)
                            join(levels[level - 1][i], relation, levels);
                    }
                }
            }
        }
        const Entry & root = plans.at(all);
        total_rows = 0.0;
        for (const auto & [satisfied, rows] : root.stream.rows)
            total_rows += rows;
        return root.cost;
    }

    double getRows() const { return total_rows; }

    std::unordered_map<RelationSet, Node> plan() const
    {
        std::unordered_map<RelationSet, Node> nodes;
        RelationSets pending{all};
        while (!pending.empty())
        {
            const RelationSet relations = pending.back();
            pending.pop_back();
            const Node & node = plans.at(relations).node;
            nodes.emplace(relations, node);
            if (node.left != 0)
            {
                pending.push_back(node.left);
                pending.push_back(node.right);
            }
        }
        return nodes;
    }

protected:
    /// The complement is summed separately, so that a selective OR keeps its precision.
    struct Statistics
    {
        double cost = 0.0;
        double probability = 1.0;
        double complement = 0.0;
    };

    struct Conjunct
    {
        Formula formula;
        PredicateSet predicates;
        RelationSet relations;
        bool key;
        double order;
        MapSet columns;
        bool negated;
    };

    using ConjunctPointers = std::vector<const Conjunct *>;

    /// Rows per value of the tracked predicates that later conjuncts still need.
    struct Stream
    {
        PredicateSet assigned = 0;
        std::vector<std::pair<PredicateSet, double>> rows;
    };

    struct Entry
    {
        double cost = std::numeric_limits<double>::infinity();
        Stream stream;
        Node node;
    };

    static double rank(const Statistics & statistics, bool conjunction)
    {
        const double decisive = conjunction ? statistics.complement : statistics.probability;
        return decisive > 0.0 ? statistics.cost / decisive : std::numeric_limits<double>::infinity();
    }

    Statistics ranked(Formula & formula) const
    {
        if (formula.getKind() == Formula::Kind::Predicate)
        {
            const Predicate & predicate = query.predicates[formula.getPredicateIndex()];
            return {query.expressionCost(predicate), predicate.selectivity, 1.0 - predicate.selectivity};
        }
        const bool conjunction = formula.getKind() == Formula::Kind::And;
        std::vector<std::pair<double, Formula>> operands;
        for (Formula operand : formula.getOperands())
        {
            const Statistics own = ranked(operand);
            operands.push_back({rank(own, conjunction), std::move(operand)});
        }
        std::stable_sort(operands.begin(), operands.end(), [](const auto & a, const auto & b) { return a.first < b.first; });
        Formulas sorted;
        for (auto & [ignored, operand] : operands)
            sorted.push_back(std::move(operand));
        formula = conjunction ? Formula::allOf(std::move(sorted)) : Formula::anyOf(std::move(sorted));
        return estimate(formula);
    }

    Statistics estimate(const Formula & formula) const { return evaluate(formula, 0, 0); }

    double costPerTuple(const Formula & formula) const
    {
        if (formula.getKind() == Formula::Kind::Predicate)
            return query.expressionCost(query.predicates[formula.getPredicateIndex()]);
        double cost = 0.0;
        for (const Formula & operand : formula.getOperands())
            cost += costPerTuple(operand);
        return cost;
    }

    static void countOccurrences(const Formula & formula, PredicateSet & seen, PredicateSet & repeated)
    {
        if (formula.getKind() == Formula::Kind::Predicate)
        {
            const PredicateSet bit = predicateBit(formula.getPredicateIndex());
            repeated |= seen & bit;
            seen |= bit;
            return;
        }
        for (const Formula & operand : formula.getOperands())
            countOccurrences(operand, seen, repeated);
    }

    /// Short-circuit evaluation. Without map operators, every evaluation computes its expressions again.
    Statistics evaluate(const Formula & formula, PredicateSet assigned, PredicateSet satisfied) const
    {
        if (formula.getKind() == Formula::Kind::Predicate)
        {
            const int index = formula.getPredicateIndex();
            const Predicate & predicate = query.predicates[index];
            const double cost = query.expressionCost(predicate);
            const PredicateSet bit = predicateBit(index);
            if ((assigned & bit) == 0)
                return {cost, predicate.selectivity, 1.0 - predicate.selectivity};
            return (satisfied & bit) != 0 ? Statistics{cost, 1.0, 0.0} : Statistics{cost, 0.0, 1.0};
        }
        const bool conjunction = formula.getKind() == Formula::Kind::And;
        double cost = 0.0;
        double reaching = 1.0;
        double decided = 0.0;
        for (const Formula & operand : formula.getOperands())
        {
            const Statistics own = evaluate(operand, assigned, satisfied);
            cost += reaching * own.cost;
            decided += reaching * (conjunction ? own.complement : own.probability);
            reaching *= conjunction ? own.probability : own.complement;
        }
        return conjunction ? Statistics{cost, reaching, decided} : Statistics{cost, decided, reaching};
    }

    double filter(Stream & stream, const ConjunctPointers & due, PredicateSet held = 0) const
    {
        if (due.empty())
            return 0.0;
        double cost = 0.0;
        for (auto & [satisfied, rows] : stream.rows)
        {
            double reaching = 1.0;
            PredicateSet given = held;
            for (const Conjunct * conjunct : due)
            {
                const PredicateSet known = conjunct->negated ? query.equalities : 0;
                Statistics own = evaluate(conjunct->formula, stream.assigned | known, satisfied | known);
                if (conjunct->negated)
                    std::swap(own.probability, own.complement);
                if (conjunct->key && (conjunct->predicates & query.equalities & ~stream.assigned) != 0)
                {
                    own.probability = selectivityGiven(query, conjunct->formula.getPredicateIndex(), given);
                    given |= conjunct->predicates;
                }
                cost += rows * reaching * own.cost;
                reaching *= own.probability;
            }
            rows *= reaching;
        }
        return cost;
    }

    PredicateSet equalitiesWithin(RelationSet left, RelationSet right) const
    {
        PredicateSet held = 0;
        for (const Conjunct & conjunct : conjuncts)
        {
            if (!conjunct.key || (conjunct.predicates & query.equalities) == 0)
                continue;
            if (isSubset(conjunct.relations, left) || isSubset(conjunct.relations, right))
                held |= conjunct.predicates;
        }
        return held;
    }

    PredicateSet needed(RelationSet relations) const
    {
        PredicateSet result = 0;
        for (const Conjunct & conjunct : conjuncts)
        {
            if (!isSubset(conjunct.relations, relations))
                result |= conjunct.predicates & tracked;
        }
        PredicateSet inside = 0;
        for (const int predicate : members(result))
        {
            if (isSubset(query.predicates[predicate].relations, relations))
                inside |= predicateBit(predicate);
        }
        return inside;
    }

    void forget(Stream & stream, RelationSet relations) const
    {
        const PredicateSet kept = needed(relations);
        std::erase_if(stream.rows, [](const auto & entry) { return entry.second == 0.0; });
        if (kept == stream.assigned)
            return;
        std::unordered_map<PredicateSet, double> merged;
        PredicateSets order;
        for (const auto & [satisfied, rows] : stream.rows)
        {
            const auto [position, inserted] = merged.try_emplace(satisfied & kept, 0.0);
            if (inserted)
                order.push_back(satisfied & kept);
            position->second += rows;
        }
        stream.assigned = kept;
        stream.rows.clear();
        for (const PredicateSet satisfied : order)
            stream.rows.push_back({satisfied, merged.at(satisfied)});
    }

    static void split(Stream & stream, int predicate, double selectivity)
    {
        const PredicateSet bit = predicateBit(predicate);
        std::vector<std::pair<PredicateSet, double>> rows;
        for (const auto & [satisfied, count] : stream.rows)
        {
            rows.push_back({satisfied | bit, count * selectivity});
            rows.push_back({satisfied, count * (1.0 - selectivity)});
        }
        stream.assigned |= bit;
        stream.rows = std::move(rows);
    }

    int width(RelationSet side, RelationSet inside) const
    {
        auto [known, inserted] = read_outside.try_emplace(inside, 0);
        if (inserted)
        {
            for (const Conjunct & conjunct : conjuncts)
            {
                if (!isSubset(conjunct.relations, inside))
                    known->second |= conjunct.columns;
            }
        }
        return std::popcount(query.mapsOn(known->second, side)) + std::popcount(static_cast<RelationSet>(query.projection() & side));
    }

    double attributes(RelationSet left, RelationSet right, double left_rows, double right_rows, double outputs, double store) const
    {
        const auto relations = static_cast<RelationSet>(left | right);
        const auto inner = [&](RelationSet stored, RelationSet streamed, double rows)
        {
            return store * rows * width(stored, stored)
                + outputs * (costs.gather * width(stored, relations) + costs.probe_value * width(streamed, relations));
        };
        if (!costs.tied(left_rows, right_rows))
        {
            return left_rows < right_rows ? inner(left, right, left_rows) : inner(right, left, right_rows);
        }
        return std::min(inner(left, right, left_rows), inner(right, left, right_rows));
    }

    /// A row store reads every attribute of every row.
    Stream scan(int relation, double & cost) const
    {
        const int attributes = std::max(width(relationBit(relation), 0), query.relations[relation].attributes);
        cost += costs.scan_read * query.relations[relation].cardinality * attributes;
        Stream stream{0, {{0, query.relations[relation].cardinality}}};
        for (const int predicate : members(tracked))
        {
            if (query.predicates[predicate].relations == relationBit(relation))
            {
                split(stream, predicate, query.predicates[predicate].selectivity);
            }
        }
        ConjunctPointers due;
        for (const Conjunct & conjunct : conjuncts)
        {
            if (conjunct.relations == relationBit(relation))
                due.push_back(&conjunct);
        }
        cost += filter(stream, due);
        forget(stream, relationBit(relation));
        return stream;
    }

    bool hasJoinClauses(RelationSet relations) const
    {
        return std::any_of(
            conjuncts.begin(),
            conjuncts.end(),
            [&](const Conjunct & conjunct)
            {
                return std::popcount(conjunct.relations) > 1 && (conjunct.relations & relations) != 0
                    && !isSubset(conjunct.relations, relations);
            });
    }

    bool linked(RelationSet left, RelationSet right) const
    {
        return std::any_of(
            conjuncts.begin(),
            conjuncts.end(),
            [&](const Conjunct & conjunct)
            { return std::popcount(conjunct.relations) > 1 && (conjunct.relations & left) != 0 && (conjunct.relations & right) != 0; });
    }

    static double total(const Stream & stream)
    {
        double rows = 0.0;
        for (const auto & entry : stream.rows)
            rows += entry.second;
        return rows;
    }

    /// hash_inner_and_outer: hashes on all join predicates that are conjuncts; PostgreSQL checks the keys again on every match.
    Node joinNode(RelationSet left, RelationSet right, Stream & joined) const
    {
        const RelationSet relations = left | right;
        const Entry & left_entry = plans.at(left);
        const Entry & right_entry = plans.at(right);
        const auto spans
            = [&](RelationSet inner) { return isSubset(inner, relations) && !isSubset(inner, left) && !isSubset(inner, right); };
        Stream product{static_cast<PredicateSet>(left_entry.stream.assigned | right_entry.stream.assigned), {}};
        for (const auto & [left_satisfied, left_rows] : left_entry.stream.rows)
        {
            for (const auto & [right_satisfied, right_rows] : right_entry.stream.rows)
            {
                product.rows.push_back({left_satisfied | right_satisfied, left_rows * right_rows});
            }
        }
        for (const int predicate : members(static_cast<PredicateSet>(tracked & ~product.assigned)))
        {
            if (spans(query.predicates[predicate].relations))
                split(product, predicate, query.predicates[predicate].selectivity);
        }
        const double left_rows = total(left_entry.stream);
        const double right_rows = total(right_entry.stream);
        ConjunctPointers spanning;
        ConjunctPointers filters;
        PredicateSet keys = 0;
        for (const Conjunct & conjunct : conjuncts)
        {
            if (!spans(conjunct.relations))
                continue;
            spanning.push_back(&conjunct);
            if (conjunct.key)
                keys |= predicateBit(conjunct.formula.getPredicateIndex());
            else
                filters.push_back(&conjunct);
        }
        joined = product;
        const PredicateSet held = equalitiesWithin(left, right);
        Node node{left, right, 0, costs.nestedLoop(left_rows, right_rows, 0.0) + filter(joined, spanning, held)};
        node.cost += attributes(left, right, left_rows, right_rows, total(joined), costs.materialize_value);
        if (keys != 0)
        {
            Stream matched = std::move(product);
            double clauses = 0.0;
            double hashed = 0.0;
            double key_maps = 0.0;
            PredicateSet given = held;
            for (const int predicate : members(keys))
            {
                const Predicate & key = query.predicates[predicate];
                const PredicateSet bit = predicateBit(predicate);
                const double selectivity = selectivityGiven(query, predicate, given);
                given |= bit;
                for (auto & [satisfied, rows] : matched.rows)
                {
                    if ((matched.assigned & bit) == 0)
                        rows *= selectivity;
                    else if ((satisfied & bit) == 0)
                        rows = 0.0;
                }
                clauses += query.expressionCost(key);
                hashed += key.evaluation_cost;
                key_maps
                    += left_rows * query.mapCost(query.mapsOn(key.maps, left)) + right_rows * query.mapCost(query.mapsOn(key.maps, right));
            }
            const double matches = total(matched);
            double hash = reevaluates_keys ? costs.hashJoin(left_rows, right_rows, matches, hashed, 1) + matches * clauses
                                           : costs.hashJoin(left_rows, right_rows, matches, hashed, std::popcount(keys));
            hash += key_maps + filter(matched, filters);
            hash += attributes(left, right, left_rows, right_rows, total(matched), costs.build_value);
            if (hash < node.cost)
            {
                node = {left, right, keys, hash};
                joined = std::move(matched);
            }
        }
        return node;
    }

    void join(RelationSet left, RelationSet right, std::vector<RelationSets> & levels)
    {
        const RelationSet relations = left | right;
        Stream joined;
        const Node node = joinNode(left, right, joined);
        const double cost = plans.at(left).cost + plans.at(right).cost + node.cost;
        auto [position, inserted] = plans.try_emplace(relations);
        if (inserted)
        {
            levels[std::popcount(relations)].push_back(relations);
            forget(joined, relations);
            position->second.stream = std::move(joined);
        }
        if (cost < position->second.cost)
        {
            position->second.cost = cost;
            position->second.node = node;
        }
    }

    const Query & query;
    Costs costs;
    std::vector<Conjunct> conjuncts;
    bool reevaluates_keys = true;
    PredicateSet tracked = 0;
    RelationSet all = 0;
    std::unordered_map<RelationSet, Entry> plans;
    mutable std::unordered_map<RelationSet, MapSet> read_outside;
    double total_rows = 0.0;
};

/// canonicalize_qual (prepqual.c), restriction OR clauses with selectivity at most 0.9 (orclauses.c), then the conjunctive planner.
template <typename Costs = CostModel>
class PostgresRules
{
public:
    explicit PostgresRules(const Query & query_, Costs costs_ = {})
        : query(query_)
        , costs(costs_)
    {
    }

    Formulas conjuncts() const
    {
        Formulas conjuncts = baseline_detail::conjunctsOf(rdbms_detail::findDuplicateORs(query.condition));
        const size_t original = conjuncts.size();
        for (int relation = 0; relation < query.relationCount(); ++relation)
        {
            for (size_t c = 0; c < original; ++c)
            {
                const Formula & clause = conjuncts[c];
                const RelationSet relations = baseline_detail::relationsOf(query, baseline_detail::predicatesOf(clause));
                if (clause.getKind() != Formula::Kind::Or || std::popcount(relations) < 2 || (relations & relationBit(relation)) == 0)
                {
                    continue;
                }
                std::optional<Formula> restriction = rdbms_detail::extractORClause(query, clause, relation);
                if (restriction && rdbms_detail::estimatedSelectivity(query, *restriction) <= 0.9)
                {
                    conjuncts.push_back(std::move(*restriction));
                }
            }
        }
        return conjuncts;
    }

    double optimize() const
    {
        ConjunctivePlanner<Costs> planner(query, conjuncts(), QualOrder::Cost, costs);
        const double cost = planner.optimize();
        return cost + (costs.output + costs.output_value * query.projectedCount()) * planner.getRows();
    }

private:
    const Query & query;
    Costs costs;
};

/// Infinity if the CNF has more than max_clauses clauses.
template <typename Costs = CostModel>
class CNFRules
{
public:
    static constexpr size_t max_clauses = 4096;

    explicit CNFRules(const Query & query_, Costs costs_ = {})
        : query(query_)
        , costs(costs_)
    {
    }

    std::optional<Formulas> conjuncts() const
    {
        const auto clauses = rdbms_detail::normalForm(query.condition, Formula::Kind::And, max_clauses);
        if (!clauses)
            return std::nullopt;
        Formulas conjuncts;
        for (const PredicateSet clause : *clauses)
        {
            Formulas literals;
            for (const int predicate : members(clause))
                literals.push_back(Formula::predicate(predicate));
            conjuncts.push_back(rdbms_detail::combined(Formula::Kind::Or, std::move(literals)));
        }
        return conjuncts;
    }

    double optimize() const
    {
        std::optional<Formulas> clauses = conjuncts();
        if (!clauses)
            return std::numeric_limits<double>::infinity();
        ConjunctivePlanner<Costs> planner(query, std::move(*clauses), QualOrder::Rank, costs);
        const double cost = planner.optimize();
        return cost + (costs.output + costs.output_value * query.projectedCount()) * planner.getRows();
    }

private:
    const Query & query;
    Costs costs;
};

/// One conjunctive query per term and a hash-based union. Infinity if the DNF has more than max_terms terms.
template <typename Costs = CostModel>
class DNFRules
{
public:
    static constexpr size_t max_terms = 4096;

    explicit DNFRules(const Query & query_, Costs costs_ = {})
        : query(query_)
        , costs(costs_)
    {
    }

    std::optional<PredicateSets> terms() const { return rdbms_detail::normalForm(query.condition, Formula::Kind::Or, max_terms); }

    double optimize() const
    {
        const std::optional<PredicateSets> found = terms();
        if (!found)
            return std::numeric_limits<double>::infinity();
        double cost = 0.0;
        double rows = 0.0;
        for (const PredicateSet term : *found)
        {
            Formulas conjuncts;
            for (const int predicate : members(term))
                conjuncts.push_back(Formula::predicate(predicate));
            ConjunctivePlanner<Costs> planner(query, std::move(conjuncts), QualOrder::Rank, costs);
            cost += planner.optimize();
            rows += planner.getRows();
        }
        const double written = costs.output + costs.output_value * query.projectedCount();
        if (found->size() == 1)
            return cost + (written + (query.distinct ? costs.distinct : 0.0)) * rows;
        double result = conditionProbability(query);
        for (const Relation & relation : query.relations)
            result *= relation.cardinality;
        return cost + costs.distinct * rows + written * result;
    }

private:
    const Query & query;
    Costs costs;
};

}
