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

/// J and (q or E), Sec. 5.3: J joins A and B, q joins A or B with C, and E nests selections on A and B. Only A and B are projected.
class ExistsQueryGenerator
{
public:
    ExistsQueryGenerator(int predicate_count_, UInt64 seed)
        : predicate_count(predicate_count_)
        , random(seed)
    {
    }

    Query generate()
    {
        query = Query{};
        for (const double cardinality : {pick({1e2, 3e2, 1e3, 3e3, 1e4}), pick({1e2, 3e2, 1e3, 3e3, 1e4}), pick({1e4, 1e5, 1e6})})
        {
            query.relations.push_back({std::string(1, "ABC"[query.relations.size()]), cardinality});
        }
        query.projected = relationBit(relation_a) | relationBit(relation_b);
        const double pair = std::max(query.relations[relation_a].cardinality, query.relations[relation_b].cardinality);
        const Formula join
            = Formula::predicate(add("J", relationBit(relation_a) | relationBit(relation_b), pick({0.01, 0.1, 0.3, 1.0}) / pair));
        /// A tuple of A or B has 0.01 to 100 partners in C.
        const RelationSet probed = relationBit(below(2) == 0 ? relation_a : relation_b) | relationBit(relation_c);
        const Formula exists
            = Formula::predicate(add("q", probed, pick({0.01, 0.1, 1.0, 10.0, 100.0}) / query.relations[relation_c].cardinality));
        if (predicate_count <= 2)
        {
            query.condition = Formula::allOf({join, exists});
        }
        else
        {
            query.condition = Formula::allOf({join, Formula::anyOf({exists, nested(predicate_count - 2, below(2) == 0)})});
        }
        return query;
    }

private:
    static constexpr int relation_a = 0;
    static constexpr int relation_b = 1;
    static constexpr int relation_c = 2;

    UInt64 below(UInt64 bound) { return random() % bound; }

    double pick(std::initializer_list<double> values) { return *(values.begin() + below(values.size())); }

    int add(const std::string & name, RelationSet relations, double selectivity)
    {
        const double cost = pick({1, 2, 5, 10, 20, 50, 100, 200, 500, 1000});
        query.predicates.push_back({name + std::to_string(query.predicates.size()), relations, selectivity, cost});
        return query.predicateCount() - 1;
    }

    Formula selection()
    {
        const RelationSet relation = relationBit(below(2) == 0 ? relation_a : relation_b);
        return Formula::predicate(add("s", relation, 0.05 + 0.01 * static_cast<double>(below(91))));
    }

    Formula nested(int atoms, bool conjunction)
    {
        if (atoms == 1)
            return selection();
        const int parts = std::min(atoms, 2 + static_cast<int>(below(2)));
        std::vector<int> sizes(parts, 1);
        for (int left = atoms - parts; left > 0; --left)
            ++sizes[below(parts)];
        Formulas operands;
        for (const int size : sizes)
            operands.push_back(nested(size, !conjunction));
        return conjunction ? Formula::allOf(std::move(operands)) : Formula::anyOf(std::move(operands));
    }

    int predicate_count;
    std::mt19937_64 random;
    Query query;
};

inline Query generateExistsQuery(int predicate_count, UInt64 seed)
{
    Query query = ExistsQueryGenerator(predicate_count, seed).generate();
    addColumns(query, seed);
    return query;
}

}
