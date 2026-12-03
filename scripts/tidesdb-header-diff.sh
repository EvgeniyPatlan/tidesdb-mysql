#!/usr/bin/env bash
# =============================================================================
#  tidesdb-header-diff.sh OLD_TAG NEW_TAG
#
#  Compare TidesDB's public header between two tags and report additions the
#  plugin has to handle by hand: new TDB_ERR_* codes (tdb_rc_to_ha and the
#  transient-error lists) and new enum values.
#
#  Exit status:
#    0  header found at both tags, nothing risky added
#    1  risky additions (printed on stdout)
#    2  could not check (header missing at a tag, or the GitHub API failed)
#
#  It fetches the whole header at each tag and diffs locally. The earlier check
#  read the `patch` field of the compare API for src/tidesdb.h; v10 moved the
#  header to include/db.h, and the API also omits `patch` for large diffs, so
#  both cases looked like "no changes" and the check always passed.
#
#  Used by scripts/release-upstream-bump.sh and
#  .github/workflows/check-upstream-tidesdb.yml. Needs an authenticated `gh`.
# =============================================================================
set -uo pipefail

OLD="${1:?usage: $0 OLD_TAG NEW_TAG}"
NEW="${2:?usage: $0 OLD_TAG NEW_TAG}"
REPO="${TIDESDB_REPO:-tidesdb/tidesdb}"
# Newest layout first. A tag is read at the first path it has.
CANDIDATES=(include/db.h src/tidesdb.h)

fetch_header() { # tag outfile -> prints the path used; fails if none exists
    local tag=$1 out=$2 path
    for path in "${CANDIDATES[@]}"; do
        if gh api -H 'Accept: application/vnd.github.raw' \
            "repos/$REPO/contents/$path?ref=$tag" >"$out" 2>/dev/null && [ -s "$out" ]; then
            echo "$path"
            return 0
        fi
    done
    return 1
}

tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT

old_path=$(fetch_header "$OLD" "$tmp/old.h") || {
    echo "cannot read the public header of $REPO at $OLD (tried: ${CANDIDATES[*]})" >&2
    exit 2
}
new_path=$(fetch_header "$NEW" "$tmp/new.h") || {
    echo "cannot read the public header of $REPO at $NEW (tried: ${CANDIDATES[*]})" >&2
    exit 2
}
echo "comparing $OLD:$old_path with $NEW:$new_path" >&2

risky=$(diff -u "$tmp/old.h" "$tmp/new.h" |
    grep -E '^\+#define[[:space:]]+TDB_ERR_|^\+[[:space:]]*TDB_[A-Z0-9_]+[[:space:]]*(=|,)' || true)
if [ -n "$risky" ]; then
    printf '%s\n' "$risky"
    exit 1
fi
exit 0
