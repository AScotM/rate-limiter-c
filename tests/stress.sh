#!/bin/sh
set -eu
binary=$1
for mode in token leaky sliding; do
    result=$("$binary" --algorithm "$mode" --rate 0.00001 --capacity 100 \
        --weight 0.5 --clients 8 --workers 32 --requests 100000 --timeout 0 --format csv)
    echo "$result" | grep -q '^100000,1600,98400,0,0,0,'
    result=$("$binary" --algorithm "$mode" --rate 5000 --capacity 5 --clients 4 \
        --workers 16 --requests 2000 --timeout 5 --format csv)
    echo "$result" | grep -q '^2000,2000,0,0,0,0,'
    echo "PASS $mode: 100000 burst attempts and 2000 queued attempts"
done
