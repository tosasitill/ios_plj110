// Command-line exercise of the public app rendering path, not part of the library.
#import "system_render.h"
@interface PLJ110RenderProbe : NSObject
- (instancetype)initWithReuse:(BOOL)reuse;
- (BOOL)drawPixel:(CVPixelBufferRef)pixel;
- (BOOL)drawImage:(CGImageRef)image;
- (BOOL)finish;
@end
