#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
scratch=$PWD/out/test-tmp/group-runner-$$
mkdir -p "$scratch" || { echo "FAIL: group-runner-test: cannot make $scratch"; exit 1; }
[[ -d $scratch ]] || { echo "FAIL: group-runner-test: no scratch folder"; exit 1; }
trap 'rm -rf "$scratch"' EXIT
source tools/test_groups.sh
failures=0
fail() { echo "FAIL: group-runner-test: $*"; failures=$((failures + 1)); }

printf '%s\n' 'g-first: tests/a.cpp' 'g-plant: tests/b.cpp' 'g-slow: tests/c.cpp' 'g-solo: @solo tests/d.cpp' \
    'g-three: tests/e.cpp' 'g-key1: tests/f.cpp' 'g-key2: tests/g.cpp' 'g-skips: tests/h.cpp' \
    'g-solo2: tests/i.cpp @solo' > "$scratch/groups.txt"
test_groups_marks "$scratch/groups.txt"
[[ ${test_solo[g-solo]:-} == 1 && ${test_solo[g-solo2]:-} == 1 && -z ${test_solo[g-first]:-} ]] || fail "@solo marks not read"

stamp() { printf '%s %s %s\n' "$1" "$2" "$(date +%s%N)" >> "$scratch/times"; }
test_group_g_first() { stamp g-first start; echo "first says hello"; sleep 1; stamp g-first end; }
test_group_g_plant() { stamp g-plant start; echo "plant before"; if [[ ${PLANT:-1} == 1 ]]; then false; fi; echo "plant after"; stamp g-plant end; }
test_group_g_slow() { stamp g-slow start; sleep 2; echo "slow done"; stamp g-slow end; }
test_group_g_solo() { stamp g-solo start; sleep 1; echo "solo done"; stamp g-solo end; }
test_group_g_three() { stamp g-three start; echo "three before"; if [[ ${THREE:-1} == 1 ]]; then exit 3; fi; stamp g-three end; }
test_group_g_key1() { stamp g-key1 start; sleep 1; stamp g-key1 end; }
test_group_g_key2() { stamp g-key2 start; sleep 1; stamp g-key2 end; }
test_group_g_skips() { stamp g-skips start; test_skip planted-skip-a; test_skip planted-skip-b; stamp g-skips end; }
test_group_g_solo2() { stamp g-solo2 start; echo "solo2 done"; stamp g-solo2 end; }
all=(g-first g-plant g-slow g-solo g-three g-key1 g-key2 g-skips g-solo2)

run() {
    local mode=$1 out=$scratch/$1-$2.out
    rm -f "$scratch/times"
    test_log_dir=$scratch/logs-$1-$2
    set +e
    BB_TEST_PARALLEL=$([[ $mode == parallel ]] && echo 1 || echo 0) BB_TEST_JOBS=4 test_groups_run > "$out" 2>&1
    run_rc=$?
    set -e
    run_first=$test_first_failed
    run_ran=$(for g in "${test_order[@]}"; do [[ -n ${test_rc[$g]:-} ]] && printf '%s=%s ' "$g" "${test_rc[$g]}"; done; true)
    run_skipped="${test_skipped_tests[*]}"
    cp -f "$scratch/times" "$scratch/$1-$2.times" 2>/dev/null || : > "$scratch/$1-$2.times"
}
first_start() { awk -v g="$1" '$1 == g && $2 == "start" { print $3; exit }' "$2"; }
last_end() { awk -v g="$1" '$1 == g && $2 == "end" { t = $3 } END { print t }' "$2"; }

test_order=("${all[@]}")
run serial planted
serial_rc=$run_rc serial_first=$run_first serial_ran=$run_ran
run parallel planted
parallel_rc=$run_rc parallel_first=$run_first parallel_ran=$run_ran
[[ $serial_rc == 1 && $parallel_rc == 1 ]] || fail "planted false: serial exit $serial_rc, parallel exit $parallel_rc, both must be 1"
[[ $serial_first == g-plant && $parallel_first == g-plant ]] || fail "planted false: first failing group serial $serial_first, parallel $parallel_first"
[[ $serial_ran == "g-first=0 g-plant=1 " ]] || fail "serial ran $serial_ran"
for g in g-first g-plant; do [[ " $parallel_ran " == *" $g="* ]] || fail "parallel did not run $g, which comes before the failure"; done
[[ " $parallel_ran " != *" g-solo="* && " $parallel_ran " != *" g-solo2="* ]] || fail "parallel ran a solo group after an earlier group failed: $parallel_ran"
grep -q "plant after" "$scratch/logs-parallel-planted/g-plant.log" && fail "errexit is off inside a parallel group (plant after printed)"
grep -q "plant after" "$scratch/serial-planted.out" && fail "errexit is off inside a serial group (plant after printed)"
grep -q "plant before" "$scratch/parallel-planted.out" || fail "the failing group's log is not printed"
grep -q "the first failing group is g-plant (exit 1)" "$scratch/parallel-planted.out" || fail "parallel does not name the first failing group"
grep -q "the first failing group is g-plant (exit 1)" "$scratch/serial-planted.out" || fail "serial does not name the first failing group"

PLANT=0 run serial three
serial_rc=$run_rc serial_first=$run_first
PLANT=0 run parallel three
[[ $serial_rc == 3 && $run_rc == 3 && $serial_first == g-three && $run_first == g-three ]] || fail "exit 3: serial $serial_rc $serial_first, parallel $run_rc $run_first"

PLANT=0 THREE=0 run serial pass
serial_rc=$run_rc serial_ran=$run_ran serial_skipped=$run_skipped
PLANT=0 THREE=0 run parallel pass
[[ $serial_rc == 0 && $run_rc == 0 ]] || fail "passing run: serial exit $serial_rc, parallel exit $run_rc"
[[ $serial_ran == "$run_ran" ]] || fail "passing run: serial ran '$serial_ran', parallel ran '$run_ran'"
[[ $serial_skipped == "planted-skip-a planted-skip-b" && $run_skipped == "$serial_skipped" ]] || fail "skipped tests: serial '$serial_skipped', parallel '$run_skipped'"
times=$scratch/parallel-pass.times
solo_s=$(first_start g-solo "$times") solo_e=$(last_end g-solo "$times") solo2_s=$(first_start g-solo2 "$times")
for g in g-first g-slow g-three g-key1 g-key2 g-skips g-plant; do
    (( $(last_end "$g" "$times") <= solo_s )) || fail "solo group g-solo started before $g ended"
done
(( solo_e <= solo2_s )) || fail "the two solo groups overlapped"
fs=$(first_start g-first "$times") ss=$(first_start g-slow "$times") fe=$(last_end g-first "$times")
(( ss < fe )) || fail "g-first and g-slow did not run at the same time"
order=$(grep -oE '^-- test group [a-z0-9-]+' "$scratch/parallel-pass.out" | awk '{print $4}' | paste -sd' ' -)
[[ $order == "${all[*]}" ]] || fail "parallel logs are not printed in group order: $order"
grep -q "first says hello" "$scratch/parallel-pass.out" || fail "a group's output is missing from the parallel run"

test_order=(g-first g-missing)
set +e
test_log_dir=$scratch/logs-missing test_groups_run > "$scratch/missing.out" 2>&1
missing_rc=$?
set -e
(( missing_rc != 0 )) || fail "a group with no function passed"

if (( failures )); then echo "group-runner-test: $failures failed"; exit 1; fi
echo "group-runner-test: serial and parallel give the same exit, first failing group, groups before it and skipped tests; errexit holds in groups; @solo groups run last and alone"
