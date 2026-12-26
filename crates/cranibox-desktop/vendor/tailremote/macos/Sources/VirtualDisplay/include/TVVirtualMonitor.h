#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

/// Releasing the last reference disconnects the monitor from WindowServer.
@interface TVVirtualMonitor : NSObject
- (nullable instancetype)initWithName:(NSString *)name;
@property(nonatomic, readonly) CGDirectDisplayID displayID;
- (BOOL)setWidth:(NSUInteger)width height:(NSUInteger)height highDensity:(BOOL)highDensity
    NS_SWIFT_NAME(configure(width:height:hiDPI:));
@end

NS_ASSUME_NONNULL_END
