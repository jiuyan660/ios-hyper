/* the Control Center button's picture: the back's camera module, the two lenses cut out, as on Settings' Rear Display row */
#ifndef REAR_GLYPH_H
#define REAR_GLYPH_H

#include <CoreGraphics/CoreGraphics.h>

#define REAR_GLYPH_PT   34.0

static CGImageRef
rear_glyph_image(CGFloat scale)
{
	const size_t side = (size_t)(REAR_GLYPH_PT * scale);
	const CGFloat w = 30, h = 22.5, x = (REAR_GLYPH_PT - w) / 2, y = (REAR_GLYPH_PT - h) / 2, r = 4.3;
	CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
	CGContextRef c = CGBitmapContextCreate(NULL, side, side, 8, 0, rgb, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
	CGImageRef image = NULL;

	CGColorSpaceRelease(rgb);
	if (c == NULL) {
		return NULL;
	}
	CGContextScaleCTM(c, scale, scale);
	CGPathRef body = CGPathCreateWithRoundedRect(CGRectMake(x, y, w, h), 4.5, 4.5, NULL);
	CGContextSetRGBFillColor(c, 0, 0, 0, 1);
	CGContextAddPath(c, body);
	CGContextFillPath(c);
	CGPathRelease(body);
	CGContextSetBlendMode(c, kCGBlendModeClear);
	CGContextFillEllipseInRect(c, CGRectMake(x + 6.2 - r, y + 0.285 * h - r, 2 * r, 2 * r));
	CGContextFillEllipseInRect(c, CGRectMake(x + 6.2 - r, y + 0.715 * h - r, 2 * r, 2 * r));
	image = CGBitmapContextCreateImage(c);
	CGContextRelease(c);
	return image;
}
#endif
