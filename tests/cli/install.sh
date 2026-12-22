#!/usr/bin/env bash
# Installed layouts: the compiler finding its std without BAF_STD_DIR or PATH.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

install_dir="$tmp_dir/install"
install -Dm755 "$BAF_BIN" "$install_dir/bin/baf"
mkdir -p "$install_dir/share/baf"
cp -R "$STD_DIR" "$install_dir/share/baf/std"
# Run from the source checkout, an installed baf must import the checkout's std,
# the same files that std/... paths name, not its own copy. Only files under
# the std it resolved may declare intrinsics, so with two copies std/atomic
# fails to compile.
if ! test_out="$(env -u BAF_STD_DIR "$install_dir/bin/baf" test std/atomic 2>&1)" ||
    [[ ! "${test_out##*$'\n'}" =~ ^[1-9][0-9]*\ passed,\ 0\ failed$ ]]; then
    printf 'FAIL installed baf test std/atomic from its source checkout\n%s\n' "$test_out"
    exit 1
fi
echo "PASS installed baf test std/atomic from its source checkout"

enter_project

# Verify self-contained portable layout (bin/baf + share/baf/std/) with no env vars or PATH linker
mkdir -p "$tmp_dir/portable/bin" "$tmp_dir/portable/share/baf"
cp "$BAF_BIN" "$tmp_dir/portable/bin/baf"
chmod +x "$tmp_dir/portable/bin/baf"
cp -R "$STD_DIR" "$tmp_dir/portable/share/baf/std"

cat > "$tmp_dir/portable.baf" <<'EOF'
import "fmt"

type Item struct {
    name str
    val  i64
}

fn main() void {
    items := []Item{Item{name: "alpha", val: 10}, Item{name: "beta", val: 20}}
    m := make(map[str]i64)
    for _, it := range items {
        m[it.name] = it.val
    }
    v, ok := m["beta"]
    fmt.printf("portable=%s,%d,%t\n", items[0].name, v, ok)
}
EOF

for pmode in "debug" "optimized"; do
    pout_bin="$tmp_dir/portable_out_${pmode}"
    env -i PATH="" "$tmp_dir/portable/bin/baf" build "$tmp_dir/portable.baf" "--$pmode" -o "$pout_bin"
    pout_txt="$("$pout_bin")"
    if [[ "$pout_txt" != "portable=alpha,20,true" ]]; then
        echo "FAIL portable ($pmode): got '$pout_txt'"
        exit 1
    fi
    if ldd "$pout_bin" >/dev/null 2>&1; then
        echo "FAIL portable ($pmode): expected static zero-libc ELF"
        exit 1
    fi
done
echo "PASS portable zero-env empty-PATH build & run (debug + optimized)"
