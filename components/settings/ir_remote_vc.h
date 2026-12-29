/*
 * ir_remote_vc.h -- Native UIKit IR Remote controller for Settings > Xiaomi.
 *
 * Copyright (c) 2026 Hyper-IOS contributors. MIT License.
 */
#pragma once
#import <UIKit/UIKit.h>

@interface HKIRRemoteController : UIViewController
- (instancetype)initWithChinese:(BOOL)zh;
@end
