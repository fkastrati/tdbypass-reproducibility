#pragma once

namespace tdbypass
{

struct PruningOptions
{
    bool cost_bounding = false;
    bool failed_budgets = false;
    bool rising_budget = false;
    bool lower_bounds = false;
    bool reservation = false;
    bool symmetry = false;
    bool initial_upper_bound = false;

    constexpr bool isConsistent() const
    {
        const bool needs_budgets = failed_budgets || lower_bounds || initial_upper_bound;
        return (cost_bounding || !needs_budgets) && (failed_budgets || !rising_budget) && (lower_bounds || !reservation);
    }

    constexpr bool operator==(const PruningOptions &) const = default;
};

/// Extensions of TDBypass, each enabled at compile time. Vanilla TDBypass has none.
struct Extensions
{
    bool complements = false;
    bool local_units = false;
    bool join_units = false;
    bool composite_joins = false;
    bool derived_filters = false;
    bool cross_products = false;
    bool implications = false;
    bool counting_semijoins = false;

    constexpr bool anyUnits() const { return local_units || join_units || composite_joins; }

    constexpr bool operator==(const Extensions &) const = default;
};

namespace extensions
{

inline constexpr Extensions VANILLA{};
inline constexpr Extensions SUBPLAN_SHARING{.local_units = true, .join_units = true};
inline constexpr Extensions IMPLICATIONS{.implications = true};
inline constexpr Extensions COUNTING_SEMIJOINS{.counting_semijoins = true};
/// Every extension except counting semijoins.
inline constexpr Extensions ALL{
    .complements = true,
    .local_units = true,
    .join_units = true,
    .composite_joins = true,
    .derived_filters = true,
    .cross_products = true,
    .implications = true};

}

namespace pruning
{

inline constexpr PruningOptions MEMOIZATION_ONLY{};
inline constexpr PruningOptions COST_BOUNDING{.cost_bounding = true};
inline constexpr PruningOptions FAILED_BUDGETS{.cost_bounding = true, .failed_budgets = true};
inline constexpr PruningOptions RISING_BUDGET{.cost_bounding = true, .failed_budgets = true, .rising_budget = true};
inline constexpr PruningOptions LOWER_BOUNDS{.cost_bounding = true, .failed_budgets = true, .lower_bounds = true};
inline constexpr PruningOptions RESERVATION{.cost_bounding = true, .failed_budgets = true, .lower_bounds = true, .reservation = true};
inline constexpr PruningOptions SYMMETRY{
    .cost_bounding = true, .failed_budgets = true, .lower_bounds = true, .reservation = true, .symmetry = true};
inline constexpr PruningOptions FULL{
    .cost_bounding = true,
    .failed_budgets = true,
    .lower_bounds = true,
    .reservation = true,
    .symmetry = true,
    .initial_upper_bound = true};
/// Optional: with cached lower bounds, the rising budget makes the search slower.
inline constexpr PruningOptions FULL_RISING_BUDGET{
    .cost_bounding = true,
    .failed_budgets = true,
    .rising_budget = true,
    .lower_bounds = true,
    .reservation = true,
    .symmetry = true,
    .initial_upper_bound = true};

}

}
