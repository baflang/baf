#!/usr/bin/env bash
# Unused local variable and constant warnings across CLI commands and overlays.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

warn_dir="$tmp_dir/warnings"
mkdir -p "$warn_dir"
cat > "$warn_dir/main.baf" <<'EOF'
type Item struct {
	x i64
}

fn (it Item) method(unused_param i64) void {
	_ = it
}

fn generic_fn<T>(v T) i64 {
	maybe_unused := 10
	comptime if is_string<T>() {
		return maybe_unused + len(v)
	}
	return 0
}

fn use_switch(v any) i64 {
	switch type x := v {
	case i64:
		return x
	case str:
		return 1
	default:
		return 0
	}
}

fn unused_switch(v any) i64 {
	switch type y := v {
	case i64:
		return 1
	default:
		return 0
	}
}

fn bad_error() error {
	return nil
}

fn main() void {
	var uvar i64
	short := 1
	const lconst = 2
	const used_const = 3
	var arr [used_const]i64
	_ = arr

	var write_only i64
	write_only = 5
	inc_only := 0
	inc_only++

	addr_used := 7
	p := &addr_used
	_ = *p

	cap_used := 9
	f := () => cap_used
	_ = f()

	for k, v := range []i64{1, 2} {
		_ = k
	}

	if err := bad_error(); err != nil {
	}

	bad_error() catch cerr {
	}

	var outer i64 = 1
	{
		outer := 2
		_ = outer
	}

	var it Item
	it.method(1)
	_ = generic_fn<i64>(1)
	_ = generic_fn<str>("hi")
	_ = use_switch(1)
	_ = unused_switch(1)
}
EOF

# baf check prints warnings to stderr and exits 0.
check_out="$("$BAF_BIN" check "$warn_dir/main.baf" 2>&1)"
for expected in \
	":30:2: warning: unused variable 'y'" \
	":42:2: warning: unused variable 'uvar'" \
	":43:2: warning: unused variable 'short'" \
	":44:2: warning: unused constant 'lconst'" \
	":49:2: warning: unused variable 'write_only'" \
	":51:2: warning: unused variable 'inc_only'" \
	":62:2: warning: unused variable 'v'" \
	":69:2: warning: unused variable 'cerr'" \
	":72:2: warning: unused variable 'outer'"
do
	if [[ "$check_out" != *"$expected"* ]]; then
		printf 'FAIL missing warning %q in:\n%s\n' "$expected" "$check_out"
		exit 1
	fi
done

for forbidden in \
	"unused variable 'unused_param'" \
	"unused variable 'it'" \
	"unused variable 'maybe_unused'" \
	"unused variable 'x'" \
	"unused constant 'used_const'" \
	"unused variable 'addr_used'" \
	"unused variable 'cap_used'" \
	"unused variable 'k'" \
	"unused variable 'err'" \
	":32:2: warning: unused variable 'y'"
do
	if [[ "$check_out" == *"$forbidden"* ]]; then
		printf 'FAIL unexpected warning %q in:\n%s\n' "$forbidden" "$check_out"
		exit 1
	fi
done

# Piped stderr must not contain ANSI escape sequences.
if [[ "$check_out" == *$'\033'* ]]; then
	printf 'FAIL unexpected ANSI escape in non-TTY output:\n%q\n' "$check_out"
	exit 1
fi

# baf check --overlay emits plain warning lines on stdout and exits 0.
overlay_json="$(python3 -c 'import json,sys; print(json.dumps({sys.argv[1]: open(sys.argv[1]).read()}))' "$warn_dir/main.baf")"
overlay_out="$(printf '%s' "$overlay_json" | "$BAF_BIN" check "$warn_dir/main.baf" --overlay)"
if [[ "$overlay_out" != *":42:2: warning: unused variable 'uvar'"* || "$overlay_out" == *$'\033'* ]]; then
	printf 'FAIL overlay warning output:\n%s\n' "$overlay_out"
	exit 1
fi

# baf build --emit-ir keeps IR on stdout and warnings on stderr.
"$BAF_BIN" build "$warn_dir/main.baf" --emit-ir >"$tmp_dir/out.ll" 2>"$tmp_dir/out.err"
if [[ ! -s "$tmp_dir/out.ll" || "$(< "$tmp_dir/out.err")" != *":42:2: warning: unused variable 'uvar'"* ]]; then
	printf 'FAIL emit-ir warnings\n'
	exit 1
fi

# baf run emits warnings to stderr and still exits 0.
"$BAF_BIN" run "$warn_dir/main.baf" >"$tmp_dir/run.out" 2>"$tmp_dir/run.err"
if [[ "$(< "$tmp_dir/run.err")" != *":42:2: warning: unused variable 'uvar'"* ]]; then
	printf 'FAIL run warnings\n'
	exit 1
fi

# TTY stderr gets bold yellow ANSI around 'warning', NO_COLOR disables it.
python3 - "$BAF_BIN" "$warn_dir/main.baf" <<'PY'
import os, pty, select, subprocess, sys

def run_pty(env):
    master, slave = pty.openpty()
    proc = subprocess.Popen([sys.argv[1], "check", sys.argv[2]], stdout=slave, stderr=slave, env=env)
    os.close(slave)
    chunks = []
    while True:
        r, _, _ = select.select([master], [], [], 10)
        if not r:
            break
        try:
            data = os.read(master, 4096)
        except OSError:
            break
        if not data:
            break
        chunks.append(data)
    os.close(master)
    rc = proc.wait()
    return rc, b"".join(chunks).decode("utf-8", "replace")

env = dict(os.environ)
env.pop("NO_COLOR", None)
env["TERM"] = "xterm-256color"
rc, out = run_pty(env)
if rc != 0 or "\x1b[1;33mwarning\x1b[0m:" not in out:
    sys.exit(f"FAIL tty color (rc={rc}): {out!r}")

env["NO_COLOR"] = "1"
rc, out = run_pty(env)
if rc != 0 or "\x1b[" in out or "warning: unused variable 'uvar'" not in out:
    sys.exit(f"FAIL NO_COLOR (rc={rc}): {out!r}")
PY

echo "PASS unused variable warnings"
