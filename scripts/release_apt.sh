#!/usr/bin/env bash
# Ubuntu 24.04 hosted runners also configure unrelated third-party feeds.
# Use the runner's signed Ubuntu mirrors and, for the runtime, our pinned LLVM source.
set -euo pipefail
sources=$(mktemp -d)
trap 'rm -rf "$sources"' EXIT
chmod 755 "$sources"
cp /etc/apt/sources.list.d/ubuntu.sources "$sources/"
if [[ ${1:-} == --llvm ]]; then
    cp /etc/apt/sources.list.d/llvm-22.list "$sources/"
    shift
fi
apt=(sudo apt-get -o Dir::Etc::sourcelist=/dev/null -o "Dir::Etc::sourceparts=$sources" -o Acquire::Retries=3)
"${apt[@]}" update
"${apt[@]}" install -y --no-install-recommends "$@"
