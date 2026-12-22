#!/usr/bin/env bash
# Manifests, directory packages, target-specific files, import resolution and Git dependencies.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

if manifest_diag="$(cd "$tmp_dir" && "$BAF_BIN" check "$E2E_DIR/fibonacci.baf" 2>&1)" ||
    [[ "$manifest_diag" != *"baf.toml not found"* ]]; then
    echo "FAIL manifest lookup should start from the working directory: $manifest_diag"
    exit 1
fi

enter_project

# Check directory builds and both default and explicit import aliases.
app_dir="$tmp_dir/folder-app"
mkdir -p "$app_dir/feature-kit" "$app_dir/package"
cat > "$app_dir/main.baf" <<'EOF'
import (
    tools "baf_e2e/folder-app/feature-kit"
    "baf_e2e/folder-app/package"
)
fn main() void {
    if tools.value() + package.value() != expected() {
        panic("wrong answer")
    }
}
EOF
cat > "$app_dir/helper.linux.baf" <<'EOF'
fn expected() i64 { return 42 }
EOF
cat > "$app_dir/helper.darwin.baf" <<'EOF'
import "missing-platform-dependency"
fn expected() i64 { return 0 }
EOF
cat > "$app_dir/feature-kit/value.baf" <<'EOF'
pub fn value() i64 { return 20 }
EOF
cat > "$app_dir/package/value.baf" <<'EOF'
pub fn value() i64 { return base() + 1 }
EOF
cat > "$app_dir/package/helper.baf" <<'EOF'
fn base() i64 { return 21 }
EOF
(cd "$app_dir" && "$BAF_BIN" run baf_e2e/folder-app)
printf '%s' '{"helper.windows.baf":"not valid Baf source"}' |
    (cd "$app_dir" && "$BAF_BIN" check main.baf --overlay)
if target_diag="$("$BAF_BIN" check "$app_dir/helper.darwin.baf" 2>&1)" ||
    [[ "$target_diag" != *"does not match target"* ]]; then
    echo "FAIL explicit file for a different target: $target_diag"
    exit 1
fi
cat > "$app_dir/helper.linux.test.baf" <<'EOF'
import "testing"
fn test_expected(t *testing.T) void {
    t.assert(expected() == 42, "wrong answer")
}
EOF
cat > "$app_dir/helper.darwin.test.baf" <<'EOF'
import "missing-platform-dependency"
EOF
for test_path in "$app_dir" "$app_dir/helper.linux.test.baf"; do
    test_out="$("$BAF_BIN" test "$test_path")"
    if [[ "$test_out" != $'1 passed, 0 failed' ]]; then
        echo "FAIL target-specific tests for $test_path: $test_out"
        exit 1
    fi
done
cat > "$tmp_dir/missing_alias.baf" <<'EOF'
import "baf_e2e/folder-app/feature-kit"
fn main() void {}
EOF
if alias_diag="$("$BAF_BIN" check "$tmp_dir/missing_alias.baf" 2>&1)" ||
    [[ "$alias_diag" != *"needs an explicit alias"* ]]; then
    echo "FAIL invalid default import alias: $alias_diag"
    exit 1
fi
echo "PASS directory packages, target-specific files, and import aliases"

# Verify module boundaries, qualified roots, and import path validation.
mkdir -p nested/config
cat > nested/baf.toml <<'EOF'
name = "example.com/nested"
EOF
cat > nested/main.baf <<'EOF'
import "example.com/nested/config"
import "fmt"

fn main() void {
    fmt.println(config.message())
}
EOF
printf 'pub fn message() str { return "nested" }\n' > nested/config/config.baf
if [[ "$(cd nested && "$BAF_BIN" run example.com/nested)" != nested ]]; then
    echo "FAIL nearest manifest or qualified module import"
    exit 1
fi
if module_diag="$("$BAF_BIN" resolve-import baf_e2e/nested/config 2>&1)" ||
    [[ "$module_diag" != *"in a nested project"* ]]; then
    echo "FAIL nested project boundary: $module_diag"
    exit 1
fi
if module_diag="$("$BAF_BIN" check ./nested/config 2>&1)" ||
    [[ "$module_diag" != *"in a nested project"* ]]; then
    echo "FAIL nested project boundary for a directory argument: $module_diag"
    exit 1
fi
for import_path in ./folder-app ../folder-app baf_e2e/folder-app/../priv std/fmt; do
    printf 'import "%s"\nfn main() void {}\n' "$import_path" > bad_import.baf
    if "$BAF_BIN" check bad_import.baf >/dev/null 2>&1; then
        echo "FAIL accepted invalid import $import_path"
        exit 1
    fi
done
mkdir -p collision/config collision/http
printf 'name = "net"\n' > collision/baf.toml
printf 'pub fn value() i64 { return 1 }\n' > collision/config/config.baf
cp collision/config/config.baf collision/http/http.baf
if [[ "$(cd collision && "$BAF_BIN" resolve-import net/config)" != "$tmp_dir/collision/config" ]]; then
    echo "FAIL project import with a standard library prefix"
    exit 1
fi
if collision_diag="$(cd collision && "$BAF_BIN" resolve-import net/http 2>&1)" ||
    [[ "$collision_diag" != *"ambiguous import 'net/http'"* ]]; then
    echo "FAIL ambiguous standard library import: $collision_diag"
    exit 1
fi
mkdir invalid-manifest
printf 'name = "./invalid"\n' > invalid-manifest/baf.toml
if manifest_diag="$(cd invalid-manifest && "$BAF_BIN" check "$E2E_DIR/fibonacci.baf" 2>&1)" ||
    [[ "$manifest_diag" != *"expected 'name' to be a valid package path"* ]]; then
    echo "FAIL invalid nearest manifest: $manifest_diag"
    exit 1
fi
mkdir version-manifest
printf 'name = "version_demo"\nbaf = "v0.2.5"\n' > version-manifest/baf.toml
if version_diag="$(cd version-manifest && "$BAF_BIN" check "$E2E_DIR/fibonacci.baf" 2>&1)" ||
    [[ "$version_diag" != *"baf.toml:2:1: 'baf' must be a version such as \"0.2.5\""* ]]; then
    echo "FAIL invalid baf version string: $version_diag"
    exit 1
fi
printf 'name = "version_demo"\nbaf = 2\n' > version-manifest/baf.toml
if version_diag="$(cd version-manifest && "$BAF_BIN" check "$E2E_DIR/fibonacci.baf" 2>&1)" ||
    [[ "$version_diag" != *"baf.toml:2:1: 'baf' must be a version such as \"0.2.5\""* ]]; then
    echo "FAIL non-string baf version: $version_diag"
    exit 1
fi
version_out="$("$BAF_BIN" version)"
if [[ "$version_out" =~ ^baf\ ([0-9]+)\.([0-9]+)\.([0-9]+) ]]; then
    cur_major="${BASH_REMATCH[1]}"
    cur_minor="${BASH_REMATCH[2]}"
    cur_patch="${BASH_REMATCH[3]}"
    cur_version="${cur_major}.${cur_minor}.${cur_patch}"
    next_version="${cur_major}.${cur_minor}.$((cur_patch + 1))"
    printf 'name = "version_demo"\nbaf = "%s"\n' "$cur_version" > version-manifest/baf.toml
    (cd version-manifest && "$BAF_BIN" check "$E2E_DIR/fibonacci.baf")
    if [[ "$cur_version" != "0.0.0" ]]; then
        printf 'name = "version_demo"\nbaf = "%s"\n' "$next_version" > version-manifest/baf.toml
        if version_diag="$(cd version-manifest && "$BAF_BIN" check "$E2E_DIR/fibonacci.baf" 2>&1)" ||
            [[ "$version_diag" != *"baf.toml:2:1: 'baf' requires baf ${next_version} or newer"* ]]; then
            echo "FAIL newer required baf version: $version_diag"
            exit 1
        fi
    fi
fi
echo "PASS project manifest and import resolution"

# Route inferred HTTPS URLs to local Git fixtures for dependency resolution.
helper_repo="$tmp_dir/text-helper"
tools_repo="$tmp_dir/text-tools"
dep_app="$tmp_dir/dep-app"
dep_gitconfig="$tmp_dir/dependency-gitconfig"
mkdir -p "$helper_repo" "$tools_repo/detail" "$dep_app"
git config --file "$dep_gitconfig" protocol.file.allow always
git config --file "$dep_gitconfig" --add "url.file://$helper_repo.insteadOf" https://example.test/text-helper
git config --file "$dep_gitconfig" --add "url.file://$tools_repo.insteadOf" https://example.test/text_tools
run_dep_baf() (
    cd "$dep_app"
    GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL="$dep_gitconfig" GIT_CONFIG_COUNT=0 "$BAF_BIN" "$@"
)
write_dependency() {
    cat > "$dep_app/baf.toml" <<EOF
name = "dep_app"
[dependencies]
"${2:-example.test/text_tools}" = "$1"
EOF
}
commit_fixture() {
    git -C "$1" add .
    git -C "$1" -c user.name=Baf -c user.email=baf@example.test -c commit.gpgsign=false commit -qm "$2"
}
git -C "$helper_repo" init -q --template=
printf 'name = "example.test/text-helper"\n' > "$helper_repo/baf.toml"
printf 'pub fn value() i64 { return 21 }\n' > "$helper_repo/helper.baf"
commit_fixture "$helper_repo" helper
git -C "$helper_repo" -c tag.gpgsign=false tag v1.0.0

git -C "$tools_repo" init -q --template=
cat > "$tools_repo/baf.toml" <<'EOF'
name = "example.test/text_tools"
[dependencies]
"example.test/text-helper" = "v1.0.0"
EOF
cat > "$tools_repo/tools.baf" <<'EOF'
import "example.test/text_tools/detail"
import helper "example.test/text-helper"
pub fn value() i64 { return detail.value() + helper.value() }
EOF
printf 'pub fn value() i64 { return 21 }\n' > "$tools_repo/detail/detail.baf"
commit_fixture "$tools_repo" first-release
git -C "$tools_repo" -c user.name=Baf -c user.email=baf@example.test -c tag.gpgsign=false tag -am 'first release' 1.0.0
printf 'pub fn value() i64 { return 30 }\n' > "$tools_repo/detail/detail.baf"
commit_fixture "$tools_repo" untagged
untagged_commit="$(git -C "$tools_repo" rev-parse HEAD)"
printf 'pub fn value() i64 { return 100 }\n' > "$tools_repo/detail/detail.baf"
commit_fixture "$tools_repo" second-release
git -C "$tools_repo" branch release/next
git -C "$tools_repo" branch 1.0.0

write_dependency 1.0.0
cat > "$dep_app/main.baf" <<'EOF'
import "fmt"
import "example.test/text_tools"
fn main() void { fmt.println(fmt.sprintf("%d", text_tools.value())) }
EOF
if [[ "$(run_dep_baf run dep_app)" != 42 ]]; then
    echo "FAIL Git dependency tag, subpackage, or transitive dependency"
    exit 1
fi
if [[ "$(run_dep_baf resolve-import example.test/text_tools/detail)" != \
      "$dep_app"/.baf/deps/*/text_tools/detail ]]; then
    echo "FAIL resolve-import for a dependency subpackage"
    exit 1
fi
for import_path in example.test/text-tools example.test/text-helper; do
    if run_dep_baf resolve-import "$import_path" >/dev/null 2>&1; then
        echo "FAIL resolved undeclared dependency $import_path"
        exit 1
    fi
done
for branch in release/next refs/heads/1.0.0; do
    write_dependency "$branch"
    if [[ "$(run_dep_baf run dep_app)" != 121 ]]; then
        echo "FAIL Git dependency branch $branch"
        exit 1
    fi
done
write_dependency "$untagged_commit"
if [[ "$(run_dep_baf run dep_app)" != 51 ]]; then
    echo "FAIL Git dependency commit hash"
    exit 1
fi
write_dependency missing
if dep_diag="$(run_dep_baf check dep_app 2>&1)" ||
    [[ "$dep_diag" != *"no Git tag or branch 'missing' found at https://example.test/text_tools"* ]]; then
    echo "FAIL missing Git revision diagnostic: $dep_diag"
    exit 1
fi
git config --file "$dep_gitconfig" --add "url.file://$tools_repo.insteadOf" https://example.test/text-tools
write_dependency 1.0.0 example.test/text-tools
if dep_diag="$(run_dep_baf resolve-import example.test/text-tools 2>&1)" ||
    [[ "$dep_diag" != *"dependency 'example.test/text-tools' has name 'example.test/text_tools'"* ]]; then
    echo "FAIL mismatched dependency name: $dep_diag"
    exit 1
fi
cat > "$dep_app/baf.toml" <<'EOF'
name = "dep_app"
[dependencies]
"example.test/text_tools" = { url = "https://example.test/text_tools", version = "1.0.0" }
EOF
if dep_diag="$(run_dep_baf check dep_app 2>&1)" ||
    [[ "$dep_diag" != *"must be a Git tag, branch, or full commit hash string"* ]]; then
    echo "FAIL accepted a dependency URL table: $dep_diag"
    exit 1
fi
if [[ -n "${next_version:-}" && "${cur_version:-}" != "0.0.0" ]]; then
    git -C "$tools_repo" checkout -q -b needs-newer
    cat > "$tools_repo/baf.toml" <<EOF
name = "example.test/text_tools"
baf = "$next_version"
[dependencies]
"example.test/text-helper" = "v1.0.0"
EOF
    commit_fixture "$tools_repo" needs-newer-baf
    write_dependency needs-newer
    if dep_diag="$(run_dep_baf check dep_app 2>&1)" ||
        [[ "$dep_diag" != *"dependency 'example.test/text_tools' at revision 'needs-newer':"* ]] ||
        [[ "$dep_diag" != *"requires baf ${next_version} or newer"* ]]; then
        echo "FAIL dependency minimum baf version check: $dep_diag"
        exit 1
    fi
fi
write_dependency release/next
mv "$tools_repo" "$tools_repo.offline"
mv "$helper_repo" "$helper_repo.offline"
if [[ "$(run_dep_baf run dep_app)" != 121 ]]; then
    echo "FAIL cached dependencies should work offline"
    exit 1
fi
echo "PASS Git dependency tags, branches, commit hashes, and exact import paths"

# Verify baf check succeeds on std packages
"$BAF_BIN" check "$STD_DIR/sys/sys.baf"
"$BAF_BIN" check "$STD_DIR/errors/errors.baf"
"$BAF_BIN" check "$STD_DIR/io/io.baf"
"$BAF_BIN" check "$STD_DIR/bytes/bytes.baf"
"$BAF_BIN" check "$STD_DIR/strings/strings.baf"
"$BAF_BIN" check "$STD_DIR/strconv/strconv.baf"
"$BAF_BIN" check "$STD_DIR/bufio/bufio.baf"
"$BAF_BIN" check "$STD_DIR/encoding/json/json.baf"
"$BAF_BIN" check "$STD_DIR/fmt/fmt.baf"
"$BAF_BIN" check "$STD_DIR/testing/testing.baf"
"$BAF_BIN" check "$STD_DIR/sync/sync.baf"
"$BAF_BIN" check "$STD_DIR/task/task.baf"
"$BAF_BIN" check "$STD_DIR/time/time.baf"
"$BAF_BIN" check "$STD_DIR/os"
"$BAF_BIN" check "$STD_DIR/net"
"$BAF_BIN" check "$STD_DIR/net/url"
"$BAF_BIN" check "$STD_DIR/net/http"
echo "PASS baf check std packages"
