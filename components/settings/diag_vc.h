/*
 * diag_vc.h -- On-device Diagnostics & Log Collector UI for Settings > Xiaomi.
 *
 * Copyright (c) 2026 Hyper-IOS contributors. MIT License.
 */
#pragma once
#import <UIKit/UIKit.h>

@interface HKDiagController : UIViewController
- (instancetype)initWithChinese:(BOOL)zh;
@end
