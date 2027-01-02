#! /usr/bin/env bash

set -eou pipefail

cd "$(dirname "$0")"

version="$(cat zig_version.txt)"

if [ -e "zig-$version/zig" ]; then
	touch "zig-$version/zig" # let ninja know it doesn't need to rerun this
	exit
fi

wget --continue --no-verbose "https://ziglang.org/download/$version/zig-x86_64-linux-$version.tar.xz"
echo "3581863e3cbcfd0fce0efc682ce7e9e93da96668a977791d356a26d2a7e9b17a zig-x86_64-linux-$version.tar.xz" | sha256sum -c
tar --touch --no-same-owner -xf "zig-x86_64-linux-$version.tar.xz"
rm "zig-x86_64-linux-$version.tar.xz"

# ninja makes the zig dir for some reason, --no-target-directory overwrites an existing empty dir
mv --no-target-directory "zig-x86_64-linux-$version" "zig-$version"
