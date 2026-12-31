#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include <tdbypass/ExistsFamilies.h>
#include <tdbypass/JOBQueries.h>
#include <tdbypass/KeyFamilies.h>
#include <tdbypass/NestedFamilies.h>

namespace tdbypass
{

/// For the JOB workloads, `query` is the group of the benchmark, which determines n.
struct Workload
{
    std::string name;
    std::function<Query(int n, UInt64 query)> generate;
};

using Workloads = std::vector<Workload>;

inline Workloads allWorkloads()
{
    const auto deep = [](NestedFamily family) { return [family](int n, UInt64 query) { return generateNestedQuery(family, n, query); }; };
    const auto conditional = [](KeyFamily family) { return [family](int n, UInt64 query) { return generateKeyQuery(family, n, query); }; };
    const auto job
        = [](JOBVariant variant) { return [variant](int, UInt64 group) { return getJOBQuery(static_cast<int>(group), variant); }; };
    return {
        {"nested-joins", deep(NestedFamily::DeepNestedJoinsNoMaps)},
        {"nested-joins-maps", deep(NestedFamily::DeepNestedJoins)},
        {"selections", deep(NestedFamily::DeepNestedJoinsSelectionsNoMaps)},
        {"selections-maps", deep(NestedFamily::DeepNestedJoinsSelections)},
        {"or-of-ands", conditional(KeyFamily::KeysOrOfAnds)},
        {"and-of-ors", conditional(KeyFamily::KeysAndOfOrs)},
        {"nested", conditional(KeyFamily::KeysNested)},
        {"counting", [](int n, UInt64 query) { return generateExistsQuery(n, query); }},
        {"job", job(JOBVariant::AsWritten)},
        {"job-filter-ors", job(JOBVariant::FilterOrs)},
        {"job-disjunctive-joins", job(JOBVariant::JoinOr)},
    };
}

inline std::vector<std::string> split(const std::string & text)
{
    std::vector<std::string> parts;
    size_t start = 0;
    while (start < text.size())
    {
        const size_t end = std::min(text.find(',', start), text.size());
        parts.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return parts;
}

inline Workloads workloadsNamed(const std::string & names)
{
    const Workloads all = allWorkloads();
    Workloads chosen;
    for (const std::string & name : split(names))
    {
        const auto found = std::find_if(all.begin(), all.end(), [&](const Workload & workload) { return workload.name == name; });
        if (found == all.end())
        {
            std::cerr << "unknown workload " << name << '\n';
            std::exit(2);
        }
        chosen.push_back(*found);
    }
    return chosen;
}

inline std::vector<int> sizesIn(const std::string & text)
{
    std::vector<int> sizes;
    for (const std::string & size : split(text))
        sizes.push_back(std::stoi(size));
    return sizes;
}

}
