#!/bin/sh
# Check out one pinned commit of a git repository, from the first URL that has
# it. Git names a commit by the hash of its content and checks that on arrival,
# so a mirror needs no trust: it can fail to serve the pin, but not alter it.
#
# Usage: fetch-git-pin.sh <destdir> <commit> <url>...
set -eu

[ $# -ge 3 ] || {
    echo "usage: fetch-git-pin.sh <destdir> <commit> <url>..." >&2
    exit 1
}
dest=$1
pin=$2
shift 2

# Leave a host that stops sending, rather than wait for it.
export GIT_TERMINAL_PROMPT=0 GIT_HTTP_LOW_SPEED_LIMIT=1000
export GIT_HTTP_LOW_SPEED_TIME=30

mkdir -p "$dest"
[ -d "$dest/.git" ] || git -C "$dest" init -q
if ! git -C "$dest" cat-file -e "$pin^{commit}" 2>/dev/null; then
    for url in "$@"; do
        echo "  FETCH   $url"
        if git -C "$dest" fetch -q --depth=1 "$url" "$pin"; then
            break
        fi
        echo "  ...failed, trying the next mirror" >&2
    done
fi
git -C "$dest" cat-file -e "$pin^{commit}" 2>/dev/null || {
    echo "fetch-git-pin.sh: no mirror served $pin" >&2
    exit 1
}
# A stray edit or an older build must not leak into the tree.
git -C "$dest" checkout -q --force --detach "$pin"
git -C "$dest" clean -ffdxq
