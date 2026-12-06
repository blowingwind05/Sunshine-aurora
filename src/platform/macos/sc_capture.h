/**
 * @file src/platform/macos/sc_capture.h
 * @brief Narrow ScreenCaptureKit backport from Sunshine PR #5511, by martona
 *        and contributors (GPL-3.0). Aurora supplies the verified content filter.
 */
#pragma once

#import <CoreMedia/CoreMedia.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

@interface SCCapture: NSObject <SCStreamDelegate, SCStreamOutput>
- (instancetype)initWithFilter:(SCContentFilter *)filter
                         width:(int)width
                        height:(int)height
                     frameRate:(int)frameRate
                   pixelFormat:(OSType)pixelFormat
                   showsCursor:(BOOL)showsCursor;
- (instancetype)initWithDisplayID:(CGDirectDisplayID)displayID
                            width:(int)width
                           height:(int)height
                        frameRate:(int)frameRate
                      pixelFormat:(OSType)pixelFormat;
/** @brief Open the exact display with an explicit upper bound on update frequency. */
- (instancetype)initWithDisplayID:(CGDirectDisplayID)displayID
                            width:(int)width
                           height:(int)height
                        frameRate:(int)frameRate
                      pixelFormat:(OSType)pixelFormat
                     exactCadence:(BOOL)exactCadence;
- (BOOL)start;
/** @brief Start capture with a caller-supplied timeout in nanoseconds. */
- (BOOL)startWithin:(int64_t)timeout_ns;
- (void)stop;
- (BOOL)failed;
- (CMSampleBufferRef)copyLatestSampleBufferWaiting:(int64_t)timeout_ns CF_RETURNS_RETAINED;
@end
