# Source this: on macOS, sets SDKROOT so that programs for the build machine link with the Command Line Tools
# alone. The SDK is the one xcrun names; if a trivial program does not link with it, the newest versioned SDK
# beside it that does. An SDKROOT that is already set is kept: only xcrun's own answer is looked at again,
# since /usr/bin's python3 and git put it there. Does nothing elsewhere.
if [ "$(uname -s)" = Darwin ]; then
    hostsdk=$(xcrun --sdk macosx --show-sdk-path 2>/dev/null) || hostsdk=
    if [ -n "$hostsdk" ] && { [ -z "${SDKROOT:-}" ] || [ "${SDKROOT:-}" = "$hostsdk" ]; }; then
        hostsdk_links() { echo 'int main(void) { return 0; }' | SDKROOT="$1" cc -x c - -o /dev/null >/dev/null 2>&1; }
        if ! hostsdk_links "$hostsdk"; then
            # in version order: the last one that links is the newest
            while IFS= read -r hostsdk_try; do
                if hostsdk_links "$hostsdk_try"; then hostsdk=$hostsdk_try; fi
            done <<EOF
$(ls -d "${hostsdk%/*}"/MacOSX[0-9]*.sdk | sort -V)
EOF
        fi
        export SDKROOT="$hostsdk"
        unset -f hostsdk_links
    fi
    unset hostsdk hostsdk_try
fi
