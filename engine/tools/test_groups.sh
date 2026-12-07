# SPDX-License-Identifier: GPL-3.0-or-later
test_skip() { printf '%s\n' "$@" >> "$test_skip_file"; }

test_group_call() {
    test_skip_file=$test_log_dir/$1.skipped
    : > "$test_skip_file"
    set -e
    "test_group_${1//-/_}"
}

test_groups_marks() {
    local line name rest
    declare -gA test_solo=()
    while IFS= read -r line; do
        line=${line%$'\r'}
        [[ $line == *:* ]] || continue
        name=${line%%:*}
        rest=" ${line#*:} "
        rest=${rest//$'\t'/ }
        [[ $rest != *" @solo "* ]] || test_solo[$name]=1
    done < "$1"
}

test_groups_check() {
    local group
    for group in "$@"; do
        declare -F "test_group_${group//-/_}" > /dev/null || { echo "test groups: no function for group $group" >&2; return 1; }
    done
}

test_group_done() {
    local group=$1 rc=$2 took=$3
    test_rc[$group]=$rc
    test_took[$group]=$took
    if (( rc )); then
        echo "test group $group: FAILED (exit $rc) in $took s"
    else
        echo "test group $group: ok in $took s"
    fi
}

test_groups_serial() {
    local group rc start
    for group in "${test_order[@]}"; do
        echo "== test group $group"
        start=$SECONDS
        ( test_group_call "$group" )
        rc=$?
        test_group_done "$group" "$rc" $((SECONDS - start))
        if (( rc )); then
            test_first_failed=$group
            return "$rc"
        fi
    done
}

test_groups_parallel() {
    local jobs=$1 group index rc limit=${#test_order[@]} picked
    local -a pending=() solo=()
    local -A index_of=() pid_group=() pid_start=()
    for index in "${!test_order[@]}"; do
        group=${test_order[$index]}
        index_of[$group]=$index
        if [[ -n ${test_solo[$group]:-} ]]; then solo+=("$group"); else pending+=("$group"); fi
    done
    echo "== test groups: ${#pending[@]} in parallel ($jobs at a time), ${#solo[@]} alone at the end${solo[*]:+ (${solo[*]})}"
    test_launch() {
        local group=$1
        ( test_group_call "$group" ) > "$test_log_dir/$group.log" 2>&1 &
        pid_group[$!]=$group
        pid_start[$!]=$SECONDS
    }
    test_reap() {
        local done_pid
        rc=0
        wait -n -p done_pid "${!pid_group[@]}" || rc=$?
        group=${pid_group[$done_pid]}
        unset "pid_group[$done_pid]"
        test_group_done "$group" "$rc" $((SECONDS - ${pid_start[$done_pid]}))
        if (( rc && ${index_of[$group]} < limit )); then limit=${index_of[$group]}; fi
    }
    while :; do
        while (( ${#pid_group[@]} < jobs )); do
            picked=
            for index in "${!pending[@]}"; do
                group=${pending[$index]}
                (( ${index_of[$group]} < limit )) || continue
                picked=$group
                unset "pending[$index]"
                break
            done
            [[ -n $picked ]] || break
            test_launch "$picked"
        done
        (( ${#pid_group[@]} )) || break
        test_reap
    done
    for group in "${solo[@]}"; do
        (( ${index_of[$group]} < limit )) || continue
        test_launch "$group"
        test_reap
    done
    for group in "${test_order[@]}"; do
        if [[ -z ${test_rc[$group]:-} ]]; then
            echo "-- test group $group: not run, an earlier group failed"
            continue
        fi
        if (( ${test_rc[$group]} )); then
            echo "-- test group $group: FAILED (exit ${test_rc[$group]}) in ${test_took[$group]} s, log out of $test_log_dir/$group.log:"
        else
            echo "-- test group $group: ok in ${test_took[$group]} s"
        fi
        cat "$test_log_dir/$group.log"
    done
    echo "== test groups done"
    for group in "${test_order[@]}"; do
        if [[ -n ${test_rc[$group]:-} ]] && (( ${test_rc[$group]} )); then
            test_first_failed=$group
            return "${test_rc[$group]}"
        fi
    done
}

test_groups_run() {
    local jobs=${BB_TEST_JOBS:-${BB_JOBS:-4}} rc=0 errexit=
    [[ $- != *e* ]] || errexit=1
    set +e
    declare -gA test_rc=() test_took=()
    test_first_failed=
    mkdir -p "$test_log_dir"
    rm -f "$test_log_dir"/*.log "$test_log_dir"/*.skipped
    if ! test_groups_check "${test_order[@]}"; then
        [[ -z $errexit ]] || set -e
        return 1
    fi
    if [[ ${BB_TEST_PARALLEL:-1} != 0 ]] && (( BASH_VERSINFO[0] > 5 || BASH_VERSINFO[0] == 5 && BASH_VERSINFO[1] >= 1 )) && (( jobs > 1 )); then
        test_groups_parallel "$jobs"
        rc=$?
    else
        echo "test groups: one after another (BB_TEST_PARALLEL=${BB_TEST_PARALLEL:-1}, bash $BASH_VERSION, $jobs job(s))"
        test_groups_serial
        rc=$?
    fi
    test_skipped_tests=()
    local group name
    for group in "${test_order[@]}"; do
        [[ -f $test_log_dir/$group.skipped ]] || continue
        while IFS= read -r name; do [[ -z $name ]] || test_skipped_tests+=("$name"); done < "$test_log_dir/$group.skipped"
    done
    if (( rc )); then
        echo "test groups: FAILED, the first failing group is $test_first_failed (exit $rc)"
    else
        echo "test groups: ${#test_order[@]} passed"
    fi
    [[ -z $errexit ]] || set -e
    return "$rc"
}
