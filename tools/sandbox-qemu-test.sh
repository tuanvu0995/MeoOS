#!/bin/sh
# QEMU test of the permission sandbox (docs/security/sandbox-design.md): see tools/sandbox-qemu-test.py.
# Usage: tools/sandbox-qemu-test.sh [build dir]     (builds its own test image in <build dir>-sandbox-test)
exec "${PYTHON:-python3}" "$(dirname "$0")/sandbox-qemu-test.py" "$@"
