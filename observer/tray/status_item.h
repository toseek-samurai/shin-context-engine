// Public AppKit presentation; status-window occlusion is not popup readiness.
#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>

inline NSImage* shin_tray_logo(NSURL* url) {
    CGImageSourceRef source = url ? CGImageSourceCreateWithURL((__bridge CFURLRef)url, nullptr) : nullptr;
    if (!source) return nil;
    // Decode only a tiny thumbnail, never the full brand artwork into tray RAM.
    NSDictionary* options = @{(__bridge NSString*)kCGImageSourceCreateThumbnailFromImageAlways:@YES,
        (__bridge NSString*)kCGImageSourceThumbnailMaxPixelSize:@64,
        (__bridge NSString*)kCGImageSourceShouldCacheImmediately:@YES};
    CGImageRef thumbnail = CGImageSourceCreateThumbnailAtIndex(source, 0, (__bridge CFDictionaryRef)options);
    CFRelease(source);
    if (!thumbnail) return nil;
    NSImage* image = [[NSImage alloc] initWithCGImage:thumbnail size:NSMakeSize(20, 20)];
    CGImageRelease(thumbnail);
    [image setTemplate:YES];
    image.accessibilityDescription = NSLocalizedString(@"Shin Monitor", nil);
    return image;
}

inline NSImage* shin_update_image(NSImage* base) {
    NSImage* image = [NSImage imageWithSize:base.size flipped:NO drawingHandler:^BOOL(NSRect rect) {
        // Cut a transparent gutter around the arrow inside our own layer.
        // AppKit tints the single template for both menu bar appearances.
        CGContextRef context = NSGraphicsContext.currentContext.CGContext;
        CGContextBeginTransparencyLayer(context, nullptr);
        [base drawInRect:NSMakeRect(0, 0, rect.size.width - 3, rect.size.height - 3)];
        NSBezierPath* arrow = [NSBezierPath bezierPath];
        [arrow moveToPoint:NSMakePoint(11, 15)];
        [arrow lineToPoint:NSMakePoint(15, 19)];
        [arrow lineToPoint:NSMakePoint(19, 15)];
        [arrow moveToPoint:NSMakePoint(15, 19)];
        [arrow lineToPoint:NSMakePoint(15, 10)];
        arrow.lineJoinStyle = NSLineJoinStyleRound;
        arrow.lineCapStyle = NSLineCapStyleRound;
        CGContextSaveGState(context);
        CGContextSetBlendMode(context, kCGBlendModeClear);
        arrow.lineWidth = 5;
        [arrow stroke];
        CGContextRestoreGState(context);
        [NSColor.blackColor setStroke];
        arrow.lineWidth = 2;
        [arrow stroke];
        CGContextEndTransparencyLayer(context);
        return YES;
    }];
    [image setTemplate:YES];
    image.accessibilityDescription = base.accessibilityDescription;
    return image;
}

inline void shin_status_presentation(NSStatusItem* item, NSImage* image) {
    if (item.length != NSSquareStatusItemLength) item.length = NSSquareStatusItemLength;
    if (item.button.title.length) item.button.title = @"";
    if (item.button.image != image) item.button.image = image;
    if (item.button.imagePosition != NSImageOnly) item.button.imagePosition = NSImageOnly;
}
