// SPDX-License-Identifier: GPL-3.0-or-later
// clang -O2 -framework Cocoa -framework QuartzCore s11-motion.m -o motion (arm64 macOS).
// Run in a logged-in macOS guest. No input events or changes to existing windows.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>

int main(void) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    NSRect screen = NSScreen.mainScreen.visibleFrame;
    if (NSIsEmptyRect(screen)) return 1;
    NSWindow *window = [[NSWindow alloc]
        initWithContentRect:NSMakeRect(0, 0, screen.size.width * .35, screen.size.height * .45)
                  styleMask:NSWindowStyleMaskBorderless
                    backing:NSBackingStoreBuffered
                      defer:NO];
    window.backgroundColor = NSColor.systemBlueColor;
    window.level = NSFloatingWindowLevel;
    [window orderFrontRegardless];
    double start = CACurrentMediaTime();
    int updates = 0;
    while (CACurrentMediaTime() - start < 8) {
      @autoreleasepool {
        double t = CACurrentMediaTime() - start;
        [window setFrameOrigin:NSMakePoint(
                                   NSMinX(screen) + screen.size.width * (.32 + .25 * sin(4 * t)),
                                   NSMinY(screen) + screen.size.height * .28)];
        ++updates;
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.006]];
      }
    }
    [window orderOut:nil];
    printf("%d submitted moves\n", updates);
  }
  return 0;
}
