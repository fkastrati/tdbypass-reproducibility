/// Writes how often CNF and DNF repeat predicates, whether predicates are exchangeable and whether Oracle expands the OR.
#include <fstream>
#include <iostream>

#include <tdbypass/Oracle.h>
#include <tdbypass/Symmetry.h>
#include "Workloads.h"

int main(int argc, char ** argv)
{
    using namespace tdbypass;

    if (argc != 6)
    {
        std::cerr << "usage: workloads name,... n,... first-query queries csv-file\n";
        return 2;
    }
    const int first = std::atoi(argv[3]);
    const int queries = std::atoi(argv[4]);
    std::ofstream csv(argv[5]);
    csv << "workload,n,query,cnf,dnf,exchangeable,or_expansion\n";
    for (const Workload & workload : workloadsNamed(argv[1]))
    {
        for (const int size : sizesIn(argv[2]))
        {
            for (int q = first; q < first + queries; ++q)
            {
                const Query query = workload.generate(size, q);
                const auto occurrences = [&query](Formula::Kind outer)
                { return normalFormSize(query, query.condition, outer).literals / query.predicateCount(); };
                const OracleRules<> oracle(query);
                const double written = oracle.asWritten();
                const double expanded = oracle.expanded(written);
                const bool expands = expanded < written && expanded < oracle.duplicated(written);
                csv << workload.name << ',' << query.predicateCount() << ',' << q << ',' << occurrences(Formula::Kind::And) << ','
                    << occurrences(Formula::Kind::Or) << ',' << !SymmetryClasses(query).getClasses().empty() << ',' << expands << '\n';
            }
        }
    }
}
