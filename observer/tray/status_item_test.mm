#include "status_item.h"
#include <cassert>
#include <initializer_list>

static NSBitmapImageRep* render(NSImage* image, int scale) {
    const int edge = 20 * scale;
    NSBitmapImageRep* bitmap = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:nullptr
        pixelsWide:edge pixelsHigh:edge bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:0 bitsPerPixel:32];
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:bitmap];
    CGContextScaleCTM(NSGraphicsContext.currentContext.CGContext, scale, scale);
    [image drawInRect:NSMakeRect(0, 0, 20, 20)];
    [NSGraphicsContext restoreGraphicsState];
    return bitmap;
}

int main(int argc, const char* argv[]) {
    @autoreleasepool {
        assert(argc == 2);
        NSImage* logo = shin_tray_logo([NSURL fileURLWithPath:@(argv[1])]);
        assert(logo && logo.isTemplate && NSEqualSizes(logo.size, NSMakeSize(20, 20)));
        NSImage* update = shin_update_image(logo);
        assert(update.isTemplate && NSEqualSizes(update.size, logo.size));
        assert([update.accessibilityDescription isEqualToString:logo.accessibilityDescription]);
        for (int scale : {1, 2}) {
            auto bitmap = render(update, scale);
            // Sample the template alpha in points from the top left. A dot,
            // a downward arrow or a shaft merged with the ring must fail.
            auto alpha = [&](int x, int y) {
                int sum = 0;
                for (int row = y * scale; row < (y + 1) * scale; ++row)
                    for (int col = x * scale; col < (x + 1) * scale; ++col)
                        sum += bitmap.bitmapData[row * bitmap.bytesPerRow + 4 * col + 3];
                return sum / (scale * scale);
            };
            assert(alpha(14, 0) > 140 && alpha(11, 0) < 20 && alpha(18, 0) < 20);
            assert(alpha(11, 4) > 180 && alpha(18, 4) > 180);
            for (int y = 5; y < 10; ++y) {
                assert(alpha(14, y) > 180 && alpha(15, y) > 180);
                assert(alpha(13, y) < 30 && alpha(16, y) < 30);
            }
            int ink = 0;
            for (int y = 10; y < 20; ++y)
                for (int x = 0; x < 12; ++x) ink += alpha(x, y);
            assert(ink > 20 * 255); // The brand mark remains visible.
        }
    }
}
