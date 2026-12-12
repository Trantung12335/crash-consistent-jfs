#!/usr/bin/env bash
# Functional test of the jfs command-line tool, including a manual crash + recovery.
set -u
J=./build/jfs
T=build/tmp/cli_$$
mkdir -p "$T"
IMG="$T/cli.img"
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }

$J mkfs "$IMG" --blocks 1024 --mode data >/dev/null
check mkfs_refuses_overwrite '! $J mkfs "$IMG" 2>/dev/null'
check refuses_device '! $J fsck /dev/null 2>/dev/null'
$J mkdir "$IMG" /docs
printf 'hello world' | $J write "$IMG" /docs/a.txt 0
printf '!!' | $J append "$IMG" /docs/a.txt
check cat_roundtrip '[ "$($J cat "$IMG" /docs/a.txt)" = "hello world!!" ]'
$J mv "$IMG" /docs/a.txt /b.txt
check ls_after_mv '$J ls "$IMG" / | grep -q "b.txt"'
check stat_size '$J stat "$IMG" /b.txt | grep -q "size=13"'
check rmdir_empty '$J rmdir "$IMG" /docs'
check rm_missing_fails '! $J rm "$IMG" /nope 2>/dev/null'
check fsck_ok '$J fsck "$IMG" | grep -q "\"ok\":true"'

# crash right after the commit block of "create /x" (3 blocks -> commit is write 5)
$J --crash-after 5 create "$IMG" /x; rc=$?
check crash_exit_code '[ $rc -eq 77 ]'
check fsck_sees_unrecovered_journal '! $J fsck "$IMG" >/dev/null'
check recover_replays '$J recover "$IMG" | grep -q replayed'
check fsck_ok_after_recovery '$J fsck "$IMG" | grep -q "\"ok\":true"'
check created_after_recovery '$J ls "$IMG" / | grep -q "^x"'
check dump_works '$J dump "$IMG" | grep -q "journal: seq="'

$J --trace "$T/t.jsonl" create "$IMG" /y
check trace_has_commit 'grep -q "\"ev\":\"commit\"" "$T/t.jsonl"'

# bench smoke tests: one CSV row per repetition
./build/bench --mode data --ops 20 --reps 2 --work "$T" --csv "$T/b.csv" >/dev/null 2>&1
check bench_rows '[ "$(wc -l < "$T/b.csv")" -eq 3 ]'
./build/bench --recovery --reps 2 --work "$T" --csv "$T/r.csv" >/dev/null 2>&1
check bench_recovery_rows '[ "$(grep -c replayed "$T/r.csv")" -eq 10 ]'

rm -rf "$T"
[ $fail -eq 0 ] && echo "cli: all passed" || echo "cli: FAILED"
exit $fail
