#!/usr/bin/env bash
# [gc] settings in baf.toml, their environment overrides, and the footprint report.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

# [gc] in baf.toml sets the collector's starting goal and memory limit, and
# BAF_GC_GOAL and BAF_MEMORY_LIMIT override them at run time.
gc_dir="$tmp_dir/gc_settings"
mkdir -p "$gc_dir"
cat > "$gc_dir/main.baf" <<'BAF'
import (
	"fmt"
	"gc"
)

fn main() void {
	fmt.printf("goal=%d limit=%d\n", gc.set_goal(100), gc.set_memory_limit(0))
}
BAF
gc_expect() {
    local label="$1" want="$2" got="$3"
    if [[ "$got" != "$want" ]]; then
        printf 'FAIL %s: want %q, got %q\n' "$label" "$want" "$got"
        exit 1
    fi
    echo "PASS $label"
}
printf 'name = "gc_demo"\n' > "$gc_dir/baf.toml"
(cd "$gc_dir" && "$BAF_BIN" build main.baf -o defaults)
gc_expect "[gc] defaults" "goal=100 limit=0" "$("$gc_dir/defaults")"
printf 'name = "gc_demo"\n\n[gc]\ngoal = 50\nmemory_limit = "64MiB"\n' > "$gc_dir/baf.toml"
(cd "$gc_dir" && "$BAF_BIN" build main.baf -o tuned)
gc_expect "[gc] goal and memory_limit" "goal=50 limit=67108864" "$("$gc_dir/tuned")"
gc_expect "BAF_GC_GOAL and BAF_MEMORY_LIMIT override [gc]" "goal=-1 limit=2000000000" \
    "$(BAF_GC_GOAL=off BAF_MEMORY_LIMIT=2GB "$gc_dir/tuned")"
gc_expect "an invalid BAF_GC_GOAL is ignored with a warning" \
    $'baf: ignoring BAF_GC_GOAL=lots: expected a percentage or \'off\'\ngoal=50 limit=67108864' \
    "$(BAF_GC_GOAL=lots "$gc_dir/tuned" 2>&1)"
printf 'name = "gc_demo"\n\n[gc]\nmemory_limit = "64 megs"\n' > "$gc_dir/baf.toml"
if gc_err="$(cd "$gc_dir" && "$BAF_BIN" build main.baf -o bad 2>&1)" ||
    [[ "$gc_err" != *"[gc] 'memory_limit' must be a byte count"* ]]; then
    printf 'FAIL [gc] memory_limit must be a size:\n%s\n' "$gc_err"
    exit 1
fi
echo "PASS [gc] memory_limit must be a size"

# The heap peaks at exit here. The exit collection, which runs after main returns,
# must not be reported as the peak cycle, or all of it would show as garbage.
cat > "$gc_dir/main.baf" <<'BAF'
import "fmt"

fn main() void {
	keep := make([][]u8, 0)
	for i := 0; i < 2000; i++ {
		keep = append(keep, make([]u8, 16384))
	}
	fmt.printf("%d\n", len(keep))
}
BAF
printf 'name = "gc_demo"\n' > "$gc_dir/baf.toml"
(cd "$gc_dir" && "$BAF_BIN" build main.baf -o growing)
footprint_report="$(BAF_GC_FOOTPRINT=1 "$gc_dir/growing" 2>&1 >/dev/null)"
peak_live="$(awk '$1 == "live" && $2 == "payload" { print $3 }' <<< "$footprint_report")"
if ! awk -v v="$peak_live" 'BEGIN { exit !(v + 0 >= 8) }'; then
    printf 'FAIL BAF_GC_FOOTPRINT peak live payload: want >= 8 MiB, got %q\n%s\n' "$peak_live" "$footprint_report"
    exit 1
fi
echo "PASS BAF_GC_FOOTPRINT peak excludes the exit collection"

# Moves the only references to objects between others while the collector marks.
cat > "$gc_dir/main.baf" <<'BAF'
import "fmt"

type Node struct {
	v i64
}

type Holder struct {
	a *Node
	b *Node
}

fn main() void {
	holders := []*Holder{}
	for i := 0; i < 20000; i++ {
		holders = append(holders, &Holder{a: &Node{v: i}})
	}
	sum := 0
	last := &Node{}
	for round := 0; round < 100; round++ {
		for i := 0; i < len(holders); i++ {
			j := (i * 7 + round) % len(holders)
			moved := holders[i].a
			holders[i].a = holders[j].b
			holders[j].b = moved
			if holders[i].a == nil {
				holders[i].a = &Node{v: round}
			}
			sum += holders[i].a.v
			if i % 8 == 0 {
				last = &Node{v: i}
			}
		}
	}
	fmt.printf("%d %d\n", sum, last.v)
}
BAF
(cd "$gc_dir" && "$BAF_BIN" build main.baf -o moving)
want="$("$gc_dir/moving")"
got="$(BAF_GC_VERIFY=1 BAF_GC_TRACE=1 "$gc_dir/moving" 2> "$gc_dir/trace")" || {
    printf 'FAIL BAF_GC_VERIFY:\n%s\n' "$(tail -5 "$gc_dir/trace")"
    exit 1
}
if [[ "$got" != "$want" || "$(grep -c '^gc ' "$gc_dir/trace")" -lt 5 ]]; then
    printf 'FAIL BAF_GC_VERIFY: want %q and at least 5 cycles, got %q\n%s\n' "$want" "$got" "$(tail -5 "$gc_dir/trace")"
    exit 1
fi
echo "PASS BAF_GC_VERIFY with moving references"
