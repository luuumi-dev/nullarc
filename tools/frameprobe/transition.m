#import <Cocoa/Cocoa.h>
int main(int argc, char **argv) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    BOOL full = argc > 1;
    NSWindow *w =
        [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 640, 420)
                                    styleMask:NSWindowStyleMaskTitled |
                                              NSWindowStyleMaskResizable |
                                              NSWindowStyleMaskClosable
                                      backing:NSBackingStoreBuffered
                                        defer:NO];
    [w center];
    w.title = @"780M • Spaces";
    w.backgroundColor =
        full ? NSColor.systemIndigoColor : NSColor.systemTealColor;
    w.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    NSTextField *label = [NSTextField labelWithString:@"780M  /  Spaces"];
    label.font = [NSFont boldSystemFontOfSize:32];
    label.textColor = NSColor.whiteColor;
    [label sizeToFit];
    label.frameOrigin = NSMakePoint(120, 180);
    [w.contentView addSubview:label];
    [w makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    __block int tick = 0;
    [NSTimer scheduledTimerWithTimeInterval:1
                                    repeats:YES
                                      block:^(NSTimer *timer) {
                                        ++tick;
                                        if (full && tick == 1)
                                          [w toggleFullScreen:nil];
                                        if (full && tick == 27 &&
                                            (w.styleMask &
                                             NSWindowStyleMaskFullScreen))
                                          [w toggleFullScreen:nil];
                                        if (tick > 4 && tick < 26 &&
                                            tick % 6 == (full ? 3 : 1)) {
                                          [NSApp activateIgnoringOtherApps:YES];
                                          [w makeKeyAndOrderFront:nil];
                                        }
                                        if (tick >= 31)
                                          [NSApp terminate:nil];
                                      }];
    [NSApp run];
  }
}
