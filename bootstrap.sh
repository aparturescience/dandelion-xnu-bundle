#!/bin/bash
# Put the assembled XNU source tree in place (xnu-8796-hakios).
# The tree files and their git history are kept in meta/xnu-8796-hakios-git,
# because this bundle is one git repository of its own.
# Run this once after a fresh clone of the bundle.
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TREE="$HERE/xnu-8796-hakios"
GITDIR="$HERE/meta/xnu-8796-hakios-git"
if [ -d "$TREE/.git" ]; then
	echo "bootstrap: $TREE is already in place"
	exit 0
fi
[ -d "$GITDIR" ] || { echo "bootstrap: missing $GITDIR" >&2; exit 1; }
mkdir -p "$TREE"
cp -a "$GITDIR" "$TREE/.git"
git -C "$TREE" checkout -f -q hakios
echo "bootstrap: restored $TREE at $(git -C "$TREE" rev-parse --short HEAD)"
