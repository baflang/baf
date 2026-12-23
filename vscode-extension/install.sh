#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

CODE_BIN="${CODE_BIN:-code}"

if ! command -v node >/dev/null 2>&1; then
    echo "Error: 'node' is required but was not found in PATH." >&2
    exit 1
fi

if command -v vsce >/dev/null 2>&1; then
    VSCE_CMD=(vsce)
elif command -v npx >/dev/null 2>&1; then
    VSCE_CMD=(npx --yes @vscode/vsce)
else
    echo "Error: neither 'vsce' nor 'npx' was found in PATH." >&2
    exit 1
fi

if ! command -v "$CODE_BIN" >/dev/null 2>&1; then
    echo "Error: editor CLI '$CODE_BIN' was not found in PATH (set CODE_BIN to override)." >&2
    exit 1
fi

NAME="$(node -p "require('./package.json').name")"
VERSION="$(node -p "require('./package.json').version")"
VSIX_FILE="${SCRIPT_DIR}/${NAME}-${VERSION}.vsix"

npm ci --omit=dev --no-audit --no-fund

echo "Packaging ${NAME} v${VERSION}..."
"${VSCE_CMD[@]}" package \
    --allow-missing-repository \
    --skip-license \
    -o "$VSIX_FILE"

echo "Installing ${VSIX_FILE} using ${CODE_BIN}..."
"$CODE_BIN" --install-extension "$VSIX_FILE" --force

echo "Installed ${NAME} v${VERSION} from ${VSIX_FILE}."
echo "If VS Code is already open, reload the window to pick up any changes."
