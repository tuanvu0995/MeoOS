#!/bin/sh
# Run the automated MeoOS tests on QEMU. One command, exit status 0 only if everything passed.
#
#   tests/run.sh                 everything (clean-checkout build check, test image build, all tests)
#   tests/run.sh shell files     only tests whose name contains "shell" or "files" (and the tests before them in
#                                their file, which prepare their data)
#   tests/run.sh -l              list the tests
#
# Environment (all optional):
#   ARCH=arm64                   architecture: tests/arch/$ARCH.py holds the QEMU machine, build directory and image name
#   BUILD=build-test             build directory of the test image (a TEST=1 TESTS=1 build: never your normal build directory)
#   C3_SKIP_FRESH=1              skip the clean-checkout build check
#   C3_SKIP_BUILD=1              do not rebuild the test image
#   C3_OUT=dir                   where logs, disk images and screenshots go (default tests/out/<time>-<pid>)
#   C3_KEEP=1                    keep that directory even when everything passed
#   C3_DISK, C3_SOCKDIR, C3_QEMU, C3_MEM, C3_QEMU_EXTRA, C3_TIMEOUT_SCALE   see docs/development/testing.md
# Every run uses its own disk image and its own unix sockets, so runs in parallel do not disturb each other.
set -e
cd "$(dirname "$0")/.."
. tools/hostsdk.sh
ARCH=${ARCH:-arm64}
[ -f "tests/arch/$ARCH.py" ] || { echo "unknown ARCH=$ARCH (no tests/arch/$ARCH.py)"; exit 2; }
archvar() { python3 -c "import sys; sys.path.insert(0, 'tests'); from c3test.vm import load_arch; print(getattr(load_arch('$ARCH'), '$1'))"; }
SOC=${SOC:-$(archvar SOC)}
BUILD=${BUILD:-$(archvar BUILD)}
export ARCH BUILD
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}

case " $* " in *" -l "*) exec python3 tests/run.py "$@";; esac

if [ "${C3_SKIP_FRESH:-0}" != 1 ]; then
    # What is committed must build on its own: catches files that exist only in someone's working tree.
    FRESH=$(mktemp -d "${TMPDIR:-/tmp}/c3fresh.XXXXXX")
    echo "== clean-checkout build of HEAD ($(git rev-parse --short HEAD)) in $FRESH"
    git worktree add --detach -f "$FRESH/src" HEAD >/dev/null 2>&1
    # A new worktree has an empty senfs/ (a submodule). Fill it from the recorded commit, which the checkout
    # here holds: no network, and nothing written to the repository's configuration.
    if git ls-tree HEAD senfs | grep -q '^160000'; then
        git -C senfs archive "$(git rev-parse HEAD:senfs)" | tar -x -C "$FRESH/src/senfs"
    fi
    if make -C "$FRESH/src" SOC="$SOC" BUILD=build -j"$JOBS" >"$FRESH/build.log" 2>&1; then
        echo "ok    clean-checkout build"
        git worktree remove --force "$FRESH/src"; rm -rf "$FRESH"
    else
        echo "FAIL  clean-checkout build (a file is probably not committed); last lines of $FRESH/build.log:"
        grep -E "error|No such file|\*\*\*" "$FRESH/build.log" | tail -15
        git worktree remove --force "$FRESH/src"
        exit 1
    fi
    [ -z "$(git status --porcelain)" ] || echo "note  the working tree has uncommitted changes: the tests below run on them, the check above did not"
fi

if [ "${C3_SKIP_BUILD:-0}" != 1 ]; then
    echo "== building the test image in $BUILD (TEST=1 TESTS=1)"
    make SOC="$SOC" BUILD="$BUILD" TEST=1 TESTS=1 SANDBOX_DEMO=1 -j"$JOBS" >"$BUILD.log" 2>&1 || { echo "FAIL  test image build, see $BUILD.log"; tail -20 "$BUILD.log"; exit 1; }
fi

exec python3 tests/run.py "$@"
