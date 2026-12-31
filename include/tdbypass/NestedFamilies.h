#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <tdbypass/ColumnUse.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

/** The alternatives of an OR join the same relations, so that both normal forms multiply the joins. The variants without
  * maps have the same Boolean structure. */
enum class NestedFamily
{
    DeepNestedJoins,
    DeepNestedJoinsSelections,
    DeepNestedJoinsNoMaps,
    DeepNestedJoinsSelectionsNoMaps
};

constexpr bool hasMaps(NestedFamily family)
{
    return family == NestedFamily::DeepNestedJoins || family == NestedFamily::DeepNestedJoinsSelections;
}

inline int alternationDepth(const Formula & formula)
{
    if (formula.getKind() == Formula::Kind::Predicate)
        return 0;
    int deepest = 0;
    for (const Formula & operand : formula.getOperands())
    {
        const int own = alternationDepth(operand);
        deepest = std::max(deepest, operand.getKind() == formula.getKind() ? own - 1 : own);
    }
    return 1 + deepest;
}

/// Without absorption; exact if every predicate occurs once.
struct NormalFormSize
{
    double sets = 1.0;
    double literals = 0.0;
    double join_literals = 0.0;
};

inline NormalFormSize normalFormSize(const Query & query, const Formula & formula, Formula::Kind outer)
{
    if (formula.getKind() == Formula::Kind::Predicate)
    {
        return {1.0, 1.0, query.predicates[formula.getPredicateIndex()].isJoin() ? 1.0 : 0.0};
    }
    NormalFormSize result{formula.getKind() == outer ? 0.0 : 1.0, 0.0, 0.0};
    for (const Formula & operand : formula.getOperands())
    {
        const NormalFormSize size = normalFormSize(query, operand, outer);
        if (formula.getKind() == outer)
        {
            result = {result.sets + size.sets, result.literals + size.literals, result.join_literals + size.join_literals};
        }
        else
        {
            result
                = {result.sets * size.sets,
                   result.literals * size.sets + size.literals * result.sets,
                   result.join_literals * size.sets + size.join_literals * result.sets};
        }
    }
    return result;
}

/// The CNF repeats literals and joins at least twice, the DNF at least n / 2 - 1.5 times and 1.25 times as often as the CNF.
inline bool deepExplosion(const Query & query)
{
    const double n = query.predicateCount();
    const double joins = static_cast<double>(
        std::count_if(query.predicates.begin(), query.predicates.end(), [](const Predicate & p) { return p.isJoin(); }));
    const NormalFormSize cnf = normalFormSize(query, query.condition, Formula::Kind::And);
    const NormalFormSize dnf = normalFormSize(query, query.condition, Formula::Kind::Or);
    const double floor = n / 2.0 - 1.5;
    return cnf.literals >= 2.0 * n && cnf.join_literals >= 2.0 * joins && dnf.literals >= std::max(floor, 1.25 * cnf.literals / n) * n
        && dnf.join_literals >= std::max(floor, 1.25 * cnf.join_literals / joins) * joins;
}

class NestedQueryGenerator
{
public:
    NestedQueryGenerator(int predicate_count_, UInt64 seed_)
        : predicate_count(predicate_count_)
        , seed(seed_)
        , structure_random(seed_)
    {
    }

    /// Draws until the query is in neither CNF nor DNF. From n = 8 on, takes the largest DNF of max_candidates draws that explode.
    Query generate(NestedFamily family)
    {
        std::optional<Query> best;
        double largest = 0.0;
        int candidates = 0;
        fewer_relations = 0;
        for (int attempt = 0;; ++attempt)
        {
            if (!best && attempt > 0 && attempt % attempts_per_relation_count == 0)
                ++fewer_relations;
            Query query = draw(family);
            if ((predicate_count < 4 || alternationDepth(query.condition) >= 3) && explodes(query))
            {
                const bool choose = predicate_count >= 8;
                const double literals = choose ? normalFormSize(query, query.condition, Formula::Kind::Or).literals : 0.0;
                if (!best || literals > largest)
                {
                    best = std::move(query);
                    largest = literals;
                }
                if (!choose || ++candidates == max_candidates)
                    return finish(std::move(*best), family);
            }
            if (attempt == 100000)
            {
                if (!best)
                    throw std::logic_error("no query outside the normal forms");
                return finish(std::move(*best), family);
            }
        }
    }

private:
    static constexpr int max_candidates = 20;
    static constexpr int attempts_per_relation_count = 2000;
    static constexpr UInt64 twin_percent = 50;
    inline static const std::vector<double> predicate_costs{1, 2, 5, 10, 20, 50, 100, 200, 500, 1000};
    inline static const std::vector<double> map_costs{1, 2, 5, 10, 20, 50, 100};

    bool explodes(const Query & query) const { return predicate_count < 8 || deepExplosion(query); }

    Query finish(Query query, NestedFamily family)
    {
        twin_of.assign(query.predicateCount(), -1);
        std::mt19937_64 random(seed ^ 0xBB67AE8584CAA73Bull);
        repeatAmongSiblings(query, query.condition, random);
        addColumns(query, seed, twin_of);
        if (hasMaps(family))
            addMaps(query);
        return query;
    }

    static void flattenedOperands(const Formula & formula, Formula::Kind kind, std::vector<int> & leaves, FormulaPointers & subformulas)
    {
        for (const Formula & operand : formula.getOperands())
        {
            if (operand.getKind() == Formula::Kind::Predicate)
                leaves.push_back(operand.getPredicateIndex());
            else if (operand.getKind() == kind)
                flattenedOperands(operand, kind, leaves, subformulas);
            else
                subformulas.push_back(&operand);
        }
    }

    /// With probability twin_percent / 100, a sibling on the same relations repeats the selectivity, cost and maps of the previous one.
    void repeatAmongSiblings(Query & query, const Formula & formula, std::mt19937_64 & random)
    {
        if (formula.getKind() == Formula::Kind::Predicate)
            return;
        std::vector<int> leaves;
        FormulaPointers subformulas;
        flattenedOperands(formula, formula.getKind(), leaves, subformulas);
        std::vector<std::pair<RelationSet, int>> previous;
        for (const int leaf : leaves)
        {
            Predicate & predicate = query.predicates[leaf];
            const auto found
                = std::find_if(previous.begin(), previous.end(), [&](const auto & entry) { return entry.first == predicate.relations; });
            if (found == previous.end())
            {
                previous.emplace_back(predicate.relations, leaf);
                continue;
            }
            if (random() % 100 < twin_percent)
            {
                const int source = twin_of[found->second] >= 0 ? twin_of[found->second] : found->second;
                predicate.selectivity = query.predicates[source].selectivity;
                predicate.evaluation_cost = query.predicates[source].evaluation_cost;
                twin_of[leaf] = source;
            }
            found->second = leaf;
        }
        for (const Formula * subformula : subformulas)
            repeatAmongSiblings(query, *subformula, random);
    }

    /// A predicate reads a column directly, through f(R.a), or through g(f(R.a)), with probabilities 1/2, 1/4 and 1/4.
    void addMaps(Query & query) const
    {
        std::mt19937_64 random(seed ^ 0x6A09E667F3BCC909ull);
        const auto below = [&random](UInt64 bound) { return random() % bound; };
        std::vector<int> f(query.mapCount(), -1);
        std::vector<int> g(query.mapCount(), -1);
        const auto add = [&](int column, const char * prefix, const std::vector<double> & costs, MapSet inputs)
        {
            const double cost = *(costs.begin() + below(costs.size()));
            if (query.mapCount() == MAX_MAPS)
                throw std::length_error("too many maps for the map sets");
            query.maps.push_back({prefix + ("(" + query.maps[column].name + ")"), query.maps[column].relation, cost, inputs});
            return query.mapCount() - 1;
        };
        for (int index = 0; index < query.predicateCount(); ++index)
        {
            Predicate & predicate = query.predicates[index];
            if (twin_of[index] >= 0)
                continue;
            for (const int relation : members(predicate.relations))
            {
                const UInt64 reference = below(4);
                if (reference < 2)
                    continue;
                const int column = lowestMember(query.mapsOn(predicate.maps, relationBit(relation)));
                if (f[column] < 0)
                    f[column] = add(column, "f", map_costs, mapBit(column));
                predicate.maps |= mapBit(f[column]);
                if (reference < 3)
                    continue;
                if (g[column] < 0)
                    g[column] = add(f[column], "g", map_costs, mapBit(f[column]));
                predicate.maps |= mapBit(g[column]);
            }
        }
        for (int index = 0; index < query.predicateCount(); ++index)
        {
            if (twin_of[index] >= 0)
                query.predicates[index].maps = query.predicates[twin_of[index]].maps;
        }
    }

    Query draw(NestedFamily family)
    {
        drawn_query = Query{};
        const bool with_third
            = family == NestedFamily::DeepNestedJoinsSelections || family == NestedFamily::DeepNestedJoinsSelectionsNoMaps;
        const int selections = with_third ? predicate_count / 3 : 0;
        const int joins = predicate_count - selections;
        const int relation_count = std::max(2, (joins + 2) / 2 - fewer_relations);
        parent.assign(relation_count, -1);
        for (int relation = 0; relation < relation_count; ++relation)
        {
            drawn_query.relations.push_back({"R" + std::to_string(relation), randomCardinality()});
            if (relation > 0)
                parent[relation] = static_cast<int>(below(static_cast<UInt64>(relation)));
        }
        std::vector<int> all(relation_count);
        std::iota(all.begin(), all.end(), 0);
        Formula condition = connect(all, joins, false);
        if (selections > 0)
            condition = withSelections(condition, selections);
        drawn_query.condition = std::move(condition);
        return drawn_query;
    }

    UInt64 below(UInt64 bound) { return structure_random() % bound; }

    double pick(std::initializer_list<double> values) { return *(values.begin() + below(values.size())); }

    double randomCardinality() { return pick({1e2, 3e2, 1e3, 3e3, 1e4, 3e4, 1e5}); }

    double pick(const std::vector<double> & values) { return values[below(values.size())]; }

    template <typename Element>
    void shuffle(std::vector<Element> & elements)
    {
        for (size_t i = elements.size(); i > 1; --i)
            std::swap(elements[i - 1], elements[below(i)]);
    }

    int addJoin(int left, int right)
    {
        const double rows = std::min(drawn_query.relations[left].cardinality, drawn_query.relations[right].cardinality);
        const auto relations = static_cast<RelationSet>(relationBit(left) | relationBit(right));
        drawn_query.predicates.push_back(
            {"j" + std::to_string(drawn_query.predicates.size()), relations, pick({0.01, 0.1, 0.3, 1.0}) / rows, 1.0});
        drawn_query.predicates.back().evaluation_cost = pick(predicate_costs);
        return drawn_query.predicateCount() - 1;
    }

    int addSelection(int relation)
    {
        const double selectivity = 0.05 + 0.01 * static_cast<double>(below(91));
        drawn_query.predicates.push_back(
            {"s" + std::to_string(drawn_query.predicates.size()), relationBit(relation), selectivity, pick(predicate_costs)});
        return drawn_query.predicateCount() - 1;
    }

    static Formula combine(bool conjunction, Formulas operands)
    {
        if (operands.size() == 1)
            return operands.front();
        return conjunction ? Formula::allOf(std::move(operands)) : Formula::anyOf(std::move(operands));
    }

    Formula randomFormula(std::vector<int> predicates, bool conjunction, int depth_left)
    {
        shuffle(predicates);
        Formulas operands;
        if (depth_left <= 1 || predicates.size() <= 2)
        {
            for (const int predicate : predicates)
                operands.push_back(Formula::predicate(predicate));
            return combine(conjunction, std::move(operands));
        }
        const size_t group_count = 2 + below(std::min<size_t>(3, predicates.size() - 1));
        std::vector<size_t> boundaries{0, predicates.size()};
        while (boundaries.size() < group_count + 1)
        {
            const size_t cut = 1 + below(predicates.size() - 1);
            if (std::find(boundaries.begin(), boundaries.end(), cut) == boundaries.end())
                boundaries.push_back(cut);
        }
        std::sort(boundaries.begin(), boundaries.end());
        for (size_t i = 0; i + 1 < boundaries.size(); ++i)
        {
            const std::vector<int> group(predicates.begin() + boundaries[i], predicates.begin() + boundaries[i + 1]);
            if (group.size() == 1)
                operands.push_back(Formula::predicate(group.front()));
            else
                operands.push_back(randomFormula(group, !conjunction, depth_left - 1));
        }
        return combine(conjunction, std::move(operands));
    }

    bool descendsFrom(int relation, int ancestor, const std::vector<int> & relations) const
    {
        while (relation != ancestor)
        {
            relation = parent[relation];
            if (relation < 0 || std::find(relations.begin(), relations.end(), relation) == relations.end())
                return false;
        }
        return true;
    }

    /// An OR of two to four alternatives that each join all relations, or an AND of two parts and the tree edge between them.
    Formula connect(const std::vector<int> & relations, int budget, bool disjunction)
    {
        const int minimum = static_cast<int>(relations.size()) - 1;
        if (relations.size() == 2)
            return edge(relations[0], relations[1], budget, disjunction);
        if (disjunction && budget >= 2 * minimum)
        {
            const int count = 2 + static_cast<int>(below(static_cast<UInt64>(std::min(4, budget / minimum) - 1)));
            std::vector<int> shares(count, minimum);
            for (int extra = budget - count * minimum; extra > 0; --extra)
                ++shares[below(static_cast<UInt64>(count))];
            Formulas operands;
            for (const int share : shares)
                operands.push_back(connect(relations, share, false));
            return Formula::anyOf(std::move(operands));
        }
        std::vector<int> children;
        for (const int relation : relations)
        {
            if (parent[relation] >= 0 && std::find(relations.begin(), relations.end(), parent[relation]) != relations.end())
            {
                children.push_back(relation);
            }
        }
        const int child = children[below(children.size())];
        std::vector<int> lower;
        std::vector<int> upper;
        for (const int relation : relations)
            (descendsFrom(relation, child, relations) ? lower : upper).push_back(relation);
        std::array<int, 3> budgets{static_cast<int>(lower.size()) - 1, 1, static_cast<int>(upper.size()) - 1};
        int extras = budget - minimum;
        for (const int slot : below(2) == 0 ? std::array<int, 2>{0, 2} : std::array<int, 2>{2, 0})
        {
            if (budgets[slot] > 0 && extras >= budgets[slot] && below(4) != 0)
            {
                extras -= budgets[slot];
                budgets[slot] *= 2;
            }
        }
        for (; extras > 0; --extras)
        {
            const UInt64 slot = below(3);
            if (slot == 0 && budgets[0] >= 2 * (static_cast<int>(lower.size()) - 1) && lower.size() > 1)
                ++budgets[0];
            else if (slot == 2 && budgets[2] >= 2 * (static_cast<int>(upper.size()) - 1) && upper.size() > 1)
                ++budgets[2];
            else
                ++budgets[1];
        }
        Formulas parts;
        if (lower.size() > 1)
            parts.push_back(connect(lower, budgets[0], true));
        parts.push_back(edge(child, parent[child], budgets[1], true));
        if (upper.size() > 1)
            parts.push_back(connect(upper, budgets[2], true));
        return Formula::allOf(std::move(parts));
    }

    Formula edge(int left, int right, int budget, bool disjunction)
    {
        std::vector<int> joins;
        for (int i = 0; i < budget; ++i)
            joins.push_back(addJoin(left, right));
        return randomFormula(joins, !disjunction, 3);
    }

    Formula withSelections(const Formula & condition, int count)
    {
        const int joins = drawn_query.predicateCount();
        std::vector<std::vector<int>> attached(joins);
        while (count > 0)
        {
            const int size = std::min(count, 2 + static_cast<int>(below(3)));
            const int join = static_cast<int>(below(static_cast<UInt64>(joins)));
            const RelationSet relations = drawn_query.predicates[join].relations;
            std::vector<int> group;
            for (int i = 0; i < size; ++i)
            {
                const int first = lowestMember(relations);
                const int second = lowestMember(static_cast<RelationSet>(relations & (relations - 1)));
                group.push_back(addSelection(below(2) == 0 ? first : second));
            }
            attached[join].insert(attached[join].end(), group.begin(), group.end());
            count -= size;
        }
        Formulas nested(joins, Formula::allOf({}));
        for (int join = 0; join < joins; ++join)
        {
            if (!attached[join].empty())
                nested[join] = randomFormula(attached[join], below(2) == 0, 3);
        }
        return attach(condition, attached, nested);
    }

    static Formula attach(const Formula & formula, const std::vector<std::vector<int>> & attached, const Formulas & nested)
    {
        if (formula.getKind() == Formula::Kind::Predicate)
        {
            const int predicate = formula.getPredicateIndex();
            if (predicate >= static_cast<int>(attached.size()) || attached[predicate].empty())
                return formula;
            return Formula::allOf({formula, nested[predicate]});
        }
        Formulas operands;
        for (const Formula & operand : formula.getOperands())
            operands.push_back(attach(operand, attached, nested));
        return combine(formula.getKind() == Formula::Kind::And, std::move(operands));
    }

    int predicate_count;
    UInt64 seed;
    std::mt19937_64 structure_random;
    Query drawn_query;
    std::vector<int> parent;
    std::vector<int> twin_of;
    int fewer_relations = 0;
};

inline Query generateNestedQuery(NestedFamily family, int predicate_count, UInt64 seed)
{
    return NestedQueryGenerator(predicate_count, seed).generate(family);
}

}
