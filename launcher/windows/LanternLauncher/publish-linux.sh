#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
launcher=${LANTERN_LAUNCHER_SRC:-$(cd -- "$(dirname -- "$0")/.." && pwd)}
usage="usage: publish-linux.sh <output folder> <version> [informational version]"
out=${1:?$usage}
version=${2:?$usage}
if [[ ! $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
    echo "publish-linux.sh: version must be X.Y.Z, got '$version'" >&2
    exit 2
fi
informational=${3:-$version}
tree=${LANTERN_LAUNCHER_TREE:-$HOME/lantern-launcher}
mkdir -p "$tree"
rsync -a --delete --exclude bin --exclude obj --exclude '*.user' \
    "$launcher/LanternLauncher" "$launcher/Shared" "$tree/"
find "$tree" -type f \( -name '*.cs' -o -name '*.csproj' -o -name '*.axaml' -o -name '*.json' -o -name '*.manifest' \) \
    -exec sed -i 's/\r$//' {} +
rm -rf "$out"
dotnet publish "$tree/LanternLauncher/LanternLauncher.csproj" -c Release -r linux-x64 \
    -p:Version="$version" -p:InformationalVersion="$informational" -o "$out" --nologo
rm -f "$out"/*.dbg "$out"/*.pdb
chmod 755 "$out/Lantern Engine"
