#pragma once

#include <array>
#include <numeric>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <tdbypass/Bits.h>
#include <tdbypass/Query.h>

namespace tdbypass
{

class SymmetryClasses
{
public:
    SymmetryClasses() = default;

    explicit SymmetryClasses(const Query & query, bool with_maps = true)
        : SymmetryClasses(query, [](std::span<const int>, std::span<const int>) { return true; }, with_maps)
    {
    }

    template <typename Certify>
    SymmetryClasses(const Query & query, const Certify & certify, bool with_maps = true)
    {
        const int count = query.predicateCount();
        std::string original_form;
        Leaders leaders(count);
        for (int first = 0; first < count; ++first)
        {
            for (int second = first + 1; second < count; ++second)
            {
                if (leaders.of(first) == leaders.of(second))
                    continue;
                if (exchangeable(query, first, second, original_form, certify, with_maps))
                    leaders.unite(first, second);
            }
        }

        leaders.addClasses(exchangeable_classes);
    }

    PredicateSet representatives(PredicateSet outstanding) const { return representatives(outstanding, exchangeable_classes); }

    const PredicateSets & getClasses() const { return exchangeable_classes; }

    /// Unlike the others, these stay exchangeable whichever components cross products have formed.
    template <typename Certify>
    void addRelationPreservingClasses(const Query & query, const Certify & certify, bool with_maps = true)
    {
        std::string original_form;
        Leaders leaders(query.predicateCount());
        for (PredicateSet group : exchangeable_classes)
        {
            for (int first : members(group))
            {
                const auto later = static_cast<PredicateSet>(group & ~((PredicateSet{2} << first) - 1));
                for (int second : members(later))
                {
                    if (query.predicates[first].relations != query.predicates[second].relations || leaders.of(first) == leaders.of(second))
                    {
                        continue;
                    }
                    if (exchangeable(query, first, second, original_form, certify, with_maps))
                        leaders.unite(first, second);
                }
            }
        }
        leaders.addClasses(relation_preserving);
    }

    PredicateSet relationPreservingRepresentatives(PredicateSet outstanding) const
    {
        return representatives(outstanding, relation_preserving);
    }

private:
    using RelationRenaming = std::array<int, MAX_RELATIONS>;

    class Leaders
    {
    public:
        explicit Leaders(int count_)
            : count(count_)
        {
            std::iota(leaders.begin(), leaders.begin() + count_, 0);
        }

        int of(int predicate) const
        {
            while (leaders[predicate] != predicate)
                predicate = leaders[predicate];
            return predicate;
        }

        void unite(int first, int second) { leaders[of(second)] = of(first); }

        void addClasses(PredicateSets & classes) const
        {
            for (int leader = 0; leader < count; ++leader)
            {
                PredicateSet members = 0;
                if (leaders[leader] != leader)
                    continue;
                for (int other = leader; other < count; ++other)
                    members |= of(other) == leader ? predicateBit(other) : 0;
                if (std::popcount(members) > 1)
                    classes.push_back(members);
            }
        }

    private:
        int count;
        std::array<int, MAX_PREDICATES> leaders;
    };

    static PredicateSet representatives(PredicateSet outstanding, const PredicateSets & classes)
    {
        PredicateSet kept = outstanding;
        for (PredicateSet members : classes)
        {
            const PredicateSet present = outstanding & members;
            kept &= ~(present & (present - 1));
        }
        return kept;
    }

    static RelationRenaming identityRenaming()
    {
        RelationRenaming renaming;
        std::iota(renaming.begin(), renaming.end(), 0);
        return renaming;
    }

    static RelationRenaming swapping(std::initializer_list<std::pair<int, int>> pairs)
    {
        RelationRenaming renaming = identityRenaming();
        for (const auto & [first, second] : pairs)
            std::swap(renaming[first], renaming[second]);
        return renaming;
    }

    static std::vector<RelationRenaming> candidateRenamings(const Predicate & first, const Predicate & second)
    {
        if (first.relations == second.relations)
            return {identityRenaming()};
        if (first.isJoin() != second.isJoin())
            return {};
        const auto only_first = static_cast<RelationSet>(first.relations & ~second.relations);
        const auto only_second = static_cast<RelationSet>(second.relations & ~first.relations);
        const int a = lowestMember(only_first);
        const int c = lowestMember(only_second);
        if (std::popcount(only_first) == 1)
            return {swapping({{a, c}})};
        const int b = lowestMember(static_cast<RelationSet>(only_first & ~relationBit(a)));
        const int d = lowestMember(static_cast<RelationSet>(only_second & ~relationBit(c)));
        return {swapping({{a, c}, {b, d}}), swapping({{a, d}, {b, c}})};
    }

    static RelationSet renamed(RelationSet relations, const RelationRenaming & renaming)
    {
        RelationSet image = 0;
        for (int relation : members(relations))
            image |= relationBit(renaming[relation]);
        return image;
    }

    static bool preservesQuery(const Query & query, int first, int second, const RelationRenaming & renaming, bool with_maps)
    {
        for (int relation = 0; relation < query.relationCount(); ++relation)
        {
            if (query.relations[relation].cardinality != query.relations[renaming[relation]].cardinality)
                return false;
            if (((query.projected >> relation) & 1) != ((query.projected >> renaming[relation]) & 1))
                return false;
        }
        MapSet used = 0;
        for (const Predicate & predicate : query.predicates)
            used |= with_maps ? predicate.maps : 0;
        for (int map : members(used))
        {
            if (renaming[query.maps[map].relation] != query.maps[map].relation)
                return false;
        }
        for (int predicate = 0; predicate < query.predicateCount(); ++predicate)
        {
            const int partner = predicate == first ? second : predicate == second ? first : predicate;
            const Predicate & original = query.predicates[predicate];
            const Predicate & image = query.predicates[partner];
            if (renamed(original.relations, renaming) != image.relations)
                return false;
            if (!original.hasSameParametersAs(image, with_maps))
                return false;
        }
        return true;
    }

    /// The canonical forms cost most, so they are compared last.
    template <typename Certify>
    static bool
    exchangeable(const Query & query, int first, int second, std::string & original_form, const Certify & certify, bool with_maps)
    {
        if (!query.predicates[first].hasSameParametersAs(query.predicates[second], with_maps))
            return false;
        bool same_condition = false;
        std::vector<int> exchange;
        for (const RelationRenaming & renaming : candidateRenamings(query.predicates[first], query.predicates[second]))
        {
            if (!preservesQuery(query, first, second, renaming, with_maps))
                continue;
            if (!same_condition)
            {
                exchange.resize(query.predicateCount());
                std::iota(exchange.begin(), exchange.end(), 0);
                if (original_form.empty())
                    original_form = query.condition.canonicalForm(exchange);
                std::swap(exchange[first], exchange[second]);
                same_condition = query.condition.canonicalForm(exchange) == original_form;
                if (!same_condition)
                    return false;
            }
            if (certify(std::span<const int>(exchange), std::span<const int>(renaming.data(), query.relationCount())))
            {
                return true;
            }
        }
        return false;
    }

    PredicateSets exchangeable_classes;
    PredicateSets relation_preserving;
};

}
