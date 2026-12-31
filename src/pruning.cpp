/// Runs TDBypass with subsets of its pruning techniques and writes times, expansions and memo entries to a CSV file.
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <tdbypass/TDBypass.h>
#include "Workloads.h"

namespace tdbypass
{

namespace
{

struct Measurement
{
    double seconds = std::numeric_limits<double>::infinity();
    double cost = 0.0;
    UInt64 expansions = 0;
    UInt64 memo_entries = 0;
};

template <PruningOptions options>
Measurement measure(const Query & query, int repetitions)
{
    Measurement fastest;
    for (int repetition = 0; repetition < repetitions; ++repetition)
    {
        const auto start = std::chrono::steady_clock::now();
        TDBypass<options> optimizer(query);
        const double cost = optimizer.optimize();
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        if (elapsed.count() < fastest.seconds)
        {
            fastest = {elapsed.count(), cost, optimizer.getStatistics().expansions, optimizer.getStatistics().memo_entries};
        }
    }
    return fastest;
}

struct Variant
{
    std::string name;
    Measurement (*measure)(const Query &, int);
};

constexpr PruningOptions without(PruningOptions options, bool PruningOptions::* technique)
{
    options.*technique = false;
    return options;
}

const std::vector<Variant> & variants()
{
    constexpr PruningOptions full = pruning::FULL;
    constexpr PruningOptions no_reservation = without(full, &PruningOptions::reservation);
    static const std::vector<Variant> all{
        {"none", measure<pruning::MEMOIZATION_ONLY>},
        {"B", measure<pruning::COST_BOUNDING>},
        {"B+F", measure<pruning::FAILED_BUDGETS>},
        {"B+F+R", measure<pruning::RISING_BUDGET>},
        {"B+F+L", measure<pruning::LOWER_BOUNDS>},
        {"B+F+L+Rv", measure<pruning::RESERVATION>},
        {"B+F+L+Rv+S", measure<pruning::SYMMETRY>},
        {"S", measure<PruningOptions{.symmetry = true}>},
        {"all", measure<full>},
        {"all-F", measure<without(full, &PruningOptions::failed_budgets)>},
        {"all-L-Rv", measure<without(no_reservation, &PruningOptions::lower_bounds)>},
        {"all-Rv", measure<no_reservation>},
        {"all-S", measure<without(full, &PruningOptions::symmetry)>},
        {"all-U", measure<without(full, &PruningOptions::initial_upper_bound)>},
        {"all+R", measure<pruning::FULL_RISING_BUDGET>},
    };
    return all;
}

}

}

int main(int argc, char ** argv)
{
    using namespace tdbypass;

    Workloads workloads;
    std::vector<int> sizes;
    std::vector<Variant> chosen;
    int first_query = 1;
    int queries = 50;
    int repetitions = 3;
    std::string path;
    bool valid = true;
    for (int i = 1; i + 1 < argc; i += 2)
    {
        const std::string_view option = argv[i];
        const char * value = argv[i + 1];
        if (option == "--workload")
            workloads = workloadsNamed(value);
        else if (option == "--sizes")
            sizes = sizesIn(value);
        else if (option == "--first-query")
            first_query = std::atoi(value);
        else if (option == "--queries")
            queries = std::atoi(value);
        else if (option == "--repetitions")
            repetitions = std::atoi(value);
        else if (option == "--csv")
            path = value;
        else if (option == "--variant")
        {
            for (const std::string & name : split(value))
            {
                const size_t before = chosen.size();
                for (const Variant & variant : variants())
                    if (variant.name == name)
                        chosen.push_back(variant);
                valid = valid && chosen.size() > before;
            }
        }
        else
            valid = false;
    }
    if (!valid || argc % 2 == 0 || workloads.empty() || sizes.empty() || chosen.empty() || path.empty())
    {
        std::cerr << "usage: pruning --workload name,... --sizes n,... --variant name,... --csv file [--first-query 1]\n"
                     "               [--queries 50] [--repetitions 3]\nvariants:";
        for (const Variant & variant : variants())
            std::cerr << ' ' << variant.name;
        std::cerr << '\n';
        return 2;
    }
    std::ofstream csv(path);
    csv << std::setprecision(17) << "workload,n,query,variant,seconds,cost,expansions,memo_entries\n";
    for (const Workload & workload : workloads)
    {
        for (const int size : sizes)
        {
            for (int q = first_query; q < first_query + queries; ++q)
            {
                const Query query = workload.generate(size, q);
                for (const Variant & variant : chosen)
                {
                    const Measurement result = variant.measure(query, repetitions);
                    csv << workload.name << ',' << size << ',' << q << ',' << variant.name << ',' << result.seconds << ',' << result.cost
                        << ',' << result.expansions << ',' << result.memo_entries << '\n';
                }
                csv.flush();
            }
        }
    }
}
