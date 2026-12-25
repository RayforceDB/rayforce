#!/bin/sh
# Exercise each control in a fresh process. Only this driver expects failure.
set -eu
trace=$(mktemp)
trap 'rm -f "$trace"' EXIT
check() {
    status=0
    build/scan-trace "$1" >"$trace" || status=$?
    cat "$trace"
    test "$status" = "$2"
    for step in reported new-pool gated; do
        floor=7864320
        if [ "$step" = gated ]; then floor=3670016; fi
        grep -q "^$step .*floor=$floor excluded=0 .* $3$" "$trace"
        grep -q "^$step .* $4" "$trace"
        if [ "$1" = drop ]; then
            # The same task must see a positive midpoint, then an uncached
            # range, then lose the advice for that exact range.
            awk -v step="$step" '
                $1 != step { next }
                $4 == "probe" && $5 == "A" && $NF == "present" { positive[$2] = 1 }
                $4 == "range" && $5 == "A" && $NF == "absent" && positive[$2] {
                    cold[$2, $6, $7] = 1
                }
                $4 == "dropped" && cold[$2, $6, $7] { found = 1 }
                END { exit !found }
            ' "$trace"
        fi
    done
    test "$(grep -c ' touched=ffff$' "$trace")" = 24
}
check normal 0 PASS 'advice A'
check evict 1 SHORT 'probe A .*rc=0 errno=0 absent'
check error 1 SHORT 'probe A .*rc=-1 errno=11 error'
check cached 1 SHORT 'range A .*cached'
check drop 1 SHORT 'dropped A'

# Seven full chunks reach the floor in all four cases. Only a cached
# first range justifies the absence of the eighth request.
summary='^gated requested=3670016 floor=3670016 excluded=0 forwarded=3670016'
for mode in drop-one omit-one cache-one; do
    status=0
    build/scan-trace "$mode" >"$trace" || status=$?
    cat "$trace"
    grep -q '^gated task=0 .*probe A .* present$' "$trace"
    range='^gated task=0 .*range A off=65536 len=458752'
    if [ "$mode" = cache-one ]; then
        test "$status" = 0
        grep -q "$range .* cached$" "$trace"
        grep -q "$summary missing=0 PASS$" "$trace"
    else
        test "$status" = 1
        grep -q "$range .* absent$" "$trace"
        grep -q "$summary missing=1 INVALID$" "$trace"
        if [ "$mode" = drop-one ]; then
            grep -q '^gated task=0 .*dropped A off=65536 len=458752$' "$trace"
        elif grep -Eq '^gated task=0 .*(advice|dropped) ' "$trace"; then
            exit 1
        fi
    fi
done

# Lose the entire decision before the range check, at the same byte count.
status=0
build/scan-trace lost-decision >"$trace" || status=$?
cat "$trace"
test "$status" = 1
grep -q '^gated task=0 .*probe A off=32768 .* present$' "$trace"
grep -q '^gated task=0 .*missing decision A off=65536 len=458752$' "$trace"
grep -q "$summary missing=1 INVALID$" "$trace"

for mode in normal lost-decision; do
    status=0
    build/scan-trace "$mode" >/dev/full 2>"$trace" || status=$?
    test "$status" = 2
    grep -q '^scan-trace output failed$' "$trace"
done
