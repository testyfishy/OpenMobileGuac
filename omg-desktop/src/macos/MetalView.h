#pragma once

#import <Cocoa/Cocoa.h>
#import <MetalKit/MetalKit.h>

#include "ui/RemoteSession.h"

@interface OmgMetalView : MTKView <MTKViewDelegate>

@property (nonatomic, assign) omg::IRemoteSession* session;
@property (nonatomic, assign) BOOL scaleFit;
@property (nonatomic, assign) int casLevel; // 0=Off, 1=Crisp, 2=Max
@property (nonatomic, assign) BOOL swapCmdCtrl;

- (void)resetSessionState;

@end
