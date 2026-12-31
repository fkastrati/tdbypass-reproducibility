#!/usr/bin/env bash
# Builds the code, runs the experiments of the paper and prints their tables. README.md describes the steps and settings.
# usage: ./reproduce.sh [step ...]    steps: workloads costs times pruning counting job extensions (default: all)
set -eu
cd "$(dirname "$0")"

queries=${QUERIES:-50}
cores=$(getconf _NPROCESSORS_ONLN)
jobs=${JOBS:-$cores}
# Linux reports the memory in /proc/meminfo, macOS with sysctl.
if [ -r /proc/meminfo ]; then
  memory_gib=$(awk '/MemTotal/ {print int($2 / 1048576)}' /proc/meminfo)
else
  memory_gib=$(( $(sysctl -n hw.memsize) / 1073741824 ))
fi
# With all extensions, a query with n = 16 needs up to 58 GiB of memory.
large_jobs=${LARGE_JOBS:-$(( memory_gib >= 64 ? memory_gib / 64 : 1 ))}
export OUT=${OUT:-results}

deep="nested-joins nested-joins-maps selections selections-maps"
conditional="or-of-ands and-of-ors nested"
deep_sizes="8 10 12 14 16"
conditional_sizes=${CONDITIONAL_SIZES:-9 11 13 15}
systems=PostgreSQL,DuckDB,Oracle,CNF,DNF
job_workloads="job job-filter-ors job-disjunctive-joins"
job_groups="1 2 3 4 6 10 16 17 32"  # at most 16 predicates

comma() { echo "$*" | tr ' ' ','; }

# Runs a program that writes a CSV file, unless the file exists.
run() {
  local csv=$OUT/$1.csv; shift
  [ -s "$csv" ] && return 0
  mkdir -p "$(dirname "$csv")"
  "$@" --csv "$csv.partial" && mv "$csv.partial" "$csv"
}
export -f run
# Reads one call of `run` per line and executes them in parallel.
in_parallel() { xargs -P "$1" -L 1 bash -c 'run "$@"' run; }

# Table 3, and the queries with exchangeable predicates or an OR expansion.
workloads() {
  mkdir -p "$OUT"
  build/workloads "$(comma $deep)" "$(comma $deep_sizes)" 1 "$queries" "$OUT/workloads_deep.csv"
  build/workloads "$(comma $conditional)" "$(comma $conditional_sizes)" 1 "$queries" "$OUT/workloads_conditional.csv"
}

# Tables 4 and 5: one process per query and size. TDBypass with all extensions is the reference.
costs() {
  local one="--queries 1 --repetitions 1"
  for q in $(seq 1 "$queries"); do
    for w in $deep $conditional; do
      sizes=$deep_sizes; [[ " $conditional " = *" $w "* ]] && sizes=$conditional_sizes
      for n in 4 6 $sizes; do
        algorithms=TDBypass,$systems
        [ "$n" -le 6 ] && algorithms+=,OPT
        [ "$n" -le 10 ] && algorithms+=,FIX
        [ "$n" -lt 16 ] && algorithms+=,TDBypass+all
        echo "costs/$w.$n.$q build/compare --workload $w --sizes $n --first-query $q $one --algorithm $algorithms"
      done
    done
  done | in_parallel "$jobs"
  for q in $(seq 1 "$queries"); do
    for w in $deep $conditional; do
      sizes=$deep_sizes; [[ " $conditional " = *" $w "* ]] && sizes=$conditional_sizes
      [[ " $sizes " = *" 16 "* ]] || continue
      echo "costs/$w.16.$q.reference build/compare --workload $w --sizes 16 --first-query $q $one --algorithm TDBypass+all"
    done
  done | in_parallel "$large_jobs"
}

# Table 6: one run at a time. FIX with n = 10 takes about ten seconds per query, so FIX_JOBS queries run at a time.
times() {
  local all; all=$(comma $deep $conditional)
  run times/tdbypass build/compare --workload "$all" --sizes 4,6,8,10,12,14,16 --queries "$queries" --algorithm TDBypass
  run times/systems build/compare --workload "$all" --sizes 4,6,8,10,12,14,16 --queries "$queries" --algorithm "$systems"
  run times/opt build/compare --workload "$all" --sizes 4,6 --queries "$queries" --algorithm OPT
  run times/fix build/compare --workload "$all" --sizes 4,6,8 --queries "$queries" --algorithm FIX
  for q in $(seq 1 "$queries"); do
    for w in $deep $conditional; do
      echo "times/fix10/$w.$q build/compare --workload $w --sizes 10 --first-query $q --queries 1 --algorithm FIX"
    done
  done | in_parallel "${FIX_JOBS:-$(( (cores + 3) / 4 ))}"
}

# Table 7: the numbers of expansions. Tables 8 and 9: the times, one run at a time. B alone runs up to n = 12.
pruning() {
  for q in $(seq 1 "$queries"); do
    for w in nested-joins-maps selections-maps; do
      for n in $deep_sizes; do
        variants=none,B+F,B+F+R,B+F+L,B+F+L+Rv,B+F+L+Rv+S,S,all,all-F,all-L-Rv,all-Rv,all-S,all-U,all+R
        [ "$n" -le 12 ] && variants+=,B
        echo "pruning/$w.$n.$q build/pruning --workload $w --sizes $n --first-query $q --queries 1 --repetitions 1 --variant $variants"
      done
    done
  done | in_parallel "$jobs"
  run pruning_times build/pruning --workload nested-joins-maps,selections-maps --sizes "$(comma $deep_sizes)" \
    --queries "$queries" --variant none,S,all,all-S,all+R
}

# Table 10, which omits Oracle under DISTINCT.
counting() {
  for q in $(seq 1 "$queries"); do
    for n in 4 6 8 10 12 14 16; do
      common="build/compare --workload counting --sizes $n --first-query $q --queries 1 --repetitions 1 --algorithm TDBypass,TDBypass+counting"
      echo "counting/bag.$n.$q $common,$systems"
      echo "counting/distinct.$n.$q $common,${systems/Oracle,/} --distinct"
    done
  done | in_parallel "$jobs"
}

# Figure 7: the plan costs, then the times of TDBypass, one run at a time.
job() {
  for w in $job_workloads; do
    for g in $job_groups; do
      echo "job/$w.$g build/compare --workload $w --sizes 0 --first-query $g --queries 1 --repetitions 1 --algorithm TDBypass+all,$systems,TCombined"
    done
  done | in_parallel "$jobs"
  for w in $job_workloads; do
    for g in $job_groups; do
      run "job/times.$w.$g" build/compare --workload "$w" --sizes 0 --first-query "$g" --queries 1 --algorithm TDBypass
    done
  done
}

# Table 11.
extensions() {
  for q in $(seq 1 "$queries"); do
    for w in $deep $conditional; do
      sizes=$deep_sizes; [[ " $conditional " = *" $w "* ]] && sizes=$conditional_sizes
      for n in $sizes; do
        echo "extensions/$w.$n.$q build/compare --workload $w --sizes $n --first-query $q --queries 1 --repetitions 1 --algorithm TDBypass,TDBypass+sharing"
      done
    done
  done | in_parallel "$jobs"
  for w in $job_workloads; do
    for g in $job_groups; do
      echo "extensions/$w.$g build/compare --workload $w --sizes 0 --first-query $g --queries 1 --repetitions 1 --algorithm TDBypass,TDBypass+sharing,TDBypass+implications"
    done
  done | in_parallel "$jobs"
}

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build build -j
for step in ${*:-workloads costs times pruning counting job extensions}; do
  start=$SECONDS
  "$step"
  echo "$step: $((SECONDS - start)) s"
done
python3 tables.py "$OUT" | tee "$OUT/tables.txt"
