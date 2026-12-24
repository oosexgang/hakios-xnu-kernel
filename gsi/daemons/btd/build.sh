#!/bin/bash
# darwin-btd.dex (Btd.java), which umk runs with app_process: OUT=DIR gsi/daemons/btd/build.sh. The framework's hidden
# HIDL classes it uses are declared by ../gnssd/stubs/ for the compiler alone, not in the dex.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../../sdk.sh
source "$HERE/../../sdk.sh"
um_sdk
um_dex "${OUT:?OUT: the directory to put it in}/darwin-btd.dex" "$HERE/Btd.java" "$HERE"/../gnssd/stubs/android/os/*.java
