#!/bin/bash
# usage: glibc-floor.sh <max glibc> <elf>...: fails if a binary needs a newer glibc than <max>, or libstdc++.so.
set -eu
max=$1; shift; n=0
for b in "$@"; do
  need=$(objdump -T "$b" | grep -oE 'GLIBC_[0-9]+\.[0-9]+' | sort -uV | tail -1)
  [ -n "$need" ] || { echo "$b: found no glibc symbol versions, so nothing was checked"; exit 1; }
  [ "$(printf '%s\n' "GLIBC_$max" "$need" | sort -V | tail -1)" = "GLIBC_$max" ] ||
    { echo "$b needs $need, newer than $max"; exit 1; }
  ! objdump -p "$b" | grep -q 'NEEDED.*libstdc++' || { echo "$b needs the system's libstdc++.so"; exit 1; }
  n=$((n + 1))
done
[ "$n" -gt 0 ] || { echo "no binaries given"; exit 1; }
echo "$n binaries need glibc $max or older"
