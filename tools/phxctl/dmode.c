// List the modes CoreDisplay offers for the main display, with the IOFramebuffer flags.
#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>

int main(void)
{
    CGDirectDisplayID d = CGMainDisplayID();
    printf("display %u vendor %u model %u serial %u\n", (unsigned)d,
           (unsigned)CGDisplayVendorNumber(d), (unsigned)CGDisplayModelNumber(d), (unsigned)CGDisplaySerialNumber(d));
    const CGSize mm = CGDisplayScreenSize(d);
    printf("screen %.2f x %.2f mm, ppmm %.3f\n", mm.width, mm.height,
           mm.width > 0 ? CGDisplayPixelsWide(d) / mm.width : 0.0);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, NULL);
    if (!modes) { fprintf(stderr, "CGDisplayCopyAllDisplayModes returned NULL\n"); return 1; }
    const CFIndex n = CFArrayGetCount(modes);
    printf("modes %ld\n", (long)n);
    for (CFIndex i = 0; i < n; i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        const uint32_t flags = CGDisplayModeGetIOFlags(m);
        printf("  %ld logical %zux%zu pixel %zux%zu refresh %.2f flags 0x%08x hpd %d usable %d\n", (long)i,
               CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m),
               CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m),
               CGDisplayModeGetRefreshRate(m), flags,
               (flags & 0x00800000u) ? 1 : 0,
               CGDisplayModeIsUsableForDesktopGUI(m) ? 1 : 0);
    }
    CFRelease(modes);
    return 0;
}
