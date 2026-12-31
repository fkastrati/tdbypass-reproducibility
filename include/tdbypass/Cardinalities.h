#pragma once

#include <algorithm>
#include <array>

#include <tdbypass/Bits.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

/// Looks up the products of cardinalities and selectivities in tables for groups of relations and predicates.
class Cardinalities
{
public:
    explicit Cardinalities(const Query & query)
        : relation_groups((query.relationCount() + relations_per_group - 1) / relations_per_group)
        , predicate_groups((query.predicateCount() + predicates_per_group - 1) / predicates_per_group)
    {
        if constexpr (!tabulated)
            return;
        for (int group = 0; group < relation_groups; ++group)
        {
            auto & products = relation_products[group];
            products[0] = 1.0;
            const int first = group * relations_per_group;
            const int count = std::min(relations_per_group, query.relationCount() - first);
            for (int member = 0; member < count; ++member)
            {
                extend(&products[0], member, query.relations[first + member].cardinality);
            }
        }
        for (int group = 0; group < predicate_groups; ++group)
        {
            const int first = group * predicates_per_group;
            const int count = std::min(predicates_per_group, query.predicateCount() - first);
            for (unsigned satisfied = 0; satisfied < 1u << count; ++satisfied)
            {
                double * products = &predicate_products[group][satisfied << predicates_per_group];
                products[0] = 1.0;
                for (int member = 0; member < count; ++member)
                {
                    const double selectivity = query.predicates[first + member].selectivity;
                    extend(products, member, (satisfied >> member & 1) != 0 ? selectivity : 1.0 - selectivity);
                }
            }
        }
    }

    double rows(const Query & query, RelationSet relations, PredicateSet inside, PredicateSet satisfied) const
    {
        if constexpr (!tabulated)
            return rowsWithoutTables(query, relations, inside, satisfied);
        double rows = 1.0;
        for (int group = 0; group < relation_groups; ++group)
            rows *= relation_products[group][relationsIn(relations, group)];
        for (int group = 0; group < predicate_groups; ++group)
        {
            rows *= predicate_products[group][predicatesIn(inside, group) | predicatesIn(satisfied, group) << predicates_per_group];
        }
        return rows;
    }

    static double rowsWithoutTables(const Query & query, RelationSet relations, PredicateSet inside, PredicateSet satisfied)
    {
        double rows = 1.0;
        if constexpr (!tabulated)
        {
            for (int relation : members(relations))
                rows *= query.relations[relation].cardinality;
            for (int predicate : members(inside))
            {
                const double selectivity = query.predicates[predicate].selectivity;
                const double factors[2] = {1.0 - selectivity, selectivity};
                rows *= factors[static_cast<int>(satisfied >> predicate) & 1];
            }
            return rows;
        }
        for (int group = 0; group * relations_per_group < query.relationCount(); ++group)
        {
            rows *= productOfRelations(query, group, relationsIn(relations, group));
        }
        for (int group = 0; group * predicates_per_group < query.predicateCount(); ++group)
        {
            rows *= productOfPredicates(query, group, predicatesIn(inside, group), predicatesIn(satisfied, group));
        }
        return rows;
    }

private:
    static constexpr bool tabulated = sizeof(PredicateSet) <= 4;
    static constexpr int relations_per_group = 8;
    static constexpr int predicates_per_group = 4;

    static unsigned relationsIn(RelationSet relations, int group)
    {
        return static_cast<unsigned>(relations >> (group * relations_per_group)) & ((1u << relations_per_group) - 1);
    }

    static unsigned predicatesIn(PredicateSet predicates, int group)
    {
        return static_cast<unsigned>(predicates >> (group * predicates_per_group)) & ((1u << predicates_per_group) - 1);
    }

    static void extend(double * products, int member, double factor)
    {
        const int half = 1 << member;
        for (int subset = 0; subset < half; ++subset)
            products[half + subset] = products[subset] * factor;
    }

    static double productOfRelations(const Query & query, int group, unsigned chosen)
    {
        double product = 1.0;
        for (int member : members(chosen))
            product *= query.relations[group * relations_per_group + member].cardinality;
        return product;
    }

    static double productOfPredicates(const Query & query, int group, unsigned inside, unsigned satisfied)
    {
        double product = 1.0;
        for (int member : members(inside))
        {
            const double selectivity = query.predicates[group * predicates_per_group + member].selectivity;
            product *= (satisfied >> member & 1) != 0 ? selectivity : 1.0 - selectivity;
        }
        return product;
    }

    int relation_groups;
    int predicate_groups;
    static constexpr int max_relation_groups = tabulated ? (MAX_RELATIONS + relations_per_group - 1) / relations_per_group : 0;
    static constexpr int max_predicate_groups = tabulated ? (MAX_PREDICATES + predicates_per_group - 1) / predicates_per_group : 0;
    std::array<std::array<double, 1 << relations_per_group>, max_relation_groups> relation_products;
    std::array<std::array<double, 1 << (2 * predicates_per_group)>, max_predicate_groups> predicate_products;
};

}
