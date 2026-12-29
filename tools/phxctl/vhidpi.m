// Create a virtual display with the MacBook-style HiDPI ladder for the
// 2880x1800 panel and mirror the physical panel onto it. CGVirtualDisplay is
// private but ships in CoreGraphics; classes/selectors are resolved at runtime.
#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <stdlib.h>
#import <string.h>
#import <unistd.h>

@interface CGVirtualDisplayMode : NSObject
- (instancetype)initWithWidth:(unsigned)w height:(unsigned)h refreshRate:(double)r;
@end

@interface CGVirtualDisplaySettings : NSObject
@end

@interface CGVirtualDisplay : NSObject
- (instancetype)initWithDescriptor:(id)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings *)settings;
@end

static id vd_mode(Class modeClass, unsigned w, unsigned h)
{
    return [[modeClass alloc] initWithWidth:w height:h refreshRate:120.0];
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        const CGDirectDisplayID physical = CGMainDisplayID();
        Class descClass = NSClassFromString(@"CGVirtualDisplayDescriptor");
        Class modeClass = NSClassFromString(@"CGVirtualDisplayMode");
        Class setClass = NSClassFromString(@"CGVirtualDisplaySettings");
        Class dispClass = NSClassFromString(@"CGVirtualDisplay");
        if (!descClass || !modeClass || !setClass || !dispClass) {
            fprintf(stderr, "vhidpi: CGVirtualDisplay classes are missing\n");
            return 2;
        }

        id desc = [[descClass alloc] init];
        [desc setValue:@"PhxHiDPI" forKey:@"name"];
        [desc setValue:@3840 forKey:@"maxPixelsWide"];
        [desc setValue:@2400 forKey:@"maxPixelsHigh"];
        [desc setValue:[NSValue valueWithSize:NSMakeSize(302, 189)] forKey:@"sizeInMillimeters"];
        [desc setValue:@1 forKey:@"serialNum"];
        [desc setValue:@0x1234 forKey:@"vendorID"];
        [desc setValue:@0x5678 forKey:@"productID"];
        [desc setValue:(id)dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0) forKey:@"queue"];
        [desc setValue:[NSValue valueWithPoint:NSMakePoint(0.3127, 0.3290)] forKey:@"whitePoint"];
        [desc setValue:[NSValue valueWithPoint:NSMakePoint(0.640, 0.330)] forKey:@"redPrimary"];
        [desc setValue:[NSValue valueWithPoint:NSMakePoint(0.300, 0.600)] forKey:@"greenPrimary"];
        [desc setValue:[NSValue valueWithPoint:NSMakePoint(0.150, 0.060)] forKey:@"bluePrimary"];

        // Logical -> 2x backing, as macOS does for "Looks like" on Retina Macs.
        const unsigned logical[][2] = {
            {1152, 720}, {1280, 800}, {1440, 900}, {1680, 1050}, {1920, 1200},
        };
        NSMutableArray *modes = [NSMutableArray array];
        for (unsigned i = 0; i < sizeof logical / sizeof logical[0]; i++) {
            [modes addObject:vd_mode(modeClass, logical[i][0], logical[i][1])];
            [modes addObject:vd_mode(modeClass, logical[i][0] * 2, logical[i][1] * 2)];
        }

        id vd = nil;
        for (int attempt = 0; attempt < 5 && !vd; attempt++) {
            [desc setValue:@(1 + attempt) forKey:@"serialNum"];
            vd = [[dispClass alloc] initWithDescriptor:desc];
            if (!vd) sleep(1);
        }
        if (!vd) { fprintf(stderr, "vhidpi: virtual display was not created\n"); return 3; }

        id settings = [[setClass alloc] init];
        [settings setValue:@1 forKey:@"hiDPI"];
        [settings setValue:modes forKey:@"modes"];
        if (![vd applySettings:settings]) {
            fprintf(stderr, "vhidpi: applySettings failed\n");
            return 4;
        }
        const CGDirectDisplayID virt = [[vd valueForKey:@"displayID"] unsignedIntValue];
        fprintf(stderr, "vhidpi: physical %u virtual %u\n", (unsigned)physical, (unsigned)virt);

        const int no_mirror = argc > 1 && strcmp(argv[1], "--no-mirror") == 0;
        if (no_mirror) {
            fprintf(stderr, "vhidpi: mirror skipped\n");
        } else {
            CGDisplayConfigRef cfg = NULL;
            if (CGBeginDisplayConfiguration(&cfg) != kCGErrorSuccess) {
                fprintf(stderr, "vhidpi: CGBeginDisplayConfiguration failed\n");
                return 5;
            }
            const CGError m = CGConfigureDisplayMirrorOfDisplay(cfg, physical, virt);
            const CGError c = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            fprintf(stderr, "vhidpi: mirror physical->virtual error %d, commit %d\n", (int)m, (int)c);
        }

        // Keep the process (and the virtual display) alive until killed.
        [[NSRunLoop currentRunLoop] run];
    }
    return 0;
}
