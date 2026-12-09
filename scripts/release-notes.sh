#!/bin/sh
# Print the Markdown body of a version's entry. Fail if the entry is missing or empty.
set -eu

version=${1:?Usage: release-notes.sh VERSION}
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

if ! notes=$(awk -v heading="## [$version]" '
    /^## / {
        if (found) exit
        found = $0 == heading || index($0, heading " - ") == 1
        next
    }
    found && (/[^[:space:]]/ || started) {
        started = 1
        print
    }
    END { if (!started) exit 1 }
' "$root/CHANGELOG.md"); then
    printf 'Add a non-empty entry for %s to CHANGELOG.md before publishing.\n' "$version" >&2
    exit 1
fi

printf '%s\n' "$notes"
