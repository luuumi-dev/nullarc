#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

// Nonactivating probe for Control Center. Alternate colored tiles with a
// neutral stationary background. Never make a window key or send input.
int main(int argc, const char *argv[]) {
  // Hold the neutral panel for 15 s after removing the tile.
  BOOL opaquePad = argc == 2 && !strcmp(argv[1], "--opaque-pad");
  BOOL padded = opaquePad || (argc == 2 && !strcmp(argv[1], "--padded"));
  BOOL stripe = argc == 2 && !strcmp(argv[1], "--stripe");
  BOOL stationary = argc == 2 && !strcmp(argv[1], "--stationary");
  BOOL red = padded || stripe || stationary || (argc == 2 && !strcmp(argv[1], "--red-hold"));
  BOOL hold = red || (argc == 2 && !strcmp(argv[1], "--hold"));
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
    tile.backgroundColor = [NSColor colorWithSRGBRed:(red ? 1 : 0)
                                               green:(red ? .1 : .48)
                                                blue:(red ? 0 : 1)
                                               alpha:1];
    tile.ignoresMouseEvents = YES;
    tile.hidesOnDeactivate = NO;
    tile.level = NSFloatingWindowLevel;
    tile.hasShadow = NO;
    // Enlarge the window damage footprint without changing the visible tile.
    CGFloat pad = padded ? 80 : 0;
    if (padded) {
      NSColor *color = tile.backgroundColor;
      [tile setContentSize:NSMakeSize(320 + 2 * pad, 180 + 2 * pad)];
      tile.opaque = opaquePad;
      tile.backgroundColor = opaquePad ? panel.backgroundColor : NSColor.clearColor;
      NSView *fill = [[NSView alloc] initWithFrame:NSMakeRect(pad, pad, 320, 180)];
      fill.wantsLayer = YES;
      fill.layer.backgroundColor = color.CGColor;
      [tile.contentView addSubview:fill];
    }
    [panel orderFrontRegardless];
    double start = CACurrentMediaTime();
    [NSTimer
        scheduledTimerWithTimeInterval:(stationary ? .1 : 1. / 120)
                               repeats:YES
                                 block:^(NSTimer *timer) {
                                   double t = CACurrentMediaTime() - start;
                                   if (t >= 45) {
                                     [panel orderOut:nil];
                                     [NSApp terminate:nil];
                                     return;
                                   }
                                   if (stripe) {
                                     // Follow the original path, holding twice.
                                     // The narrow probe is a separate exposure
                                     // of the same panel, resized while hidden.
                                     if (t >= 5 && t < 21) {
                                       double u = t - 5;
                                       double p = u < 4 ? u : u < 9 ? 4 :
                                                  u < 11 ? u - 5 : 6;
                                       NSPoint pos = NSMakePoint(
                                           rect.origin.x + 60 * p,
                                           rect.origin.y + 250 + 110 * sin(2 * p));
                                       if (!NSEqualPoints(tile.frame.origin, pos))
                                         [tile setFrameOrigin:pos];
                                       if (!tile.visible) [tile orderFrontRegardless];
                                     } else if (t >= 29 && t < 34) {
                                       if (!tile.visible) {
                                         tile.backgroundColor = NSColor.whiteColor;
                                         [tile setFrame:NSMakeRect(NSMaxX(rect) - 174,
                                               NSMinY(screen), 32, NSHeight(screen)) display:YES];
                                         [tile orderFrontRegardless];
                                       }
                                     } else if (tile.visible) {
                                       [tile orderOut:nil];
                                     }
                                     return;
                                   }
                                   // No motion or repeated window updates. The two
                                   // exposures occupy disjoint vertical bands.
                                   if (stationary) {
                                     BOOL upper = t >= 6 && t < 12;
                                     BOOL lower = t >= 24 && t < 30;
                                     if ((upper || lower) && !tile.visible) {
                                       tile.backgroundColor = upper
                                           ? [NSColor redColor] : [NSColor greenColor];
                                       [tile setFrameOrigin:NSMakePoint(
                                           NSMaxX(rect) - 320,
                                           NSMaxY(rect) - (upper ? 180 : 420))];
                                       [tile orderFrontRegardless];
                                     } else if (!upper && !lower && tile.visible) {
                                       [tile orderOut:nil];
                                     }
                                     return;
                                   }
                                   double phase = hold ? fmod(t, 22.5) : fmod(t, 10.);
                                   if (phase >= (hold ? 7.5 : 6.)) {
                                     if (tile.visible)
                                       [tile orderOut:nil];
                                   } else {
                                     phase = fmin(phase, 6.);
                                     [tile
                                         setFrameOrigin:NSMakePoint(
                                                            rect.origin.x - pad +
                                                                360 * phase /
                                                                    6.,
                                                            rect.origin.y - pad +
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
