#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
launcher=$(cd "$(dirname "$0")/.." && pwd)
engine=$(cd "$launcher/../engine" && pwd)
logs=${1:-}
crash_test=${2:-$engine/out/ingame-crash-test}
if [[ -f $crash_test.exe ]]; then crash_test=$crash_test.exe; fi
if ! command -v dotnet >/dev/null 2>&1; then
    echo "SKIPPED: in-game checks need dotnet (.NET 8 SDK)"
    exit 0
fi
rid=()
if [[ $(uname -s) == Linux ]]; then rid=(-r linux-x64); fi
timeout 300 dotnet build "${rid[@]}" "$launcher/tests/InGameChecks" --nologo -v q
timeout 300 dotnet run --no-build "${rid[@]}" --project "$launcher/tests/InGameChecks" -- check "$engine/tests/golden/ingame" "$engine/tests/ingame-logs"
if [[ -z $logs || ! -d $logs ]]; then
    echo "SKIPPED: real session logs compare (give a folder of session logs as the first argument)"
    exit 0
fi
if [[ ! -x $crash_test ]]; then
    echo "SKIPPED: real session logs compare (no $crash_test; engine/build.sh --test builds it)"
    exit 0
fi
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
timeout 600 dotnet run --no-build "${rid[@]}" --project "$launcher/tests/InGameChecks" -- real "$logs" "$work"
same=0 differ=0
for folder in "$work"/*/; do
    timeout 120 "$crash_test" --run "$folder/crash_context.txt" > /dev/null
    if cmp -s "$folder/crash_summary.txt" "$folder/launcher_summary.txt" && cmp -s "$folder/crash_cause.txt" "$folder/launcher_cause.txt"; then
        same=$((same + 1))
    else
        differ=$((differ + 1))
        echo "DIFFERS: $(cat "$folder/source.txt")"
        diff "$folder/launcher_cause.txt" "$folder/crash_cause.txt" | head -5 || true
        diff "$folder/launcher_summary.txt" "$folder/crash_summary.txt" | head -10 || true
    fi
done
echo "real session logs: $same match the launcher's crash summary byte for byte, $differ differ"
[[ $differ == 0 ]]
