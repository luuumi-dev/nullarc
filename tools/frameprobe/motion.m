#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <sys/sysctl.h>
static BOOL useLayer;
static uint64_t counter(const char *key) {
  uint64_t value = 0;
  size_t len = sizeof value;
  if (sysctlbyname(key, &value, &len, NULL, 0) || len != sizeof value) {
    perror(key);
    exit(1);
  }
  return value;
}
NSWindow *w;
double start, last;
int n;
@interface Probe : NSObject
@end
@implementation Probe
- (void)tick:(CADisplayLink *)link {
  double now = CACurrentMediaTime();
  if (!start)
    start = last = now;
  double t = now - start;
  uint64_t v = counter("debug.phxfb_vbl_n");
  uint64_t p = counter("debug.phxfb_published"),
           k = counter("debug.phxfb_latched");
  printf("%llu %llu ", p, k);
  printf("%.6f %.3f %llu %.6f\n", t, (now - last) * 1000, v,
         link.targetTimestamp - link.timestamp);
  last = now;
  if (n++ % 15 == 0)
    fprintf(stderr, "%.3f %s\n", t,
            [[NSString stringWithContentsOfFile:@"/tmp/nvmtl.cpdma"
                                       encoding:NSUTF8StringEncoding
                                          error:nil] UTF8String]);
  if (t >= 45) {
    fflush(stdout);
    [NSApp terminate:nil];
    return;
  }
  if (useLayer)
    return;
  NSRect r = NSScreen.mainScreen.visibleFrame;
  [w setFrameOrigin:NSMakePoint(r.origin.x + (r.size.width - 320) *
                                                 (.5 + .46 * sin(t * 2)),
                                r.origin.y + (r.size.height - 180) *
                                                 (.5 + .38 * sin(t * 3)))];
}
@end
int main(int argc, char **argv) {
  @autoreleasepool {
    useLayer = argc == 2 && !strcmp(argv[1], "layer");
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    w = [[NSWindow alloc] initWithContentRect:NSMakeRect(200, 200, 320, 180)
                                    styleMask:NSWindowStyleMaskBorderless
                                      backing:NSBackingStoreBuffered
                                        defer:NO];
    if (useLayer) {
      NSRect area = NSScreen.mainScreen.visibleFrame;
      [w setFrame:area display:NO];
      w.opaque = NO;
      w.backgroundColor = NSColor.clearColor;
      w.hasShadow = NO;
      w.level = NSFloatingWindowLevel;
      w.ignoresMouseEvents = YES;
      w.contentView.wantsLayer = YES;
      CALayer *tile = [CALayer layer];
      tile.bounds = CGRectMake(0, 0, 320, 180);
      tile.backgroundColor = NSColor.systemBlueColor.CGColor;
      tile.cornerRadius = 18;
      [w.contentView.layer addSublayer:tile];
      CATextLayer *label = [CATextLayer layer];
      label.string = @"780M    /    45 s";
      label.alignmentMode = kCAAlignmentCenter;
      label.frame = CGRectMake(0, 65, 320, 50);
      label.contentsScale = 2;
      label.fontSize = 28;
      [tile addSublayer:label];
      [w orderFrontRegardless];
      CAKeyframeAnimation *move =
          [CAKeyframeAnimation animationWithKeyPath:@"position"];
      NSMutableArray *points = [NSMutableArray array];
      for (int j = 0; j <= 754; j++) {
        double t = 2 * M_PI * j / 754;
        [points
            addObject:[NSValue
                          valueWithPoint:NSMakePoint(
                                             160 + (area.size.width - 320) *
                                                       (.5 + .46 * sin(t * 2)),
                                             90 +
                                                 (area.size.height - 180) *
                                                     (.5 + .38 * sin(t * 3)))]];
      }
      move.values = points;
      move.duration = 2 * M_PI;
      move.repeatCount = HUGE_VALF;
      [tile addAnimation:move forKey:@"motion"];
    } else {
      w.backgroundColor = NSColor.systemBlueColor;
      w.level = NSFloatingWindowLevel;
      w.ignoresMouseEvents = YES;
      NSTextField *l = [NSTextField labelWithString:@"780M    /    45 s"];
      l.textColor = NSColor.whiteColor;
      l.font = [NSFont boldSystemFontOfSize:28];
      [l sizeToFit];
      l.frameOrigin = NSMakePoint(65, 70);
      [w.contentView addSubview:l];
      [w orderFrontRegardless];
    }
    CADisplayLink *d = [w displayLinkWithTarget:[Probe new]
                                       selector:@selector(tick:)];
    [d addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    [NSApp run];
  }
}
