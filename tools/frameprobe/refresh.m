#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

// Nonactivating probe for Control Center. Alternate a blue tile with a
// neutral stationary background. Never make a window key or send input.
int main(void) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    NSRect screen = NSScreen.mainScreen.visibleFrame;
    NSRect rect =
        NSMakeRect(NSMaxX(screen) - 680, NSMaxY(screen) - 540, 680, 540);
    NSPanel *panel =
        [[NSPanel alloc] initWithContentRect:rect
                                   styleMask:NSWindowStyleMaskBorderless |
                                             NSWindowStyleMaskNonactivatingPanel
                                     backing:NSBackingStoreBuffered
                                       defer:NO];
    panel.hidesOnDeactivate = NO;
    panel.ignoresMouseEvents = YES;
    panel.level = NSFloatingWindowLevel;
    panel.backgroundColor = [NSColor colorWithWhite:.21 alpha:1];
    panel.colorSpace = NSColorSpace.sRGBColorSpace;
    NSPanel *tile =
        [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 320, 180)
                                   styleMask:NSWindowStyleMaskBorderless |
                                             NSWindowStyleMaskNonactivatingPanel
                                     backing:NSBackingStoreBuffered
                                       defer:NO];
    tile.colorSpace = NSColorSpace.sRGBColorSpace;
    tile.backgroundColor = [NSColor colorWithSRGBRed:0
                                               green:.48
                                                blue:1
                                               alpha:1];
    tile.ignoresMouseEvents = YES;
    tile.hidesOnDeactivate = NO;
    tile.level = NSFloatingWindowLevel;
    tile.hasShadow = NO;
    [panel orderFrontRegardless];
    double start = CACurrentMediaTime();
    [NSTimer
        scheduledTimerWithTimeInterval:1. / 120
                               repeats:YES
                                 block:^(NSTimer *timer) {
                                   double t = CACurrentMediaTime() - start;
                                   if (t >= 45) {
                                     [panel orderOut:nil];
                                     [NSApp terminate:nil];
                                     return;
                                   }
                                   double phase = fmod(t, 10.);
                                   static int stage = -1;
                                   int current = phase < 6   ? 0
                                                 : phase < 8 ? 1
                                                             : 2;
                                   if (stage != current) {
                                     stage = current;
                                     panel.backgroundColor = [NSColor
                                         colorWithWhite:stage == 2 ? .47 : .21
                                                  alpha:1];
                                     [panel.contentView setNeedsDisplay:YES];
                                     [panel displayIfNeeded];
                                     fprintf(stderr, "%.3f stage %d\n", t,
                                             stage);
                                   }

                                   if (phase >= 6) {
                                     if (tile.visible)
                                       [tile orderOut:nil];
                                   } else {
                                     [tile
                                         setFrameOrigin:NSMakePoint(
                                                            rect.origin.x +
                                                                360 * phase /
                                                                    6.,
                                                            rect.origin.y +
                                                                250 +
                                                                110 *
                                                                    sin(phase *
                                                                        2))];
                                     if (!tile.visible)
                                       [tile orderFrontRegardless];
                                   }
                                 }];
    [NSApp run];
  }
}
