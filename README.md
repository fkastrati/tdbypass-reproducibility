# Two Branches Are Better Than One: reproducing the evaluation

This folder contains the code and scripts for the tables and figures of Section 6 of "Two Branches Are Better Than One:
Optimal Bypass Plans for Boolean Expressions with Joins". It holds TDBypass, our implementations of the optimizers
it is compared with, and the generators of all workloads.

The experiments compare optimizers under one cost model. No plan is executed, and you need neither a database system nor
a data set: the generators are deterministic, and the statistics of the Join Order Benchmark are part of the code.

## Requirements

- Linux or macOS on a 64-bit machine (we used an Amazon EC2 c8g.metal-24xl instance with 96 Graviton4 cores and 192 GiB
  of memory, running Ubuntu 26.04)
- a C++20 compiler and CMake 3.20 or newer (we used GCC 15.2 and CMake 4.2; Clang also works)
- Python 3.8 or newer, without additional packages
- on macOS, `xcode-select --install` provides the compiler and Python, and `brew install cmake` provides CMake
- memory: less than 8 GiB for the quick test and 20 GiB for the full run. TDBypass with all extensions needs 20 GiB for
  query 36 of Nested Joins with n = 16, 13 GiB for query 42 and less than 5 GiB for every other query. The other steps
  use up to 30 GiB with 96 parallel runs; fewer parallel runs need less.

## Quick test

    QUERIES=2 OUT=results_quick ./reproduce.sh

This builds the code and runs every experiment with 2 instead of 50 queries per workload and size. It takes about
5 minutes on our machine and prints all tables. Their numbers differ from the paper because they average over fewer
queries.

## Full run

    ./reproduce.sh

This runs the experiments of the paper one after the other and prints the tables, which are also stored in
`results/tables.txt`. It takes about an hour on our machine. With fewer cores, mainly `costs` and `times` take longer,
because FIX needs about 4 to 15 seconds for each query with n = 10.

With less than 20 GiB of free memory, run the first 35 queries only, which leaves out the two largest ones. The numbers
then differ from the paper because they average over fewer queries:

    QUERIES=35 OUT=results_35 ./reproduce.sh

You can run the steps separately, for example `./reproduce.sh costs times`. A step skips the CSV files that already
exist, so an interrupted run continues where it stopped. To repeat an experiment, delete its CSV files.

| Step | Reproduces | Time on our machine |
|---|---|---|
| `workloads` | Table 3, and how many queries have exchangeable predicates or an OR expansion | 1 s |
| `costs` | Tables 4 and 5: plan costs on the Deep and the Conditional workloads | 32 min |
| `times` | Table 6: optimization times of all optimizers | 8 min |
| `pruning` | Tables 7, 8 and 9: the pruning techniques, and symmetry pruning | 12 min |
| `counting` | Table 10: counting semijoins, for all even n from 4 to 16 | 11 s |
| `job` | Figure 7: plan costs on the Join Order Benchmark | 6 s |
| `extensions` | Table 11: subplan sharing and implications | 1 min |

Tables 1, 2 and 12 and the other figures contain no measurements.

Table 6 gives the median optimization time of every optimizer for n = 4, 6, 8, 10, 12, 14 and 16. OPT runs up to n = 6 and
FIX up to n = 10, because their times grow too fast beyond.

## Comparing the results with the paper

- **Plan costs, expansions, memo entries and Table 3 are deterministic.** Tables 3, 4, 5, 7, 10 and 11 and Figure 7 should
  show the numbers of the paper.
- **Optimization times depend on the machine** (Tables 6, 8 and 9). The ratios between the optimizers and between the
  variants of TDBypass should be similar to ours, except for medians of a few microseconds, which vary by up to 2×. The
  steps `times`, `pruning` and `job` need an otherwise idle machine.
- **A dash means that we did not run the optimizer at this size.** This holds for OPT beyond n = 6 and FIX beyond n = 10.
- If a run exceeds the limit of one hour or the memory of the machine, its CSV row has the status `unfinished`. The tables
  then leave the query out and say so.

## Settings

Environment variables change the size of the run:

| Variable | Default | Meaning |
|---|---|---|
| `QUERIES` | 50 | queries per workload and size |
| `OUT` | `results` | directory of the CSV files; use a new one for every number of queries |
| `JOBS` | number of cores | parallel runs in the steps that measure no times |
| `LARGE_JOBS` | one per 24 GiB of memory, at least 1 | parallel runs of TDBypass with all extensions for n = 16 |
| `FIX_JOBS` | a quarter of the cores | parallel runs of FIX for n = 10 in Table 6 |
| `CONDITIONAL_SIZES` | `9 11 13 15` | sizes of the Conditional workloads from n = 8 on, in Tables 3, 5 and 11 |

## What the experiments run

- **Workloads.** Query number q with n predicates is the same in all experiments. Deep: `nested-joins`,
  `nested-joins-maps`, `selections`, `selections-maps` (the workloads Nested Joins and Selections without and with maps).
  Conditional: `or-of-ands`, `and-of-ors`, `nested`. Counting semijoins: `counting`. Join Order Benchmark:
  `job`, `job-filter-ors`, `job-disjunctive-joins`.
- **Repeated values in the Deep workloads.** A predicate takes the selectivity, cost and maps of the previous operand on
  the same relations with probability 1/2, and draws them at random otherwise. This makes predicates exchangeable, which
  symmetry pruning (Table 9) needs. The constant is `twin_percent` in `include/tdbypass/NestedFamilies.h`.
- **Configurations of TDBypass.** The compile-time flags in `include/tdbypass/Pruning.h` select the pruning techniques
  (Section 4) and the extensions (Section 5):

  | Name | Extensions | Used in |
  |---|---|---|
  | `TDBypass` | none | the times in Tables 6, 8 and 9 and for the Join Order Benchmark; Table 7; the baseline of Tables 10 and 11 |
  | `TDBypass+all` | all except counting semijoins | the plan costs that Tables 4 and 5 and Figure 7 relate to |
  | `TDBypass+sharing` | subplan sharing | Table 11 |
  | `TDBypass+implications` | implications | Table 11 |
  | `TDBypass+counting` | counting semijoins | the plan costs that Table 10 relates to |

  Besides subplan sharing and implications, `TDBypass+all` considers hash joins on several join predicates at once, cross
  products, filters derived from disjunctions, and joins with the complement of a slice.
- **Cost model.** The constants are in `include/tdbypass/CostModel.h`. The constants of hash joins, duplicate
  elimination and column values were measured in DuckDB, with one thread. All optimizers use them.
- **Join Order Benchmark.** `include/tdbypass/JOBQueries.h` contains the nine query groups with at most 16 predicates.
  Their cardinalities, selectivities and filter costs were measured on the IMDB data set in DuckDB.
- **Optimization times.** `compare` optimizes every query in a process of its own and reports the fastest of three runs. A
  run of more than one second is not repeated. The time does not include the generation of the query.

## Running single experiments

After the build, you can call the programs directly. They print their options when called without arguments.

    # Time and plan cost of three optimizers for the queries 1 to 10 with 12 predicates
    build/compare --workload nested-joins-maps --sizes 12 --queries 10 --algorithm TDBypass,Oracle,DNF --csv example.csv

    # TDBypass without and with symmetry pruning for query 7
    build/pruning --workload selections-maps --sizes 14 --first-query 7 --queries 1 --variant all-S,all --csv example.csv

    # The tables for an existing directory of CSV files
    python3 tables.py results

`compare` writes the columns workload, n, query, algorithm, seconds, cost and status. In `pruning`, a variant names its
techniques: cost bounding (B), failed budgets (F), lower bounds (L), reservation (Rv), symmetry (S), the initial upper
bound (U) and the rising budget (R). `none` only memoizes, `all` uses every technique except R, and `all-S` removes S
from them.

## Contents

| File | Content |
|---|---|
| `reproduce.sh` | builds the code, runs the experiments and prints the tables |
| `tables.py` | computes the tables, Figure 7 and numbers of the text from the CSV files |
| `src/compare.cpp` | runs the optimizers and writes times and plan costs |
| `src/pruning.cpp` | runs TDBypass with subsets of its pruning techniques and writes expansions, memo entries and times |
| `src/workloads.cpp`, `src/Workloads.h` | the statistics of Table 3; the names of the workloads |
| `include/tdbypass/TDBypass.h` | TDBypass: enumeration, memoization, branch and bound (Sections 4.1 and 4.2) |
| `include/tdbypass/Bundle.h`, `MemoTable.h`, `Expression.h`, `Bits.h` | bundles, the memo and its index, Boolean expressions (Sections 2.1 and 5.5) |
| `include/tdbypass/Symmetry.h` | symmetry pruning (Section 4.3) |
| `include/tdbypass/SubplanSharing.h`, `DerivedFilters.h` | subplan sharing (Section 5.2); filters derived from disjunctions |
| `include/tdbypass/Pruning.h` | the flags of the pruning techniques and extensions |
| `include/tdbypass/Query.h`, `Cardinalities.h`, `ColumnUse.h`, `CostModel.h`, `Completion.h` | queries, cardinalities, columns and the cost model (Section 3) |
| `include/tdbypass/RDBMS.h` | the planners of PostgreSQL, CNF and DNF |
| `include/tdbypass/Oracle.h` | Oracle's join order and OR expansion |
| `include/tdbypass/TaggedAndDuckDB.h` | DuckDB's planner, and tagged execution (TCombined) |
| `include/tdbypass/FixOpt.h` | OPT and FIX |
| `include/tdbypass/NestedFamilies.h`, `KeyFamilies.h`, `ExistsFamilies.h`, `JOBQueries.h` | the workloads: Deep, Conditional, counting semijoins, Join Order Benchmark |
