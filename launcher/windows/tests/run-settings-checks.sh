#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
launcher=$(cd "$(dirname "$0")/.." && pwd)
writer=${1:-$launcher/../engine/out/settings-writes-test}
cycles=${SETTINGS_STRESS_CYCLES:-300}
if [[ -d /c/msys64/clang64/bin ]]; then PATH="/c/msys64/clang64/bin:$PATH"; fi
if [[ -f $writer.exe ]]; then writer=$writer.exe; fi
publish="$launcher/LanternLauncher/publish-linux.sh"
refused=$(mktemp -d)
for args in "$refused/out" "$refused/out 0.9" "$refused/out v0.9.43"; do
    if LANTERN_LAUNCHER_TREE="$refused/tree" bash "$publish" $args >/dev/null 2>&1; then
        echo "FAILED: publish-linux.sh ran with '$args' (it must refuse without an X.Y.Z version)"
        rm -rf "$refused"
        exit 1
    fi
    if [[ -e $refused/tree || -e $refused/out ]]; then
        echo "FAILED: publish-linux.sh touched files before refusing '$args'"
        rm -rf "$refused"
        exit 1
    fi
done
rm -rf "$refused"
echo "publish-linux.sh refuses to run without a version"
if ! command -v dotnet >/dev/null 2>&1; then
    echo "SKIPPED: launcher settings checks need dotnet (.NET 8 SDK)"
    exit 0
fi
rid=()
if [[ $(uname -s) == Linux ]]; then rid=(-r linux-x64); fi

timeout 300 dotnet build "${rid[@]}" "$launcher/tests/SettingsChecks" --nologo -v q
timeout 300 dotnet build "${rid[@]}" "$launcher/tests/SaveEditorChecks" --nologo -v q
timeout 300 dotnet run --no-build "${rid[@]}" --project "$launcher/tests/SaveEditorChecks"
timeout 300 dotnet run --no-build "${rid[@]}" --project "$launcher/tests/SettingsChecks"
if [[ -x $writer ]]; then
    timeout 300 dotnet run --no-build "${rid[@]}" --project "$launcher/tests/SettingsChecks" -- --round-trip "$writer"
    timeout 300 dotnet run --no-build "${rid[@]}" --project "$launcher/tests/SettingsChecks" -- --ini-stress "$writer" "$cycles"
else
    echo "SKIPPED: round-trip and ini-stress (no engine writer at $writer; engine/build.sh --test builds it)"
fi
