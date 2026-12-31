#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/Bundle.h>
#include <tdbypass/ColumnUse.h>
#include <tdbypass/CostModel.h>
#include <tdbypass/Expression.h>
#include <tdbypass/MemoTable.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

/// Every bundle chooses its next condition independently of the others; a false join forms the complement [Steinbrunn95].
template <typename Costs = CostModel>
class OPT
{
public:
    explicit OPT(const Query & query_, Costs costs_ = {})
        : query(query_)
        , costs(costs_)
        , expression(query_.condition, query_.predicateCount())
        , columns(query_)
    {
    }

    double optimize()
    {
        const Bundle root{expression.getInitial(), Streams(query)};
        if (root.residual.isConstant())
        {
            return root.residual.isTrue() ? root.streams.completionCost(query, costs) : 0.0;
        }
        search({root}, 0.0);
        return best_cost;
    }

private:
    using Streams = BasicBundle<FalseJoin::Complement>;

    struct Bundle
    {
        Residual residual;
        Streams streams;
    };

    using Bundles = std::vector<Bundle>;

    void search(const Bundles & bundles, double cost)
    {
        if (bundles.empty())
        {
            best_cost = std::min(best_cost, cost);
            return;
        }
        Bundles next;
        next.reserve(2 * bundles.size());
        choose(bundles, 0, next, cost);
    }

    void choose(const Bundles & bundles, size_t index, Bundles & next, double cost)
    {
        if (index == bundles.size())
        {
            search(next, cost);
            return;
        }
        const Bundle & bundle = bundles[index];
        const size_t kept = next.size();
        for (int predicate : members(expression.outstanding(bundle.residual)))
        {
            const auto [on_true, on_false] = carried(bundle.residual, bundle.streams, predicate);
            double with = cost + bundle.streams.evaluationCost(query, costs, predicate, on_true);
            for (const bool value : {true, false})
            {
                const Residual residual = expression.assign(bundle.residual, predicate, value);
                if (residual.isFalse())
                    continue;
                if (!value)
                    with += bundle.streams.falseOutputCost(query, costs, predicate, on_true, on_false);
                const Streams streams = bundle.streams.after(query, predicate, value);
                if (residual.isTrue())
                {
                    with += streams.completionCost(query, costs);
                }
                else
                {
                    next.push_back({residual, streams});
                }
            }
            choose(bundles, index + 1, next, with);
            next.erase(next.begin() + static_cast<std::ptrdiff_t>(kept), next.end());
        }
    }

    std::pair<Carried, Carried> carried(Residual residual, const Streams & streams, int predicate) const
    {
        const MapSet available = streams.getAvailable() | query.predicates[predicate].maps;
        const auto on = [&](bool value)
        {
            const Residual next = expression.assign(residual, predicate, value);
            return next.isFalse() ? Carried{} : columns.carried(expression.outstanding(next) | streams.getPending(), available);
        };
        return {on(true), on(false)};
    }

    const Query & query;
    Costs costs;
    BooleanExpression expression;
    ColumnUse columns;
    double best_cost = NO_PLAN;
};

/// All bundles introduce the conditions in the same order, and all n! orders are tried [Steinbrunn95].
template <typename Costs = CostModel>
class FIX
{
public:
    explicit FIX(const Query & query_, Costs costs_ = {})
        : query(query_)
        , costs(costs_)
        , expression(query_.condition, query_.predicateCount())
        , columns(query_)
    {
    }

    double optimize()
    {
        const Stream root{expression.getInitial(), Streams(query)};
        if (root.residual.isConstant())
        {
            return root.residual.isTrue() ? root.bundle.completionCost(query, costs) : 0.0;
        }
        const auto all_predicates = static_cast<PredicateSet>((UInt64{1} << query.predicateCount()) - 1);
        search({root}, all_predicates, 0.0);
        return best_cost;
    }

    const std::vector<int> & getBestOrder() const { return best_order; }

private:
    using Streams = BasicBundle<FalseJoin::Complement>;

    struct Stream
    {
        Residual residual;
        Streams bundle;
    };

    using StreamList = std::vector<Stream>;

    void search(const StreamList & streams, PredicateSet unused, double cost)
    {
        if (streams.empty())
        {
            if (cost < best_cost)
            {
                best_cost = cost;
                best_order = order;
            }
            return;
        }
        for (int predicate : members(unused))
        {
            double next_cost = cost;
            const StreamList next = introduce(streams, predicate, next_cost);
            order.push_back(predicate);
            search(next, unused & ~predicateBit(predicate), next_cost);
            order.pop_back();
        }
    }

    StreamList introduce(const StreamList & streams, int predicate, double & cost)
    {
        StreamList next;
        for (const Stream & stream : streams)
        {
            if ((expression.outstanding(stream.residual) & predicateBit(predicate)) == 0)
            {
                next.push_back(stream);
                continue;
            }
            const auto [on_true, on_false] = carried(stream.residual, stream.bundle, predicate);
            cost += stream.bundle.evaluationCost(query, costs, predicate, on_true);
            for (const bool value : {true, false})
            {
                const Residual residual = expression.assign(stream.residual, predicate, value);
                if (residual.isFalse())
                    continue;
                if (!value)
                    cost += stream.bundle.falseOutputCost(query, costs, predicate, on_true, on_false);
                const Streams bundle = stream.bundle.after(query, predicate, value);
                if (residual.isTrue())
                {
                    cost += bundle.completionCost(query, costs);
                    continue;
                }
                next.push_back({residual, bundle});
            }
        }
        return next;
    }

    std::pair<Carried, Carried> carried(Residual residual, const Streams & streams, int predicate) const
    {
        const MapSet available = streams.getAvailable() | query.predicates[predicate].maps;
        const auto on = [&](bool value)
        {
            const Residual next = expression.assign(residual, predicate, value);
            return next.isFalse() ? Carried{} : columns.carried(expression.outstanding(next) | streams.getPending(), available);
        };
        return {on(true), on(false)};
    }

    const Query & query;
    Costs costs;
    BooleanExpression expression;
    ColumnUse columns;
    std::vector<int> order;
    std::vector<int> best_order;
    double best_cost = NO_PLAN;
};

}
