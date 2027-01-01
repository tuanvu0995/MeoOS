#!/bin/sh
# Host unit tests for the input path (keymap, system clipboard, clipboard history, event queues, global
# shortcuts, window switcher, mouse settings, text editing model), for the command lines apps start each other with, for the
# line endings of text files, for how sizes are written and for what the About page of System Settings says.
# Needs a host C compiler and rustc. Usage: tools/test-input.sh
set -e
cd "$(dirname "$0")/.."
. tools/hostsdk.sh
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
# macOS: the SDK the compiler picks by itself may not link ("library 'System' not found"); ask for the one of
# the macOS SDK that the selected developer tools provide.
CC=${CC:-cc}
RUSTC=${RUSTC:-$(command -v rustc || echo "$HOME/.cargo/bin/rustc")}
# One command per line: with "a && b" a failing compile would not stop the script (set -e ignores it).
$CC -Wall -Wextra -Isdk/include -Iinclude tools/test_keymap.c drivers/keymap.c -o "$out/keymap"
"$out/keymap"
$CC -Wall -Wextra -DCLIP_HOST_TEST -Isdk/include -Iinclude tools/test_clipboard.c kernel/clipboard.c -o "$out/clipboard"
$CC -Wall -Wextra -DCLIP_HOST_TEST -Isdk/include -Iinclude tools/test_cliphistory.c gui/cliphistory.c -o "$out/cliphistory"
"$out/cliphistory"
"$out/clipboard"
$CC -Wall -Wextra -Isdk/include -Iinclude tools/test_evqueue.c gui/evqueue.c -o "$out/evqueue"
"$out/evqueue"
$CC -Wall -Wextra -Isdk/include -Iinclude -Idrivers tools/test_inputring.c drivers/inputring.c -o "$out/inputring"
"$out/inputring"
$CC -Wall -Wextra tools/test_instances.c gui/instances.c -o "$out/instances"
$CC -Wall -Wextra tools/test_showfile.c gui/showfile.c -o "$out/showfile"
"$out/showfile"
"$out/instances"
$CC -Wall -Wextra tools/test_appmenu.c gui/appmenu.c -o "$out/appmenu"
"$out/appmenu"
$CC -Wall -Wextra -Igui tools/test_dock.c gui/dock.c -o "$out/dock"
"$out/dock"
python3 tools/genappicons.py --plain "$out/appicons_host.c"
$CC -Wall -Wextra -Itests/host/stub -Isdk/include -Iinclude -Igui tools/test_switcher.c gui/switcher.c sdk/gui/gfx.c sdk/gui/gfx_fontdata.c gui/atlas_data.c lib/lzunpack.c sdk/lib/appicon.c "$out/appicons_host.c" -o "$out/switcher"
"$out/switcher"
$CC -Wall -Wextra -Isdk/include -Iinclude tools/test_hotkeys.c gui/hotkeys.c drivers/keymap.c -o "$out/hotkeys"
"$out/hotkeys"
$CC -Wall -Wextra -Isdk/include -Iinclude tools/test_pointer.c gui/pointer.c -o "$out/pointer"
$CC -Wall -Wextra -Igui tools/test_cursor.c gui/cursor_anim.c -o "$out/cursor"
"$out/cursor"
"$out/pointer"
$CC -Wall -Wextra -Isdk/include -Iinclude tools/test_trackpad.c gui/trackpad.c -o "$out/trackpad"
"$out/trackpad"
"$RUSTC" --edition 2021 --test -A dead_code tools/test_textmodel.rs -o "$out/textmodel"
"$out/textmodel" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_cmdline.rs -o "$out/cmdline"
"$out/cmdline" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_eol.rs -o "$out/eol"
"$out/eol" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_taskmodel.rs -o "$out/taskmodel"
"$out/taskmodel" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_filekind.rs -o "$out/filekind"
"$out/filekind" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_size.rs -o "$out/size"
"$out/size" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_about.rs -o "$out/about"
"$out/about" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_files_rules.rs -o "$out/files_rules"
"$out/files_rules" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_tablist.rs -o "$out/tablist"
"$out/tablist" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_drives.rs -o "$out/drives"
"$out/drives" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_devtools.rs -o "$out/devtools"
"$out/devtools" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_grid_layout.rs -o "$out/grid"
"$out/grid" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_chooser.rs -o "$out/chooser"
"$out/chooser" -q
"$RUSTC" --edition 2021 --test -A dead_code tools/test_find.rs -o "$out/find"
"$out/find" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_highlight.rs -o "$out/highlight"
"$out/highlight" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_fileinfo.rs -o "$out/fileinfo"
"$out/fileinfo" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_dragmodel.rs -o "$out/dragmodel"
"$out/dragmodel" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_drag_rules.rs -o "$out/drag_rules"
"$out/drag_rules" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_copyjob.rs -o "$out/copyjob"
"$out/copyjob" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_entryname.rs -o "$out/entryname"
"$out/entryname" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_pathparts.rs -o "$out/pathparts"
"$out/pathparts" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_display_rules.rs -o "$out/display_rules"
"$out/display_rules" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_mouse_rules.rs -o "$out/mouse_rules"
"$out/mouse_rules" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_shortcut_rules.rs -o "$out/shortcut_rules"
"$out/shortcut_rules" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_meokit_fs.rs -o "$out/meokit_fs"
"$out/meokit_fs" --quiet --test-threads=1
"$RUSTC" --edition 2021 --test -A dead_code tools/test_layout.rs -o "$out/layout"
"$out/layout" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_owner.rs -o "$out/owner"
"$out/owner" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_partname.rs -o "$out/partname"
"$out/partname" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_assoc.rs -o "$out/assoc"
"$out/assoc" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_undo.rs -o "$out/undo"
"$out/undo" --quiet
"$RUSTC" --edition 2021 --test -A dead_code tools/test_pdflayout.rs -o "$out/pdflayout"
"$out/pdflayout" --quiet
