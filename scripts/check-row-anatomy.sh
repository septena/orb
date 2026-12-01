#!/bin/sh
# Runs the app's row anatomy lint (septena ADR 0068 §5) against face.cpp.
# Reads the lint and the registry from the app's origin/main (or
# $SEPTENA_APP_REF) in ../septena or $SEPTENA_APP_DIR, so a checkout on
# another branch does not matter.
set -eu
cd "$(dirname "$0")/.."
APP="${SEPTENA_APP_DIR:-../septena}"
REF="${SEPTENA_APP_REF:-origin/main}"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
git -C "$APP" show "$REF:scripts/lint-row-anatomy.mjs" > "$TMP/lint-row-anatomy.mjs"
git -C "$APP" show "$REF:registry/surfaces.json" > "$TMP/surfaces.json"
node "$TMP/lint-row-anatomy.mjs" --root . --config scripts/row-anatomy.json --registry "$TMP/surfaces.json"
