#pragma once

#include <algorithm>
#include <array>
#include <cmath>

#include <tdbypass/Query.h>

namespace tdbypass
{

/** Units of an integer comparison on one row. The constants of hash joins, unions and column values are measured in
  * DuckDB; a buffered row costs as in PostgreSQL's cost_material. */
struct CostModel
{
    double hash_build = 10.7;
    double hash_probe = 2.9;
    /// Computing one side of a hash key costs half the key's evaluation cost.
    double key = 0.5;
    double match = 4.2;
    double compare = 2.4;
    double guard = 1.0;
    /// A tag is a bit in its slice's bitmap. The overhead of tagged execution is measured [Kim and Madden, SIGMOD 2024, Sec. 5.1].
    double tag = 0.25;
    double tag_overhead = 1.1;
    double combine = 1.0;
    double output = 0.5;
    double materialize = 0.5;
    /// Per input row of a union that removes duplicates: 70 to 90 measured for 5 to 100 million rows.
    double distinct = 70.0;
    /// A scan reads a column at `scan_read` per row; a map fetches a value by its RID at `fetch`.
    double scan_read = 0.6;
    double fetch = 0.6;
    /// A hash join stores a build value at `build_value`, copies it at `gather` per match, and a probe value at `probe_value`.
    double build_value = 1.15;
    double gather = 2.3;
    double probe_value = 0.6;
    double materialize_value = 2.2;
    double output_value = 2.9;

    double selection(double rows, const Predicate & predicate) const { return rows * predicate.evaluation_cost; }

    double map(double rows, const MapOperator & added) const { return rows * added.cost; }

    double column(double rows) const { return fetch * rows; }

    double mapOrColumn(double rows, const MapOperator & added) const
    {
        return rows * (added.cost + fetch * static_cast<double>(added.column));
    }

    /// Builds on the smaller input. `keys` is the sum of the evaluation costs of the `count` keys.
    double hashJoin(double left_rows, double right_rows, double matches, double keys, int count) const
    {
        return hash_build * std::min(left_rows, right_rows) + hash_probe * std::max(left_rows, right_rows)
            + key * keys * (left_rows + right_rows) + matches * (match + compare * (count - 1));
    }

    double nestedLoop(double left_rows, double right_rows, double per_pair) const
    {
        return materialize * std::min(left_rows, right_rows) + left_rows * right_rows * (combine + per_pair);
    }

    /// Tests `count` pending literals on every match, or computes their sides per input row and compares them, whichever is cheaper.
    double guards(double left_rows, double right_rows, double matches, double cost, int count) const
    {
        if (count == 0)
            return 0.0;
        return std::min(guard * cost * matches, key * cost * (left_rows + right_rows) + compare * count * matches);
    }

    static bool tied(double a, double b) { return std::abs(a - b) <= 1e-9 * std::max(std::abs(a), std::abs(b)); }

    double hashPayload(double left_rows, double right_rows, double matches, double left_width, double right_width) const
    {
        return payload(build_value, left_rows, right_rows, matches, left_width, right_width);
    }

    double loopPayload(double left_rows, double right_rows, double matches, double left_width, double right_width) const
    {
        return payload(materialize_value, left_rows, right_rows, matches, left_width, right_width);
    }

    /// Without a branch, since the smaller input cannot be predicted.
    double payload(double store, double left_rows, double right_rows, double matches, double left_width, double right_width) const
    {
        const bool left_stored = left_rows < right_rows;
        const double stored = left_stored ? left_width : right_width;
        const double streamed = left_stored ? right_width : left_width;
        const double smaller = std::min(left_rows, right_rows);
        const double larger = std::max(left_rows, right_rows);
        const double cost = store * smaller * stored + matches * (gather * stored + probe_value * streamed);
        const double other = store * larger * streamed + matches * (gather * streamed + probe_value * stored);
        return std::min(cost, tied(left_rows, right_rows) ? other : cost);
    }

    double semijoinPayload(double kept_rows, double other_rows, double stored, double copied) const
    {
        const double built = build_value * kept_rows * stored + gather * copied;
        const double probed = probe_value * copied;
        if (!tied(kept_rows, other_rows))
            return kept_rows < other_rows ? built : probed;
        return std::min(built, probed);
    }

    /// hashJoin plus hashPayload or nestedLoop plus loopPayload, whichever is cheaper, with the common parts computed once.
    [[gnu::always_inline]] double join(
        double left_rows,
        double right_rows,
        double matches,
        double pending,
        int pending_count,
        const Predicate & predicate,
        double left_width,
        double right_width) const
    {
        const double stored = left_rows < right_rows ? left_width : right_width;
        const double streamed = left_width + right_width - stored;
        const double smaller = std::min(left_rows, right_rows);
        const double larger = std::max(left_rows, right_rows);
        const double hashed
            = hash_build * smaller + hash_probe * larger + key * predicate.evaluation_cost * (left_rows + right_rows) + matches * match;
        const double looped = materialize * smaller + left_rows * right_rows * (combine + predicate.evaluation_cost);
        const double copied = matches * (gather * stored + probe_value * streamed);
        double cost
            = std::min(hashed + (build_value * smaller * stored + copied), looped + (materialize_value * smaller * stored + copied));
        if (larger - smaller <= 1e-9 * larger) [[unlikely]]
        {
            const double exchanged = matches * (gather * streamed + probe_value * stored);
            cost = std::min(
                {cost,
                 hashed + (build_value * larger * streamed + exchanged),
                 looped + (materialize_value * larger * streamed + exchanged)});
        }
        return pending_count == 0 ? cost : cost + guards(left_rows, right_rows, matches, pending, pending_count);
    }

    double completion(double candidates, double tests, double emitted, double buffered) const
    {
        return combine * candidates + guard * tests + output * emitted + materialize * buffered;
    }

    double values(double emitted, int projected, double buffered_values) const
    {
        return output_value * emitted * projected + materialize_value * buffered_values;
    }
};

/// The entry behind the last possible map is free, for a search that finds no further map.
class MapPrices
{
public:
    struct Price
    {
        double per_tuple;
        int relation;
    };

    template <typename Costs>
    MapPrices(const Query & query, const Costs & costs)
    {
        for (int map = 0; map < query.mapCount(); ++map)
        {
            prices[map] = {costs.mapOrColumn(1.0, query.maps[map]), query.maps[map].relation};
        }
        prices[MAX_MAPS] = {0.0, 0};
    }

    const Price & operator[](int map) const { return prices[map]; }

private:
    std::array<Price, MAX_MAPS + 1> prices;
};

}
