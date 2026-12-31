#pragma once

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <tdbypass/ColumnUse.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

/// The joins J connect A, B and further relations. The gates p, r and p_i compare A with B, all other predicates A with the large D.
enum class KeyFamily
{
    /// J and OR_i (p_i and q_i).
    KeysOrOfAnds,
    /// J and ((p and e) or (r and f)) and AND_i (p_i or q_i).
    KeysAndOfOrs,
    /// J and ((p and e) or (r and f and AND_i (x_i or y_i) and OR_i (u_i and v_i))).
    KeysNested
};

class KeyQueryGenerator
{
public:
    KeyQueryGenerator(int predicate_count_, UInt64 seed)
        : predicate_count(predicate_count_)
        , random(seed)
    {
    }

    Query generate(KeyFamily family)
    {
        query = Query{};
        for (const double cardinality : {pick({1e2, 3e2, 1e3, 3e3, 1e4}), pick({1e2, 3e2, 1e3, 3e3, 1e4}), pick({3e4, 1e5})})
        {
            query.relations.push_back({std::string(1, "ABD"[query.relations.size()]), cardinality});
        }
        Formulas joins{Formula::predicate(add("J", relation_b))};
        for (int relation = 3; relation < (predicate_count + 2) / 2; ++relation)
        {
            query.relations.push_back({"C" + std::to_string(relation - 2), pick({1e2, 3e2, 1e3, 3e3, 1e4})});
            const auto joined = static_cast<int>(below(static_cast<UInt64>(relation - 1)));
            joins.push_back(Formula::predicate(add("J", joined < relation_d ? joined : joined + 1, relation)));
        }
        atom_count = predicate_count - static_cast<int>(joins.size());
        switch (family)
        {
            case KeyFamily::KeysOrOfAnds:
                joins.push_back(orOfAnds(atom_count));
                query.condition = Formula::allOf(std::move(joins));
                break;
            case KeyFamily::KeysAndOfOrs: query.condition = andOfOrs(std::move(joins)); break;
            case KeyFamily::KeysNested: query.condition = nested(std::move(joins)); break;
        }
        return query;
    }

private:
    static constexpr int relation_a = 0;
    static constexpr int relation_b = 1;
    static constexpr int relation_d = 2;

    UInt64 below(UInt64 bound) { return random() % bound; }

    double pick(std::initializer_list<double> values) { return *(values.begin() + below(values.size())); }

    /// Keys match at most one row of the larger relation; gates keep 5 to 95% of the pairs.
    int add(const std::string & name, int other, int from = relation_a)
    {
        const auto relations = static_cast<RelationSet>(relationBit(from) | relationBit(other));
        const bool gate = name == "g";
        const double rows = std::max(query.relations[from].cardinality, query.relations[other].cardinality);
        const double selectivity = gate ? 0.05 + 0.01 * static_cast<double>(below(91)) : pick({0.01, 0.1, 0.3, 1.0}) / rows;
        const double cost = pick({1, 2, 5, 10, 20, 50, 100, 200, 500, 1000});
        query.predicates.push_back({name + std::to_string(query.predicates.size()), relations, selectivity, cost});
        return query.predicateCount() - 1;
    }

    Formula gate() { return Formula::predicate(add("g", relation_b)); }

    Formula key() { return Formula::predicate(add("k", relation_d)); }

    static Formula combine(bool conjunction, Formulas operands)
    {
        if (operands.size() == 1)
            return operands.front();
        return conjunction ? Formula::allOf(std::move(operands)) : Formula::anyOf(std::move(operands));
    }

    template <typename First, typename Second>
    Formula pairs(int atoms, bool inner_conjunction, First first, Second second)
    {
        Formulas groups;
        for (int left = atoms; left >= 2; left -= 2)
        {
            Formulas pair{first(), second()};
            if (left == 3)
                pair.push_back(second());
            groups.push_back(combine(inner_conjunction, std::move(pair)));
            if (left == 3)
                break;
        }
        if (atoms == 1)
            groups.push_back(second());
        return combine(!inner_conjunction, std::move(groups));
    }

    Formula orOfAnds(int atoms)
    {
        return pairs(atoms, true, [this] { return gate(); }, [this] { return key(); });
    }

    /// (p and e) or (r and f), with fewer atoms (e or f) or ((p and e) or f).
    Formula branches(int atoms, Formulas requirements = {})
    {
        if (atoms <= 2)
            return Formula::anyOf({key(), key()});
        Formula first = Formula::allOf({gate(), key()});
        if (atoms == 3)
            return Formula::anyOf({std::move(first), key()});
        Formulas second{gate(), key()};
        for (Formula & requirement : requirements)
            second.push_back(std::move(requirement));
        return Formula::anyOf({std::move(first), Formula::allOf(std::move(second))});
    }

    Formula andOfOrs(Formulas operands)
    {
        const int rest = atom_count;
        operands.push_back(branches(std::min(rest, 4)));
        if (rest > 4)
            operands.push_back(pairs(rest - 4, false, [this] { return gate(); }, [this] { return key(); }));
        return Formula::allOf(std::move(operands));
    }

    Formula nested(Formulas operands)
    {
        const int rest = atom_count;
        if (rest <= 4)
        {
            operands.push_back(branches(rest));
            return Formula::allOf(std::move(operands));
        }
        const int extra = rest - 4;
        const int half = extra / 2;
        const int alternatives = 2 * ((half + 1) / 2);
        const int requirements = extra - alternatives;
        Formulas parts;
        if (requirements > 0)
            parts.push_back(pairs(requirements, false, [this] { return key(); }, [this] { return key(); }));
        if (alternatives > 0)
            parts.push_back(pairs(alternatives, true, [this] { return key(); }, [this] { return key(); }));
        operands.push_back(branches(4, std::move(parts)));
        return Formula::allOf(std::move(operands));
    }

    int predicate_count;
    int atom_count = 0;
    std::mt19937_64 random;
    Query query;
};

inline Query generateKeyQuery(KeyFamily family, int predicate_count, UInt64 seed)
{
    Query query = KeyQueryGenerator(predicate_count, seed).generate(family);
    addColumns(query, seed);
    return query;
}

}
