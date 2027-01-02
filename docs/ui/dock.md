# The dock

Icons along one edge of the screen, with nothing behind them: the apps that are kept in the dock, the other open
apps and the Trash. The display server draws it (`gui/dockview.c`), places it (`gui/dock.c`, tested by `tools/test-input.sh`) and acts on
it (`gui/compositor.c`). Its sizes and colours are in [design-system.md, "Dock"](design-system.md#dock).

## What is in it

In this order: the kept apps, a gap, the other open apps in the order of their oldest window, a gap, the Trash.
When they do not all fit on the edge, the last app cell is "+N" and opens a list of the rest. The list is as tall as
the screen allows; a longer one scrolls with the wheel and the arrow keys, and rows above and below say how many are
out of sight. The number of open apps has no limit of the dock's own; `dock.apps` keeps at most 32 (and 255
characters).

A window made with `WIN_F_OVERLAY` (a system program only: a search box, for one) is never in the dock, and while it
has the keyboard the top bar keeps the menus of the window behind it.

An app is known by the id the loader gave its program, never by a title or a menu name. Its name and icon come
from the app folders, the system's own list or the installed package (`app_info` in `gui/compositor.c`); an app
with none of these shows its id, and a program started from a file is marked "app: `<file>`". The Info window
(`fileinfo`, a program of its own) counts as a window of Files: one entry in the dock, Files' name in the bar, and
Quit closes both. A kept app that is not
in this system is not shown.

Under an icon (on the side of the screen's edge) one line means one window, two mean several. The app of the
active window has the hover fill, and the pointer over a cell shows its name.

## The Trash icon

It grows with the number of items in the signed-in user's Trash: its usual size when empty, 2 px more for the
first item, then in proportion up to the size of its cell (40 px, small: 24) at 50 items. More items change
nothing. A folder is one item. Only the Trash of the home volume counts ([trash.md](../system/trash.md#layout-on-disk)). A
task of its own (`gui/trashcount.c`) looks every 2 s, so the display server never waits for a disk.

## An app that is starting

From the moment the display server starts a program until its window is there, the app's icon is pushed like a
button: down to 26 px, up to 38 and back to its size, every 0.4 s, always in whole pushes and for 8 s at most. A small icon (16 px) cannot be
drawn smaller, so it only rises (to 22 px). An app that is not kept gets its cell at once. Off with the setting `ui.animations`. A hidden dock shows nothing.

## What the pointer and keys do

| Action | Result |
|---|---|
| click a kept app without a window | starts it |
| click an app with one window | raises it, or minimises it if it is active |
| click an app with several | lists them; choosing one raises it |
| right click | New window (not for an app that runs once), its windows, Keep in dock or Remove from dock, Quit |
| drag a cell along the dock | moves it in the kept list; dropping a not kept app among the kept ones keeps it |
| click the Trash | opens the Trash in Files |
| Leader+1 to Leader+9 | the same as a click on that app |

## Hiding and the space it takes

System Settings, Appearance, Dock sets the edge (left, bottom, right), the icon size (32 or 16 px) and when the
dock hides: never, while a window is maximised (the default), or always. A hidden dock comes over the windows
while the pointer touches its edge. It is never shown over a permission or password question, the lock screen, or a
window without a title bar that covers the screen.

The display server keeps windows, new or dragged or resized, beside a dock that does not always hide, and toasts
off a dock on the right. A new resizable window that is larger than the free area is made smaller as it opens, down
to its minimum size at most; a window of fixed size keeps its size. A maximised window leaves room only for a dock that never hides. The desktop reads the
same settings and keeps its icons beside the dock.

## Settings

| Key | Values |
|---|---|
| `dock.edge` | 0 left, 1 bottom (default), 2 right |
| `dock.size` | 0 small, 1 normal (default) |
| `dock.hide` | 0 never, 1 while maximised (default), 2 always |
| `dock.apps` | the kept apps: ids separated by commas, default `explorer,terminal,prefs,taskmgr` |

## Not yet

- A badge on an icon: apps have no way to set one.
- Dropping a file on the dock (**Planned**).
- A full screen window hides the dock only; the top bar stays (**Planned** with the video player's full screen).
