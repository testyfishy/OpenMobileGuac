#pragma once

#import <Cocoa/Cocoa.h>
#import <MetalKit/MetalKit.h>

#include "ui/RemoteSession.h"

#include <functional>

@interface OmgMetalView : MTKView <MTKViewDelegate>

@property (nonatomic, assign) omg::IRemoteSession* session;
@property (nonatomic, assign) BOOL scaleFit;
@property (nonatomic, assign) int casLevel; // 0=Off, 1=Crisp, 2=Max
@property (nonatomic, assign) BOOL swapCmdCtrl;
@property (nonatomic, copy) void (^onResizeBackingSize)(int widthPx, int heightPx, int dpi);

- (void)resetSessionState;
- (void)releaseAllInputs;

@end
