#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <tdbypass/Bits.h>

namespace tdbypass
{

class Formula;
using Formulas = std::vector<Formula>;
using FormulaPointers = std::vector<const Formula *>;

class Formula
{
public:
    enum class Kind
    {
        Predicate,
        And,
        Or
    };

    struct Evaluation
    {
        std::optional<bool> value;
        PredicateSet outstanding = 0;
    };

    static Formula predicate(int index) { return Formula{Kind::Predicate, index, {}}; }

    static Formula allOf(Formulas operands_) { return Formula{Kind::And, -1, std::move(operands_)}; }

    static Formula anyOf(Formulas operands_) { return Formula{Kind::Or, -1, std::move(operands_)}; }

    Kind getKind() const { return kind; }

    int getPredicateIndex() const { return predicate_index; }

    const Formulas & getOperands() const { return operands; }

    Evaluation evaluate(PredicateSet assigned, PredicateSet satisfied) const
    {
        if (kind == Kind::Predicate)
        {
            const PredicateSet bit = predicateBit(predicate_index);
            if (assigned & bit)
                return {(satisfied & bit) != 0, 0};
            return {std::nullopt, bit};
        }
        const bool deciding_value = kind == Kind::Or;
        PredicateSet outstanding = 0;
        for (const Formula & operand : operands)
        {
            const Evaluation evaluation = operand.evaluate(assigned, satisfied);
            if (evaluation.value == deciding_value)
                return {deciding_value, 0};
            outstanding |= evaluation.outstanding;
        }
        if (outstanding != 0)
            return {std::nullopt, outstanding};
        return {!deciding_value, 0};
    }

    template <typename SelectivityOf>
    double probability(PredicateSet assigned, PredicateSet satisfied, const SelectivityOf & selectivity_of) const
    {
        PredicateSet seen = 0;
        PredicateSet repeated = 0;
        findRepeated(seen, repeated);
        return conditionedProbability(assigned, satisfied, repeated & ~assigned, selectivity_of);
    }

    std::string canonicalForm(std::span<const int> renaming) const
    {
        if (kind == Kind::Predicate)
            return std::to_string(renaming[predicate_index]);
        std::vector<std::string> parts;
        collectFlattenedForms(kind, renaming, parts);
        if (parts.size() == 1)
            return parts.front();
        std::sort(parts.begin(), parts.end());
        std::string text = kind == Kind::And ? "(&" : "(|";
        for (const std::string & part : parts)
            text += ' ' + part;
        return text + ')';
    }

    std::string toString(std::span<const std::string> names) const
    {
        if (kind == Kind::Predicate)
            return names[predicate_index];
        std::string text = "(";
        for (size_t i = 0; i < operands.size(); ++i)
        {
            if (i > 0)
                text += kind == Kind::And ? " AND " : " OR ";
            text += operands[i].toString(names);
        }
        return text + ')';
    }

private:
    Formula(Kind kind_, int predicate_index_, Formulas operands_)
        : kind(kind_)
        , predicate_index(predicate_index_)
        , operands(std::move(operands_))
    {
    }

    void findRepeated(PredicateSet & seen, PredicateSet & repeated) const
    {
        if (kind == Kind::Predicate)
        {
            const PredicateSet bit = predicateBit(predicate_index);
            repeated |= seen & bit;
            seen |= bit;
            return;
        }
        for (const Formula & operand : operands)
            operand.findRepeated(seen, repeated);
    }

    template <typename SelectivityOf>
    double
    conditionedProbability(PredicateSet assigned, PredicateSet satisfied, PredicateSet repeated, const SelectivityOf & selectivity_of) const
    {
        if (repeated != 0)
        {
            const Evaluation residual = evaluate(assigned, satisfied);
            if (residual.value)
                return *residual.value ? 1.0 : 0.0;
            repeated &= residual.outstanding;
        }
        if (repeated == 0)
            return independentProbability(assigned, satisfied, selectivity_of);

        const int predicate = lowestMember(repeated);
        const PredicateSet bit = predicateBit(predicate);
        const double selectivity = selectivity_of(predicate);
        return selectivity * conditionedProbability(assigned | bit, satisfied | bit, repeated & ~bit, selectivity_of)
            + (1.0 - selectivity) * conditionedProbability(assigned | bit, satisfied, repeated & ~bit, selectivity_of);
    }

    template <typename SelectivityOf>
    double independentProbability(PredicateSet assigned, PredicateSet satisfied, const SelectivityOf & selectivity_of) const
    {
        if (kind == Kind::Predicate)
        {
            const PredicateSet bit = predicateBit(predicate_index);
            if (assigned & bit)
                return (satisfied & bit) != 0 ? 1.0 : 0.0;
            return selectivity_of(predicate_index);
        }
        double product = 1.0;
        for (const Formula & operand : operands)
        {
            const double probability = operand.independentProbability(assigned, satisfied, selectivity_of);
            product *= kind == Kind::And ? probability : 1.0 - probability;
        }
        return kind == Kind::And ? product : 1.0 - product;
    }

    void collectFlattenedForms(Kind connective, std::span<const int> renaming, std::vector<std::string> & parts) const
    {
        for (const Formula & operand : operands)
        {
            if (operand.kind == connective)
                operand.collectFlattenedForms(connective, renaming, parts);
            else
                parts.push_back(operand.canonicalForm(renaming));
        }
    }

    Kind kind;
    int predicate_index;
    Formulas operands;
};

struct Residual
{
    static constexpr LeafSet true_marker = LeafSet{1} << MAX_LEAVES;

    LeafSet leaves = 0;

    static constexpr Residual constant(bool value) { return Residual{value ? true_marker : 0}; }

    constexpr bool isTrue() const { return leaves == true_marker; }

    constexpr bool isFalse() const { return leaves == 0; }

    constexpr bool isConstant() const { return (leaves & ~true_marker) == 0; }

    constexpr bool operator==(const Residual &) const = default;
};

/// Compiled once: a residual is the set of leaves that still matter.
class BooleanExpression
{
public:
    BooleanExpression(const Formula & formula, int predicate_count_)
        : predicate_count(predicate_count_)
    {
        if (predicate_count_ < 0 || predicate_count_ > MAX_PREDICATES)
        {
            throw std::length_error("Predicate count exceeds the expression mask capacity");
        }
        Nodes nodes;
        Occurrences occurrences;
        if (formula.getKind() == Formula::Kind::Predicate)
        {
            nodes.push_back({true, -1, 0});
            collect(formula, 0, nodes, occurrences);
        }
        else if (const auto constant = collect(formula, -1, nodes, occurrences); constant.has_value())
        {
            initial = Residual::constant(*constant);
            return;
        }
        numberLeaves(occurrences);
        for (const Occurrence & occurrence : occurrences)
        {
            for (int node = occurrence.node; node >= 0; node = nodes[node].parent)
            {
                nodes[node].leaves_below |= occurrence.bit;
            }
        }
        indexByPredicate(nodes, occurrences);
        buildOperators(nodes, occurrences);
        initial = Residual{primary_leaves | repeated_leaves};
    }

    /// A leaf (node < 0) or an AND/OR node.
    struct Operand
    {
        LeafSet leaves;
        int node;
        int predicate;
    };

    struct Operator
    {
        bool is_conjunction = false;
        std::vector<Operand> operands;
    };

    const std::vector<Operator> & getOperators() const { return operators; }

    LeafSet getSharedLeaves() const { return shared_leaves; }

    Residual getInitial() const { return initial; }

    Residual assign(Residual residual, int predicate, bool value) const
    {
        return residual.isConstant() ? residual : assignInSteps(residual, predicate, value);
    }

    /// Two steps usually suffice; the second is taken without a branch, since it is hard to predict.
    [[gnu::always_inline]] Residual assignOutstanding(Residual residual, int predicate, bool value) const
    {
        if (residual.isConstant())
            return residual;
        const std::array<Step, 2> & step_pair = first_steps[predicate][value];
        const LeafSet first = (residual.leaves | Residual::true_marker) & ~step_pair[0].removed;
        const LeafSet second_needed = -static_cast<LeafSet>((first & step_pair[0].undecided) == 0);
        const LeafSet live = first & ~(step_pair[1].removed & second_needed);
        if ((live & step_pair[1].undecided) == 0) [[unlikely]]
            return assignInSteps(residual, predicate, value);
        return unmarked(live, value);
    }

    [[gnu::noinline]] Residual assignInSteps(Residual residual, int predicate, bool value) const
    {
        LeafSet live = residual.leaves | Residual::true_marker;
        for (UInt32 i = first_leaf[predicate]; i != first_leaf[predicate + 1]; ++i)
        {
            const Leaf & leaf = leaves[i];
            if ((live & leaf.bit) == 0)
                continue;
            const Step * step = &steps[leaf.first_step[value]];
            do
                live &= ~step->removed;
            while ((live & (step++)->undecided) == 0);
            if (live == Residual::true_marker)
                break;
        }
        return unmarked(live, value);
    }

    PredicateSet outstanding(Residual residual) const
    {
        auto predicates = static_cast<PredicateSet>(residual.leaves & primary_leaves);
        for (LeafSet repeated = residual.leaves & repeated_leaves; repeated != 0; repeated &= repeated - 1)
        {
            predicates |= predicate_of_repeated_leaf[std::countr_zero(repeated)];
        }
        return predicates;
    }

private:
    struct Node
    {
        bool is_conjunction;
        int parent;
        LeafSet leaves_below;
    };

    using Nodes = std::vector<Node>;

    struct Occurrence
    {
        int predicate;
        int node;
        LeafSet bit;
    };

    using Occurrences = std::vector<Occurrence>;

    struct Leaf
    {
        LeafSet bit;
        std::array<UInt32, 2> first_step;
    };

    /// Removes the leaves of the ancestors that a leaf decides, up to the first one that it does not decide.
    struct Step
    {
        LeafSet removed;
        LeafSet undecided;
    };

    static Residual unmarked(LeafSet live, bool value)
    {
        return Residual{value && live == Residual::true_marker ? live : live ^ Residual::true_marker};
    }

    std::optional<bool> collect(const Formula & formula, int parent, Nodes & nodes, Occurrences & occurrences) const
    {
        if (formula.getKind() == Formula::Kind::Predicate)
        {
            const int predicate = formula.getPredicateIndex();
            if (predicate < 0 || predicate >= predicate_count)
            {
                throw std::invalid_argument("Formula refers to an unknown predicate");
            }
            occurrences.push_back({predicate, parent, 0});
            return std::nullopt;
        }
        const auto first_node = nodes.size();
        const auto first_occurrence = occurrences.size();
        const bool decisive_value = formula.getKind() == Formula::Kind::Or;
        bool has_nonconstant_operand = false;
        bool has_decisive_operand = false;
        nodes.push_back({formula.getKind() == Formula::Kind::And, parent, 0});
        for (const Formula & operand : formula.getOperands())
        {
            const auto constant = collect(operand, static_cast<int>(first_node), nodes, occurrences);
            if (!constant.has_value())
                has_nonconstant_operand = true;
            else if (*constant == decisive_value)
                has_decisive_operand = true;
        }
        if (has_nonconstant_operand && !has_decisive_operand)
            return std::nullopt;
        nodes.resize(first_node);
        occurrences.resize(first_occurrence);
        return has_decisive_operand ? decisive_value : !decisive_value;
    }

    void numberLeaves(Occurrences & occurrences)
    {
        if (occurrences.size() > predicate_of_repeated_leaf.size())
        {
            throw std::length_error("TDBypass supports at most " + std::to_string(MAX_LEAVES) + " live predicate occurrences");
        }
        LeafSet used_predicates = 0;
        for (const Occurrence & occurrence : occurrences)
            used_predicates |= predicateBit(occurrence.predicate);
        LeafSet free_leaves = ~(Residual::true_marker | used_predicates);
        for (Occurrence & occurrence : occurrences)
        {
            const PredicateSet predicate = predicateBit(occurrence.predicate);
            if ((primary_leaves & predicate) == 0)
            {
                occurrence.bit = predicate;
                primary_leaves |= predicate;
            }
            else
            {
                const int index = std::countr_zero(free_leaves);
                occurrence.bit = LeafSet{1} << index;
                free_leaves ^= occurrence.bit;
                repeated_leaves |= occurrence.bit;
                predicate_of_repeated_leaf[index] = predicate;
            }
        }
    }

    void indexByPredicate(const Nodes & nodes, const Occurrences & occurrences)
    {
        first_leaf.assign(predicate_count + 1, 0);
        for (int predicate = 0; predicate < predicate_count; ++predicate)
        {
            first_leaf[predicate] = static_cast<UInt32>(leaves.size());
            for (const Occurrence & occurrence : occurrences)
            {
                if (occurrence.predicate != predicate)
                    continue;
                leaves.push_back({occurrence.bit, {addSteps(nodes, occurrence, false), addSteps(nodes, occurrence, true)}});
            }
        }
        first_leaf[predicate_count] = static_cast<UInt32>(leaves.size());
        /// A predicate with several leaves needs the steps of all of them.
        first_steps.assign(predicate_count, {});
        for (int predicate = 0; predicate < predicate_count; ++predicate)
        {
            if (first_leaf[predicate + 1] - first_leaf[predicate] != 1)
                continue;
            for (const bool value : {false, true})
            {
                const Step * step = &steps[leaves[first_leaf[predicate]].first_step[value]];
                const Step & second = step[(step->undecided & Residual::true_marker) != 0 ? 0 : 1];
                first_steps[predicate][value] = {*step, {second.removed, step->undecided | second.undecided}};
            }
        }
    }

    UInt32 addSteps(const Nodes & nodes, const Occurrence & occurrence, bool value)
    {
        const auto first = static_cast<UInt32>(steps.size());
        LeafSet removed = occurrence.bit;
        for (int node = occurrence.node; node >= 0; node = nodes[node].parent)
        {
            const int parent = nodes[node].parent;
            if (nodes[node].is_conjunction != value)
                removed |= nodes[node].leaves_below;
            else if (parent < 0 || nodes[parent].is_conjunction != value)
                steps.push_back({removed, nodes[node].leaves_below});
        }
        if (steps.size() == first || steps.back().removed != removed)
            steps.push_back({removed, 0});
        steps.back().undecided |= Residual::true_marker;
        return first;
    }

    void buildOperators(const Nodes & nodes, const Occurrences & occurrences)
    {
        const auto owner = [&nodes](int node)
        {
            while (nodes[node].parent >= 0 && nodes[nodes[node].parent].is_conjunction == nodes[node].is_conjunction)
            {
                node = nodes[node].parent;
            }
            return node;
        };
        operators.resize(nodes.size());
        for (size_t node = 0; node < nodes.size(); ++node)
            operators[node].is_conjunction = nodes[node].is_conjunction;
        for (const Occurrence & occurrence : occurrences)
        {
            operators[owner(occurrence.node)].operands.push_back({occurrence.bit, -1, occurrence.predicate});
        }
        for (size_t node = 0; node < nodes.size(); ++node)
        {
            const int parent = nodes[node].parent;
            if (parent < 0 || nodes[parent].is_conjunction == nodes[node].is_conjunction)
                continue;
            operators[owner(parent)].operands.push_back({nodes[node].leaves_below, static_cast<int>(node), -1});
        }
        shared_leaves = repeated_leaves;
        for (LeafSet repeated = repeated_leaves; repeated != 0; repeated &= repeated - 1)
        {
            shared_leaves |= predicate_of_repeated_leaf[std::countr_zero(repeated)];
        }
    }

    int predicate_count;
    Residual initial;
    LeafSet primary_leaves = 0;
    LeafSet repeated_leaves = 0;
    std::vector<UInt32> first_leaf;
    std::vector<Leaf> leaves;
    std::vector<Step> steps;
    std::vector<std::array<std::array<Step, 2>, 2>> first_steps;
    std::array<PredicateSet, MAX_LEAVES> predicate_of_repeated_leaf{};
    std::vector<Operator> operators;
    LeafSet shared_leaves = 0;
};

}
