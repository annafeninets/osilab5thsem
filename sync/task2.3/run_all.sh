#!/bin/bash
set -e

SIZES="100 1000 10000 100000"
SECS=30

for ver in mutex rwlock spinloc; do
    case $ver in
        mutex)    BIN=./mutex/app_mutex ;;
        rwlock)   BIN=./rwlock/app_rwlock ;;
        spinloc)  BIN=./spinloc/app_spinlock ;;
    esac

    for n in $SIZES; do
        echo "=== $ver n=$n ==="
        /usr/bin/time -v $BIN $n $SECS > results_${ver}_${n}.log 2>&1
        tail -5 results_${ver}_${n}.log
    done
done
