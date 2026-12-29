// Select the HiDPI mode that makes the 2880x1800 panel look like 1440x900.
// Runs in the user's GUI session: CGDisplaySetDisplayMode needs no root.
#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>

int main(void)
{
    CGDirectDisplayID d = CGMainDisplayID();
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, NULL);
    if (!modes) { fprintf(stderr, "phxhidpi: CGDisplayCopyAllDisplayModes returned NULL\n"); return 2; }

    const size_t wantW = 1440, wantH = 900, wantPW = 2880, wantPH = 1800;
    CGDisplayModeRef pick = NULL;
    const CFIndex n = CFArrayGetCount(modes);
    for (CFIndex i = 0; i < n; i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        const size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        const size_t pw = CGDisplayModeGetPixelWidth(m), ph = CGDisplayModeGetPixelHeight(m);
        printf("phxhidpi: mode %ld %zux%zu pixel %zux%zu\n", (long)i, w, h, pw, ph);
        if (w == wantW && h == wantH && pw == wantPW && ph == wantPH) pick = m;
    }
    if (!pick) { fprintf(stderr, "phxhidpi: no 1440x900 HiDPI mode (pixel 2880x1800) in the list\n"); CFRelease(modes); return 3; }
    const CGError e = CGDisplaySetDisplayMode(d, pick, NULL);
    printf("phxhidpi: CGDisplaySetDisplayMode -> %d\n", (int)e);
    CFRelease(modes);
    return e == kCGErrorSuccess ? 0 : 4;
}
