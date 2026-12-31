#!/bin/sh
# Host test of the rules of a service's log file (kernel/svc_logrule.h). Uses $HOSTCC, or cc.
cd "$(dirname "$0")/.." || exit 1
. tools/hostsdk.sh
OUT=${TMPDIR:-/tmp}/c3os-svclog-test.$$
${HOSTCC:-cc} -std=gnu11 -Wall -Wextra -g -Ikernel tests/host/test_svclog.c -o "$OUT" || exit 2
"$OUT"; r=$?
rm -rf "$OUT" "$OUT.dSYM"
exit $r
