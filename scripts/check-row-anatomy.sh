#!/bin/sh
# Runs the app's row anatomy lint (septena ADR 0068 §5) against face.cpp.
# Needs the app checkout at ../septena or $SEPTENA_APP_DIR.
set -eu
cd "$(dirname "$0")/.."
APP="${SEPTENA_APP_DIR:-../septena}"
exec node "$APP/scripts/lint-row-anatomy.mjs" --root . --config scripts/row-anatomy.json --registry "$APP/registry/surfaces.json"
