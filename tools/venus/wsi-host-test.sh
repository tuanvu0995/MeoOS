#!/bin/sh
# Builds and runs wsi-host-test.c on a Linux host with a Vulkan driver (lavapipe will do): the images shared with the
# window, then copied. lavapipe shares memory as plain files where the host has no /dev/udmabuf.
# Usage: tools/venus/wsi-host-test.sh
set -eu
src=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d)
plain=
[ -e /dev/udmabuf ] || plain="-DDMA_BUF=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT -DHEADER=4096"
trap 'rm -rf "$work"' EXIT
${CC:-cc} -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-misleading-indentation -shared -fPIC \
    $plain \
    -iquote "$src" -iquote "$src/../../sdk/tools/venus" -iquote "$src/../../sdk/include" -iquote "$src/../../include" -o "$work/libwsi.so" "$src/wsi.c" -lpthread
${CC:-cc} -O1 -g -Wall -Wextra -Wno-missing-field-initializers -rdynamic $plain -iquote "$src" -iquote "$src/../../sdk/tools/venus" -iquote "$src/../../sdk/include" -iquote "$src/../../include" \
    -o "$work/test" "$src/wsi-host-test.c" -lvulkan
cat > "$work/layer.json" <<JSON
{ "file_format_version": "1.2.0", "layer": { "name": "VK_LAYER_MEOOS_wsi", "type": "GLOBAL",
  "library_path": "$work/libwsi.so", "api_version": "1.4.0", "implementation_version": "1", "description": "test" } }
JSON
export VK_ADD_LAYER_PATH="$work"
"$work/test" shared
MEOOS_WSI_COPY=1 "$work/test" copied
