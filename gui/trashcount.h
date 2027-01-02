/* trashcount.h - how many items are in the signed-in user's Trash, for the size of its icon in the dock
 * (docs/ui/dock.md). A task of its own looks every two seconds, so that the display server never waits for a disk. */
#pragma once

void trash_count_start(void);
/* The items in <home>/.trash, counted up to TRASH_FULL; 0 with nobody signed in. Never blocks. */
int trash_count_items(void);
