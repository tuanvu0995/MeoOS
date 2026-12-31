/* A kitchen timer: asks for the time, then moves itself to the background. Try: timer   or: timer 10
 * Shows: reading a line, and an app that gives the terminal back and keeps running. */
#include "c3os.h"

APP(timer, "[seconds]", "example: wait in the background, then ring")
{
    char line[16];
    uint32_t seconds;
    const char *text = argc > 1 ? argv[1] : line;
    if (argc < 2 && readline("Ring after how many seconds? ", line, sizeof(line)) < 0) return 1;
    if (!parse_u32(text, &seconds) || seconds > 86400) { puts("timer: give a number of seconds up to 86400"); return 1; }
    printf("timer: ringing in %u s\n", (unsigned)seconds);
    app_background();                   /* the shell prompt returns here; we keep running */
    sleep_ms(seconds * 1000);
    printf("\a*** timer: %u seconds are over ***\n", (unsigned)seconds);
    return 0;
}
