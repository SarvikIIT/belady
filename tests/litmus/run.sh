#!/usr/bin/env bash
# run.sh: checks the two lock-free protocols with the model checker herd7 (Ubuntu: herdtools7).
#
# herd7 tries every behaviour that the C11 memory model allows, on any hardware. Here it answers one
# question: can the reader end up with wrong data? "Never" is a proof for these small programs: one
# writer, one reader, one entry that changes. No stress test can give that.
#
# "race" means that a plain variable can be written while it is being read. For refcount*.litmus
# that stands for destroying an object while a reader still uses it.
#
# Usage: tests/litmus/run.sh            checks all files, fails if one gives an unexpected answer
#        tests/litmus/run.sh FILE       shows the answer for one file
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
answer() {
    herd7 -set-libdir "$here/herd" -model rc11.cat "$1" |
        awk '/^Undef/ {race = "+race"} /^Observation/ {answer = $3} END {print answer race}'
}
if [ $# -eq 1 ]; then
    echo "wrong data: $(answer "$1")"; exit
fi
failed=0
while read -r name expected; do
    actual=$(answer "$here/$name.litmus")
    printf '%-26s wrong data: %-15s (expected: %s)\n' "$name" "$actual" "$expected"
    [ "$actual" = "$expected" ] || failed=1
done <<'LIST'
seqlock Never
seqlock_nofence Sometimes
seqlock_no_writer_fence Sometimes
seqlock_no_reader_fence Sometimes
seqlock_release_store Sometimes
seqlock_acquire_load Sometimes
refcount Never
refcount_no_second_look Sometimes
refcount_relaxed_ref Sometimes+race
refcount_relaxed_release Never+race
refcount_stray Never
refcount_stray_undone Sometimes
LIST
exit $failed
