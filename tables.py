#!/usr/bin/env python3
"""Prints the tables and figures of the paper, and numbers of its text, from the CSV files of reproduce.sh."""
import collections
import csv
import glob
import math
import os
import statistics
import sys

DEEP = {"nested-joins": "Nested Joins, no maps", "selections": "Selections, no maps",
        "nested-joins-maps": "Nested Joins, maps", "selections-maps": "Selections, maps"}
CONDITIONAL = {"or-of-ands": "OR of ANDs", "and-of-ors": "AND of ORs", "nested": "Nested"}
SYSTEMS = ["PostgreSQL", "DuckDB", "Oracle", "CNF", "DNF"]
JOB = {"job": "As written", "job-filter-ors": "Filter ORs", "job-disjunctive-joins": "Disjunctive joins"}
PRUNED = {"nested-joins-maps": "Nested Joins", "selections-maps": "Selections"}
EQUAL = 1e-9  # relative difference up to which two costs are equal


def read(directory, pattern):
    rows = []
    for path in sorted(glob.glob(f"{directory}/{pattern}")):
        with open(path) as file:
            rows += csv.DictReader(file)
    return rows


def geometric_mean(values):
    return math.exp(statistics.fmean(map(math.log, values)))


def number(value):
    """Three significant digits, or two and a power of ten from 1,000 on, as in the paper."""
    if value is None:
        return "-"
    if value >= 999.5:
        return f"{value:.1e}".replace("e+0", "e").replace("e+", "e")
    return f"{value:.{max(0, 2 - math.floor(math.log10(value) + 1e-12))}f}" if value > 0 else "0"


def table(title, header, rows):
    print(f"\n{title}")
    widths = [max(len(str(row[i])) for row in [header, *rows]) for i in range(len(header))]
    for row in [header, *rows]:
        print("  " + "  ".join(str(cell).ljust(width) if i == 0 else str(cell).rjust(width)
                               for i, (cell, width) in enumerate(zip(row, widths))))


class Runs:
    """The finished runs, by workload, n, algorithm and query."""

    def __init__(self, rows, name="algorithm"):
        self.runs = collections.defaultdict(dict)
        self.unfinished = collections.Counter()
        for row in rows:
            key = (row["workload"], int(row["n"]), row[name])
            if row.get("status", "ok") == "ok":
                self.runs[key][int(row["query"])] = row
            elif row["status"] == "unfinished":
                self.unfinished[key] += 1

    def sizes(self, workload):
        return sorted({n for w, n, _ in self.runs if w == workload})

    def values(self, workload, n, algorithm, column):
        runs = self.runs.get((workload, n, algorithm), {})
        return {query: float(row[column]) for query, row in runs.items()}

    def ratios(self, workload, n, algorithm, reference, column="cost"):
        """The ratios for the queries that both finished."""
        above, below = self.values(workload, n, algorithm, column), self.values(workload, n, reference, column)
        return [above[query] / below[query] for query in sorted(above.keys() & below.keys())]

    def geometric_mean(self, *arguments):
        ratios = self.ratios(*arguments)
        return geometric_mean(ratios) if ratios else None

    def median(self, workload, n, algorithm, column="seconds"):
        values = self.values(workload, n, algorithm, column)
        return statistics.median(values.values()) if values else None

    def print_unfinished(self):
        for (workload, n, algorithm), count in sorted(self.unfinished.items()):
            print(f"  not finished: {algorithm}, {workload}, n = {n}, {count} queries (left out above)")


def print_workloads(directory):
    rows = read(directory, "workloads_*.csv")
    if not rows:
        return
    lines = []
    for workload, title in {**DEEP, **CONDITIONAL}.items():
        largest = max(int(row["n"]) for row in rows if row["workload"] == workload)
        chosen = [row for row in rows if row["workload"] == workload and int(row["n"]) == largest]
        lines.append([title, largest] + [f"{statistics.fmean(float(row[form]) for row in chosen):.2f}" for form in ("cnf", "dnf")])
    table("Table 3: average number of occurrences of a predicate", ["Workload", "n", "CNF", "DNF"], lines)
    for title, group in (("Deep", DEEP), ("Conditional", CONDITIONAL)):
        chosen = [row for row in rows if row["workload"] in group]
        print(f"  Oracle chooses the OR expansion for {sum(int(row['or_expansion']) for row in chosen)} of the {len(chosen)} {title} queries.")
    for workload, title in PRUNED.items():
        chosen = [row for row in rows if row["workload"] == workload]
        print(f"  {title}, maps: {sum(int(row['exchangeable']) for row in chosen)} of {len(chosen)} queries have exchangeable predicates.")


def print_costs(directory):
    runs = Runs(read(directory, "costs/*.csv"))
    if not runs.runs:
        return
    reference = "TDBypass+all"
    for title, workloads in (("Table 4: plan costs, Deep workloads", DEEP), ("Table 5: plan costs, Conditional workloads", CONDITIONAL)):
        for workload, name in workloads.items():
            sizes = runs.sizes(workload)
            table(f"{title}: {name}", ["n", *sizes],
                  [[a, *(number(runs.geometric_mean(workload, n, a, reference)) for n in sizes)] for a in [*SYSTEMS, "OPT", "FIX"]])
    runs.print_unfinished()

    main = {title: [(w, n) for w in group for n in runs.sizes(w) if n >= 8] for title, group in (("Deep", DEEP), ("Conditional", CONDITIONAL))}
    cells = main["Deep"] + main["Conditional"]
    print("\nPlan costs in the text")
    compared = [ratio for w, n in cells for a in SYSTEMS for ratio in runs.ratios(w, n, a, reference)]
    print(f"  From n = 8 on, a system's plan costs no more than TDBypass's in {sum(r <= 1 + EQUAL for r in compared)} of {len(compared)} runs.")
    for algorithm in SYSTEMS:
        for title, group in main.items():
            means = [runs.geometric_mean(w, n, algorithm, reference) for w, n in group]
            largest = max((r for w, n in group for r in runs.ratios(w, n, algorithm, reference)), default=0)
            print(f"  {algorithm}, {title}: geometric means {number(min(means))} to {number(max(means))}, largest ratio {number(largest)}")
    for workload in ("nested-joins", "nested-joins-maps"):
        ratios = runs.ratios(workload, 16, "PostgreSQL", reference)
        if ratios:
            print(f"  PostgreSQL, {DEEP[workload]}, n = 16: {number(min(ratios))} to {number(max(ratios))}, median {number(statistics.median(ratios))}")
    small = [(w, n) for w in PRUNED for n in (4, 6)]
    opt = [r for w, n in small for r in runs.ratios(w, n, "OPT", reference)]
    fix = [r for w, n in small for r in runs.ratios(w, n, "FIX", "OPT")]
    large = [r for w in PRUNED for n in (8, 10) for r in runs.ratios(w, n, "FIX", reference)]
    if opt and large:
        print(f"  With maps, n = 4 and 6: OPT returns TDBypass's cost for {sum(r <= 1 + EQUAL for r in opt)} of {len(opt)} queries, largest ratio {number(max(opt))};"
              f" FIX returns OPT's cost for {sum(r <= 1 + EQUAL for r in fix)}.")
        print(f"  With maps, n = 8 and 10: largest ratio of FIX {number(max(large))}.")


def print_times(directory):
    runs = Runs(read(directory, "times/*.csv") + read(directory, "times/fix10/*.csv"))
    if not runs.runs:
        return
    for workload, name in {**DEEP, **CONDITIONAL}.items():
        sizes = runs.sizes(workload)
        cells = lambda a: (runs.median(workload, n, a) for n in sizes)
        table(f"Table 6: median optimization time [ms]: {name}", ["n", *sizes],
              [[a, *("-" if t is None else f"{1e3 * t:.{max(0, 2 - math.floor(math.log10(1e3 * t)))}f}" for t in cells(a))]
               for a in ["TDBypass", *SYSTEMS, "OPT", "FIX"]])
    runs.print_unfinished()


def print_expansions(directory):
    runs = Runs(read(directory, "pruning/*.csv"), "variant")
    if not runs.runs:
        return

    def mean(workload, n, variant, column="expansions"):
        values = runs.values(workload, n, variant, column)
        return statistics.fmean(values.values()) if values else None

    def ratio(workload, n, variant, baseline, column="expansions"):
        above, below = mean(workload, n, variant, column), mean(workload, n, baseline, column)
        return None if above is None or not below else above / below

    def both(n, variant, baseline, column="expansions"):
        return " and ".join(number(ratio(w, n, variant, baseline, column)) for w in PRUNED)

    lines = [["none / all"] + [f"{mean(w, 16, v):,.0f}" for v in ("none", "all") for w in PRUNED]]
    pairs = [("+B,F", "B+F", "-F", "all-F"), ("+L", "B+F+L", "-L,Rv", "all-L-Rv"), ("+Rv", "B+F+L+Rv", "-Rv", "all-Rv"),
             ("+S", "B+F+L+Rv+S", "-S", "all-S"), ("+U", "all", "-U", "all-U"), ("+R", "all+R", "+R", "all+R")]
    for added, variant, removed, other in pairs:
        lines.append([f"{added} / {removed}"] + [f"{ratio(w, 16, v, b):.2f}" for v, b in ((variant, "none"), (other, "all")) for w in PRUNED])
    table("Table 7: mean expansions per query, n = 16", ["Technique", *(f"{side}: {name}" for side in ("add", "remove") for name in PRUNED.values())], lines)
    print("\nPruning in the text (Nested Joins and Selections, with maps)")
    print(f"  Memo entries with all techniques, relative to none, n = 16: {both(16, 'all', 'none', 'memo_entries')}")
    print(f"  Expansions with none, relative to 3^16: " + " and ".join(f"{100 * mean(w, 16, 'none') / 3 ** 16:.1f}%" for w in PRUNED))
    print(f"  Expansions relative to none, n = 12: B {both(12, 'B', 'none')}; B and F {both(12, 'B+F', 'none')}")
    print(f"  Expansions with R relative to without, n = 16: without L {both(16, 'B+F+R', 'B+F')}; with all techniques {both(16, 'all+R', 'all')}")
    print("  Expansions without U relative to all: " + "; ".join(f"n = {n}: " + " and ".join(f"{ratio(w, n, 'all-U', 'all'):.4f}" for w in PRUNED) for n in (8, 16)))
    print(f"  With S only, relative to all, n = 16: expansions {both(16, 'S', 'all')}, memo entries {both(16, 'S', 'all', 'memo_entries')}")
    costs = collections.defaultdict(list)
    for (workload, n, _), queries in runs.runs.items():
        for query, row in queries.items():
            costs[workload, n, query].append(float(row["cost"]))
    different = sum(max(c) - min(c) > EQUAL * max(c) for c in costs.values())
    print(f"  Queries for which the techniques change the plan cost: {different} of {len(costs)}")


def print_pruning_times(directory):
    runs = Runs(read(directory, "pruning_times.csv"), "variant")
    if not runs.runs:
        return
    lines = []
    for n in (12, 14, 16):
        line = [n]
        for workload in PRUNED:
            line += [number(1e3 * runs.median(workload, n, v)) if 1e3 * runs.median(workload, n, v) < 999.5
                     else f"{1e3 * runs.median(workload, n, v):,.0f}" for v in ("none", "all")]
            line.append(f"{runs.geometric_mean(workload, n, 'none', 'all', 'seconds'):.2f}x")
        lines.append(line)
    table("Table 8: median optimization time [ms] without pruning and with all techniques, geometric mean speedup",
          ["n", *(f"{name}: {column}" for name in PRUNED.values() for column in ("none", "all", "speedup"))], lines)

    lines, everything = [], ([], [])
    for workload, name in PRUNED.items():
        times = [[t for n in runs.sizes(workload) for _, t in sorted(runs.values(workload, n, v, "seconds").items())] for v in ("all-S", "all")]
        for total, part in zip(everything, times):
            total += part
        lines.append([name, *times])
    lines.append(["All queries", *everything])
    table("Table 9: total optimization time [ms] without and with symmetry pruning, geometric mean speedup",
          ["Workload", "Cases", "Without S", "With S", "Speedup"],
          [[name, len(slow), f"{1e3 * sum(slow):,.0f}", f"{1e3 * sum(fast):,.0f}", f"{geometric_mean([a / b for a, b in zip(slow, fast)]):.2f}x"]
           for name, slow, fast in lines])

    def speedups(variant, n=16):
        return " and ".join(f"{runs.geometric_mean(w, n, variant, 'all', 'seconds'):.2f}x" for w in PRUNED)

    slow, fast = everything
    print(f"  Largest speedup by S for a query: {max(a / b for a, b in zip(slow, fast)):.1f}x; total time saved: {100 * (1 - sum(fast) / sum(slow)):.1f}%")
    print(f"  Time relative to all techniques, n = 16: without S {speedups('all-S')}; S only {speedups('S')}; with R {speedups('all+R')}")
    print(f"  Slowest query with all techniques: {max(fast):.2f} s")


def print_counting(directory):
    for mode, title in (("bag", "bag semantics"), ("distinct", "DISTINCT")):
        runs = Runs(read(directory, f"counting/{mode}.*.csv"))
        if not runs.runs:
            return
        sizes = runs.sizes("counting")
        table(f"Table 10: counting semijoins, {title}", ["n", *sizes],
              [["No semijoins" if a == "TDBypass" else a, *(number(runs.geometric_mean("counting", n, a, "TDBypass+counting")) for n in sizes)]
               for a in ["TDBypass", *SYSTEMS]])
        ratios = [r for n in sizes for r in runs.ratios("counting", n, "TDBypass", "TDBypass+counting")]
        print(f"  Counting semijoins yield cheaper plans for {sum(r > 1 + EQUAL for r in ratios)} of {len(ratios)} queries, at most {number(max(ratios))} times.")


def by_group(directory, pattern):
    """The JOB queries of all sizes together, by workload and algorithm."""
    rows = [{**row, "n": 0} for row in read(directory, pattern) if row["workload"] in JOB]
    return Runs(rows)


def print_job(directory):
    runs = by_group(directory, "job/job*.csv")
    if not runs.runs:
        return
    table("Figure 7: plan costs on the Join Order Benchmark", ["Optimizer", *JOB.values()],
          [[a, *("no plan" if len(ratios := runs.ratios(w, 0, a, "TDBypass+all")) < len(runs.values(w, 0, "TDBypass+all", "cost")) else number(geometric_mean(ratios)) for w in JOB)]
           for a in ["TDBypass+all", *SYSTEMS, "TCombined"]])
    largest, workload, group, algorithm = max((row_ratio, w, q, a) for w in JOB for a in SYSTEMS for q, cost in runs.values(w, 0, a, "cost").items()
                                              for row_ratio in [cost / runs.values(w, 0, "TDBypass+all", "cost")[q]])
    print(f"  Largest ratio: {number(largest)} ({algorithm}, {JOB[workload].lower()}, query {group})")
    times = by_group(directory, "job/times.*.csv")
    for w, name in JOB.items():
        seconds = times.values(w, 0, "TDBypass", "seconds").values()
        print(f"  Optimization time of TDBypass, {name.lower()}: median {1e3 * statistics.median(seconds):.2f} ms, at most {max(seconds):.2f} s")


def print_extensions(directory):
    synthetic = Runs(read(directory, "extensions/*.csv"))
    if not synthetic.runs:
        return
    lines = []
    for title, group in (("Deep", DEEP), ("Conditional", CONDITIONAL)):
        cells = [synthetic.ratios(w, n, "TDBypass", "TDBypass+sharing") for w in group for n in synthetic.sizes(w)]
        improved, means = [sum(r > 1 + EQUAL for r in ratios) for ratios in cells], [geometric_mean(ratios) for ratios in cells]
        lines.append(["Sharing", title, f"{min(improved)} to {max(improved)}", f"{min(means):.2f} to {max(means):.2f}", number(max(map(max, cells)))])
    runs = by_group(directory, "extensions/job*.csv")
    for extension in ("sharing", "implications"):
        for w, name in JOB.items():
            ratios = runs.ratios(w, 0, "TDBypass", f"TDBypass+{extension}")
            lines.append([extension.capitalize(), f"JOB, {name.lower()}", sum(r > 1 + EQUAL for r in ratios), f"{geometric_mean(ratios):.3g}", f"{max(ratios):.3g}"])
    table("Table 11: plan cost without an extension relative to the cost with it", ["Extension", "Workload", "Improved", "Geo. mean", "Max"], lines)
    pairs = [(w, n, e) for w, n, e in synthetic.runs if e in ("TDBypass+sharing", "TDBypass+implications")]
    ratios = [r for w, n, e in pairs for r in synthetic.ratios(w, n, "TDBypass", e)]
    count = sum(map(len, synthetic.runs.values()))
    print(f"  {count:,} runs, {len(ratios):,} of them with an extension, which makes the plan more expensive in {sum(r < 1 - EQUAL for r in ratios)}")


if __name__ == "__main__":
    results = sys.argv[1] if len(sys.argv) > 1 else "results"
    if not os.path.isdir(results):
        sys.exit(f"no directory {results}")
    for experiment in (print_workloads, print_costs, print_times, print_expansions, print_pruning_times, print_counting, print_job, print_extensions):
        experiment(results)
