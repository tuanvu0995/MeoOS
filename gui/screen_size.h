/* The screen size to ask a display for where the driver sets the mode itself (include/display.h); other
 * displays have their own size. Set at build time with make GUI_W=... GUI_H=... (Makefile). */
#pragma once

#ifndef GUI_W
#define GUI_W 800
#endif
#ifndef GUI_H
#define GUI_H 600
#endif
enum { SCREEN_WANT_W = GUI_W, SCREEN_WANT_H = GUI_H };
