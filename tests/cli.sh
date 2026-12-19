#!/bin/sh
set -eu
binary=$1
for mode in token leaky sliding; do
    result=$("$binary" --algorithm "$mode" --workers 12 --requests 100 \
        --timeout 0 --rate 0.00001 --capacity 3 --format json)
    echo "$result" | grep -q '"completed":100,"granted":3,"denied":97,'
    result=$("$binary" --algorithm "$mode" --clients 4 --workers 8 --requests 100 \
        --timeout 0 --rate 0.00001 --capacity 3 --format csv)
    echo "$result" | grep -q '^100,12,88,'
done
"$binary" --requests 0 --format prometheus | grep -q 'result="granted"} 0'
if "$binary" --workers 0 2>/dev/null; then exit 1; fi
if "$binary" --requests 0 >/dev/full 2>/dev/null; then exit 1; fi
echo 'PASS CLI reports, independent clients, invalid input and write errors'
