#!/bin/bash
# darwin-gnssd.dex (Gnssd.java), which darwin-launcher runs with app_process: OUT=DIR gsi/daemons/gnssd/build.sh. The framework's hidden
# HIDL classes it uses (android.os.HwBinder, HwParcel, HwBlob) are declared by stubs/ for the compiler alone and are
# not in the dex: app_process has the framework's own.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../../sdk.sh
source "$HERE/../../sdk.sh"
gsi_sdk
gsi_dex "${OUT:?OUT: the directory to put it in}/darwin-gnssd.dex" "$HERE/Gnssd.java" "$HERE"/stubs/android/os/*.java
