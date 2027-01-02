// Keeps macOS from napping the process this is loaded into, for measurements with QEMU
// (docs/graphics/vulkan-package.md, "Frames a second"). Without it a QEMU window that is behind others or hidden gets its
// timers coalesced after about a minute, and a guest's 8 ms sleep takes 25 ms or more. Nothing is written to the
// Mac's settings: the activity ends with the process.
//
//   xcrun clang -dynamiclib -fobjc-arc -framework Foundation tools/venus/noappnap.m -o noappnap.dylib
//   DYLD_INSERT_LIBRARIES=$PWD/noappnap.dylib <qemu-system-aarch64> ...
//
// The variable has to reach QEMU itself: macOS removes DYLD_* on the way through /bin/sh or /usr/bin/env.
#import <Foundation/Foundation.h>

static id<NSObject> activity;

__attribute__((constructor)) static void hold_off_app_nap(void)
{
    activity = [[NSProcessInfo processInfo]
        beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical
                          reason:@"measuring in a virtual machine"];
}
