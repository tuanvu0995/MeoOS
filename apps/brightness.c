/* brightness: show or set the screen's brightness, where the display driver controls the backlight
 * (include/display.h). The level is not kept: after a restart the firmware sets its own. */
#include "c3os.h"
#include "display.h"

APP(brightness, "[0-100]", "show or set the screen brightness")
{
    if (argc > 2 || (argc == 2 && (argv[1][0] < '0' || argv[1][0] > '9'))) return USAGE;
    int now = display_brightness(argc == 2 ? atoi(argv[1]) : -1);
    if (now < 0) { printf("brightness: no display driver controls the backlight\n"); return 1; }
    printf("brightness %d\n", now);
    return 0;
}
