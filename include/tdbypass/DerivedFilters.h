#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/Expression.h>
#include <tdbypass/MemoTable.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

inline constexpr int MAX_DERIVED_FILTERS = 32;

/// A filter on one relation implied by an OR that spans several relations, as DuckDB's JoinDependentFilterRule derives it.
struct DerivedFilter
{
    Formula formula;
    PredicateSet predicates = 0;
    int relation = -1;
    std::string text;
};

/// At most 32 - n filters, which share a word of the memo key with the n implied predicates.
class DerivedFilters
{
public:
    explicit DerivedFilters(const Query & query_)
        : query(query_)
        , limit(std::min(MAX_DERIVED_FILTERS, MAX_PREDICATES - query_.predicateCount()))
    {
        Formulas conjuncts;
        flatten(query_.condition, Formula::Kind::And, conjuncts);
        for (const Formula & conjunct : conjuncts)
        {
            if (conjunct.getKind() != Formula::Kind::Or || std::popcount(relationsOf(conjunct)) < 2)
                continue;
            Formulas operands;
            flatten(conjunct, Formula::Kind::Or, operands);
            derive(operands);
        }
    }

    int size() const { return static_cast<int>(filters.size()); }

    const DerivedFilter & operator[](int index) const { return filters[index]; }

    template <typename Costs>
    double costPerTuple(int index, MapSet available, const Costs & costs, double column)
    {
        const auto key = std::tuple{index, available, column};
        if (const auto known = known_costs.find(key); known != known_costs.end())
            return known->second;
        Decided decided;
        const double cost = decide(filters[index].formula, 0, 0, available, costs, column, decided);
        known_costs.emplace(key, cost);
        return cost;
    }

private:
    using Decided = std::unordered_map<UInt64, double>;

    static void flatten(const Formula & formula, Formula::Kind connective, Formulas & parts)
    {
        if (formula.getKind() != connective)
        {
            parts.push_back(formula);
            return;
        }
        for (const Formula & operand : formula.getOperands())
            flatten(operand, connective, parts);
    }

    RelationSet relationsOf(const Formula & formula) const
    {
        if (formula.getKind() == Formula::Kind::Predicate)
            return query.predicates[formula.getPredicateIndex()].relations;
        RelationSet relations = 0;
        for (const Formula & operand : formula.getOperands())
            relations |= relationsOf(operand);
        return relations;
    }

    PredicateSet predicatesOf(const Formula & formula) const
    {
        if (formula.getKind() == Formula::Kind::Predicate)
            return predicateBit(formula.getPredicateIndex());
        PredicateSet predicates = 0;
        for (const Formula & operand : formula.getOperands())
            predicates |= predicatesOf(operand);
        return predicates;
    }

    void derive(const Formulas & operands)
    {
        std::vector<std::vector<Formulas>> local(operands.size(), std::vector<Formulas>(query.relationCount()));
        for (size_t i = 0; i < operands.size(); ++i)
        {
            Formulas conjuncts;
            flatten(operands[i], Formula::Kind::And, conjuncts);
            for (const Formula & conjunct : conjuncts)
            {
                const RelationSet relations = relationsOf(conjunct);
                if (std::popcount(relations) == 1)
                    local[i][lowestMember(relations)].push_back(conjunct);
            }
        }
        std::vector<std::string> names;
        for (const Predicate & predicate : query.predicates)
            names.push_back(predicate.name);
        for (int relation = 0; relation < query.relationCount(); ++relation)
        {
            Formulas alternatives;
            for (const auto & per_operand : local)
            {
                if (per_operand[relation].empty())
                    break;
                alternatives.push_back(
                    per_operand[relation].size() == 1 ? per_operand[relation].front() : Formula::allOf(per_operand[relation]));
            }
            if (alternatives.size() != operands.size() || size() == limit)
                continue;
            Formula formula = Formula::anyOf(std::move(alternatives));
            std::string text = formula.toString(names);
            const bool known = std::any_of(filters.begin(), filters.end(), [&](const DerivedFilter & other) { return other.text == text; });
            if (!known)
                filters.push_back({formula, predicatesOf(formula), relation, std::move(text)});
        }
    }

    template <typename Costs>
    double decide(
        const Formula & formula,
        PredicateSet assigned,
        PredicateSet satisfied,
        MapSet available,
        const Costs & costs,
        double column,
        Decided & decided) const
    {
        const Formula::Evaluation state = formula.evaluate(assigned, satisfied);
        if (state.value)
            return 0.0;
        const UInt64 key = UInt64{assigned} << 32 | satisfied;
        if (const auto known = decided.find(key); known != decided.end())
            return known->second;
        double best = std::numeric_limits<double>::infinity();
        for (int predicate : members(state.outstanding))
        {
            const Predicate & evaluated = query.predicates[predicate];
            const MapSet maps = evaluated.maps;
            double total = costs.selection(1.0, evaluated);
            for (int added : members(static_cast<MapSet>(maps & ~available)))
            {
                total += query.maps[added].column ? column : costs.map(1.0, query.maps[added]);
            }
            const PredicateSet bit = predicateBit(predicate);
            const auto next = static_cast<MapSet>(available | maps);
            total += evaluated.selectivity * decide(formula, assigned | bit, satisfied | bit, next, costs, column, decided)
                + (1.0 - evaluated.selectivity) * decide(formula, assigned | bit, satisfied, next, costs, column, decided);
            best = std::min(best, total);
        }
        decided.emplace(key, best);
        return best;
    }

    const Query & query;
    int limit;
    std::vector<DerivedFilter> filters;
    std::map<std::tuple<int, MapSet, double>, double> known_costs;
};

}
