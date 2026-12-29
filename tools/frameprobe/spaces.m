#import <Cocoa/Cocoa.h>
#import <sys/sysctl.h>
static uint64_t counter(const char *name) {
  uint64_t v = 0;
  size_t len = sizeof v;
  if (sysctlbyname(name, &v, &len, NULL, 0)) {
    perror(name);
    exit(1);
  }
  return v;
}
int main(int argc, char **argv) {
  @autoreleasepool {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
    if (argc < 2)
      return 0;
    double start = NSProcessInfo.processInfo.systemUptime;
    __block int spaces = 0;
    [NSWorkspace.sharedWorkspace.notificationCenter
        addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                    object:nil
                     queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                  fprintf(stderr, "space %.3f\n",
                          NSProcessInfo.processInfo.systemUptime - start);
                  spaces++;
                }];
    int seconds = atoi(argv[1]);
    [NSTimer
        scheduledTimerWithTimeInterval:0.005
                               repeats:YES
                                 block:^(NSTimer *timer) {
                                   double t =
                                       NSProcessInfo.processInfo.systemUptime -
                                       start;
                                   if (t > seconds) {
                                     fflush(stdout);
                                     [NSApp terminate:nil];
                                     return;
                                   }
                                   printf(
                                       "%.4f %llu %llu %llu %llu %llu %llu %d "
                                       "%llu\n",
                                       t, counter("debug.phxfb_vbl_n"),
                                       counter("debug.phxfb_published"),
                                       counter("debug.phxfb_latched"),
                                       counter("debug.phxfb_gpucopy"),
                                       counter(
                                           "debug.nvaccel_surface_gpu_waits"),
                                       counter("debug.nvaccel_iop_fail"),
                                       spaces, counter("debug.phxfb_deferred"));
                                 }];
    [NSApp run];
  }
}
