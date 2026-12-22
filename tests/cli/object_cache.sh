#!/usr/bin/env bash
# The compiled object cache and its invalidation.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

enter_project

# Repeated builds reuse objects, including the separate debug runtime object.
(
    export BAF_CACHE_DIR="$tmp_dir/build-cache"
    mkdir -p cache-app/lib
    cat > cache-app/main.baf <<'EOF'
import (
    "baf_e2e/cache-app/lib"
    "fmt"
)
fn main() void { fmt.printf("%d\n", lib.value()) }
EOF
    printf 'pub fn value() i64 { return 1 }\n' > cache-app/lib/value.baf
    for profile in debug optimized; do
        "$BAF_BIN" build cache-app/main.baf "--$profile" -o "cold-$profile"
        "$BAF_BIN" build cache-app/main.baf "--$profile" -o "warm-$profile"
        cmp "cold-$profile" "warm-$profile"
        [[ "$(./warm-"$profile")" == 1 ]]
    done
    [[ "$(find "$BAF_CACHE_DIR" -name program.o | wc -l)" == 2 ]]
    [[ "$(find "$BAF_CACHE_DIR" -name runtime.o | wc -l)" == 1 ]]

    # Preserve size and modification time to exercise content-based invalidation.
    cp -p cache-app/lib/value.baf old-source
    printf 'pub fn value() i64 { return 2 }\n' > cache-app/lib/value.baf
    touch -r old-source cache-app/lib/value.baf
    for profile in debug optimized; do
        [[ "$("$BAF_BIN" run cache-app/main.baf "--$profile")" == 2 ]]
    done
    [[ "$(find "$BAF_CACHE_DIR" -name program.o | wc -l)" == 4 ]]

    # A newly discovered file must invalidate a formerly valid package.
    printf 'pub fn value() i64 { return 3 }\n' > cache-app/lib/duplicate.baf
    if "$BAF_BIN" build cache-app/main.baf --debug -o invalid-cache-output >/dev/null 2>&1; then
        echo "FAIL cached build accepted a duplicate function"
        exit 1
    fi
    rm cache-app/lib/duplicate.baf
    [[ "$("$BAF_BIN" run cache-app/main.baf --debug)" == 2 ]]

    # A cached test executable must still report fresh results on every run.
    printf 'fn test_value() void {}\n' > cache-app/cache.test.baf
    for _ in 1 2; do
        test_result="$("$BAF_BIN" test cache-app)"
        [[ "$test_result" == '1 passed, 0 failed' ]]
    done

    # Failure to create the cache is harmless.
    touch unavailable-cache
    [[ "$(BAF_CACHE_DIR="$PWD/unavailable-cache" "$BAF_BIN" run cache-app/main.baf)" == 2 ]]

    # Changing --cpu creates a distinct cache entry and reuses it on repeat builds.
    "$BAF_BIN" build cache-app/main.baf --optimized --cpu generic -o cpu-generic
    "$BAF_BIN" build cache-app/main.baf --optimized --cpu native -o cpu-native-cold
    "$BAF_BIN" build cache-app/main.baf --optimized --cpu native -o cpu-native-warm
    cmp cpu-native-cold cpu-native-warm
    [[ "$(./cpu-generic)" == 2 && "$(./cpu-native-warm)" == 2 ]]
    [[ "$(find "$BAF_CACHE_DIR" -name program.o | wc -l)" == 6 ]]
)
echo "PASS compiled object cache and invalidation"
