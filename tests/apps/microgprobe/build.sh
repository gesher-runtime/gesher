#!/usr/bin/env bash
# Build a real installed app for microG cross-UID API isolation and runtime-permission tests.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# Native-enrollment security probes require a real verified signing identity.
# Use the shared builder's disposable key and require its apksigner verification.
SIGN_TEST_APK=1 APP_DIR=$here exec bash "$here/../lifecycle/build.sh" "$@"
