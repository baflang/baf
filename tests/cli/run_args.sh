#!/usr/bin/env bash
# Command-line arguments and environment of built programs and baf run.
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

enter_project

# Verify standalone binary CLI args and environment capture via _start
"$BAF_BIN" build "$E2E_DIR/os_cli.baf" -o "$tmp_dir/os_cli_bin"
cli_out="$(BAF_CLI_ENV=ok "$tmp_dir/os_cli_bin" alpha beta)"
if [[ "$cli_out" != "args=3,alpha,beta,env=true,ok" ]]; then
    echo "FAIL os_cli_bin: expected 'args=3,alpha,beta,env=true,ok', got '$cli_out'"
    exit 1
fi
echo "PASS standalone os_cli args/env capture"

# Verify argument forwarding and configuration precedence with imported flag and env packages.
for profile in --debug --optimized; do
    cli_out="$(BAF_TEST_FLAG_PORT=7070 "$BAF_BIN" run "$E2E_DIR/flag_cli.baf" "$profile" -- -vp9000 dir -- --debug "")"
    if [[ "$cli_out" != "port=9000,verbose=true,args=3,dir|--debug|" ]]; then
        echo "FAIL ($profile) baf run argument forwarding: $cli_out"
        exit 1
    fi
    help_out="$(env -u BAF_TEST_FLAG_PORT "$BAF_BIN" run "$E2E_DIR/flag_cli.baf" "$profile" -- --help)"
    if [[ "$help_out" != *"Usage: serve [options] [directory]"* || "$help_out" != *"(default: 8080)"* ]]; then
        echo "FAIL ($profile) imported flag help: $help_out"
        exit 1
    fi
    env_out="$(BAF_TEST_FLAG_PORT=7070 "$BAF_BIN" run "$E2E_DIR/flag_cli.baf" "$profile" --)"
    if [[ "$env_out" != "port=7070,verbose=false,args=0," ]]; then
        echo "FAIL ($profile) imported env binding: $env_out"
        exit 1
    fi
    echo "PASS ($profile) baf run argument forwarding, flag help, and environment binding"
done
