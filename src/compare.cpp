/// Writes the optimization time and the plan cost of every query to a CSV file.
#include <poll.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <tdbypass/FixOpt.h>
#include <tdbypass/Oracle.h>
#include <tdbypass/RDBMS.h>
#include <tdbypass/TDBypass.h>
#include <tdbypass/TaggedAndDuckDB.h>
#include "Workloads.h"

namespace tdbypass
{

namespace
{

/// Without `removes_duplicates`, DISTINCT hashes every result row once more.
struct Algorithm
{
    std::string name;
    std::function<double(const Query &)> optimize;
    bool removes_duplicates = false;
};

double duplicateRemoval(const Query & query)
{
    if (!query.distinct)
        return 0.0;
    double rows = baseline_detail::probabilityOf(query, query.condition);
    for (const Relation & relation : query.relations)
        rows *= relation.cardinality;
    return CostModel{}.distinct * rows;
}

template <Extensions enabled>
double tdbypassWith(const Query & query)
{
    return TDBypass<pruning::FULL, CostModel, enabled>(query).optimize();
}

/// From 12 relations on, PostgreSQL plans with GEQO, which is not modeled. No query of the paper has that many.
template <typename Planner>
double plannedLikePostgres(const Query & query)
{
    constexpr int geqo_threshold = 12;
    return query.relationCount() >= geqo_threshold ? NO_PLAN : Planner(query).optimize();
}

const std::vector<Algorithm> & algorithms()
{
    static const std::vector<Algorithm> all{
        {"TDBypass", tdbypassWith<extensions::VANILLA>},
        {"TDBypass+sharing", tdbypassWith<extensions::SUBPLAN_SHARING>},
        {"TDBypass+implications", tdbypassWith<extensions::IMPLICATIONS>},
        {"TDBypass+counting", tdbypassWith<extensions::COUNTING_SEMIJOINS>, true},
        {"TDBypass+all", tdbypassWith<extensions::ALL>},
        {"PostgreSQL", plannedLikePostgres<PostgresRules<>>},
        {"DuckDB", [](const Query & query) { return DuckDBRules<>(query).optimize(); }},
        {"Oracle", [](const Query & query) { return OracleRules<>(query).optimize(); }},
        {"CNF", plannedLikePostgres<CNFRules<>>},
        {"DNF", plannedLikePostgres<DNFRules<>>, true},
        {"TCombined", [](const Query & query) { return TaggedExecution<>(query).optimize(); }},
        {"OPT", [](const Query & query) { return OPT<>(query).optimize(); }},
        {"FIX", [](const Query & query) { return FIX<>(query).optimize(); }},
    };
    return all;
}

struct Result
{
    bool finished = false;
    double seconds = 0.0;
    double cost = 0.0;
};

/// Runs in a process of its own and reports the fastest repetition; a run of more than a second is not repeated.
Result measureInChild(const Algorithm & algorithm, const Query & query, int repetitions, double time_limit)
{
    int channel[2];
    if (pipe(channel) != 0)
        std::exit(1);
    const pid_t child = fork();
    if (child == 0)
    {
        close(channel[0]);
        double fastest = std::numeric_limits<double>::infinity();
        double cost = 0.0;
        for (int repetition = 0; repetition < repetitions; ++repetition)
        {
            const auto start = std::chrono::steady_clock::now();
            cost = algorithm.optimize(query);
            const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
            fastest = std::min(fastest, elapsed.count());
            if (elapsed.count() > 1.0)
                break;
        }
        char line[128];
        const int length = std::snprintf(line, sizeof line, "%.9g %.17g\n", fastest, cost);
        if (write(channel[1], line, static_cast<size_t>(length)) != length)
            _exit(1);
        _exit(0);
    }
    close(channel[1]);
    pollfd waiting{channel[0], POLLIN, 0};
    Result result;
    if (poll(&waiting, 1, static_cast<int>(time_limit * 1000)) > 0)
    {
        char line[128] = {};
        if (read(channel[0], line, sizeof line - 1) > 0)
        {
            result.finished = std::sscanf(line, "%lf %lf", &result.seconds, &result.cost) == 2;
        }
    }
    if (!result.finished)
        kill(child, SIGKILL);
    waitpid(child, nullptr, 0);
    close(channel[0]);
    return result;
}

struct Settings
{
    Workloads workloads;
    std::vector<int> sizes;
    std::vector<std::string> algorithms;
    int first_query = 1;
    int queries = 50;
    int repetitions = 3;
    double time_limit = 3600.0;
    bool distinct = false;
    std::string csv;
};

Settings parse(int argc, char ** argv)
{
    Settings settings;
    bool valid = true;
    for (int i = 1; i < argc && valid; ++i)
    {
        const std::string_view option = argv[i];
        const bool has_value = i + 1 < argc;
        if (option == "--workload" && has_value)
            settings.workloads = workloadsNamed(argv[++i]);
        else if (option == "--sizes" && has_value)
            settings.sizes = sizesIn(argv[++i]);
        else if (option == "--algorithm" && has_value)
            settings.algorithms = split(argv[++i]);
        else if (option == "--first-query" && has_value)
            settings.first_query = std::atoi(argv[++i]);
        else if (option == "--queries" && has_value)
            settings.queries = std::atoi(argv[++i]);
        else if (option == "--repetitions" && has_value)
            settings.repetitions = std::atoi(argv[++i]);
        else if (option == "--time-limit" && has_value)
            settings.time_limit = std::atof(argv[++i]);
        else if (option == "--csv" && has_value)
            settings.csv = argv[++i];
        else if (option == "--distinct")
            settings.distinct = true;
        else
            valid = false;
    }
    for (const std::string & name : settings.algorithms)
    {
        valid = valid && std::any_of(algorithms().begin(), algorithms().end(), [&](const Algorithm & a) { return a.name == name; });
    }
    if (!valid || settings.workloads.empty() || settings.sizes.empty() || settings.algorithms.empty() || settings.csv.empty())
    {
        std::cerr << "usage: compare --workload name,... --sizes n,... --algorithm name,... --csv file [--first-query 1]\n"
                     "               [--queries 50] [--repetitions 3] [--time-limit 3600] [--distinct]\nworkloads:";
        for (const Workload & workload : allWorkloads())
            std::cerr << ' ' << workload.name;
        std::cerr << "\nalgorithms:";
        for (const Algorithm & algorithm : algorithms())
            std::cerr << ' ' << algorithm.name;
        std::cerr << '\n';
        std::exit(2);
    }
    return settings;
}

}

}

int main(int argc, char ** argv)
{
    using namespace tdbypass;

    const Settings settings = parse(argc, argv);
    std::ofstream csv(settings.csv);
    csv << std::setprecision(17) << "workload,n,query,algorithm,seconds,cost,status\n";
    for (const Workload & workload : settings.workloads)
    {
        for (const int size : settings.sizes)
        {
            std::vector<Query> queries;
            for (int q = 0; q < settings.queries; ++q)
            {
                queries.push_back(workload.generate(size, settings.first_query + q));
                queries.back().distinct = settings.distinct;
            }
            for (const Algorithm & algorithm : algorithms())
            {
                const auto & wanted = settings.algorithms;
                if (std::find(wanted.begin(), wanted.end(), algorithm.name) == wanted.end())
                    continue;
                for (int q = 0; q < settings.queries; ++q)
                {
                    Result result = measureInChild(algorithm, queries[q], settings.repetitions, settings.time_limit);
                    if (result.finished && !algorithm.removes_duplicates)
                        result.cost += duplicateRemoval(queries[q]);
                    const bool planned = !std::isinf(result.cost);
                    csv << workload.name << ',' << queries[q].predicateCount() << ',' << settings.first_query + q << ',' << algorithm.name
                        << ',' << result.seconds << ',' << (planned ? result.cost : 0.0) << ','
                        << (!result.finished ? "unfinished"
                                : planned    ? "ok"
                                             : "no plan")
                        << '\n';
                }
                csv.flush();
            }
        }
    }
}
