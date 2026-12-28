/* SPDX-License-Identifier: MPL-2.0 */
// Quick ball and Side toolbox (Settings > Xiaomi > Accessibility): drawn by SpringBoard over the apps. Off unless turned on.
#pragma once
#import <UIKit/UIKit.h>

@protocol HKEdgeToolsHost <NSObject>
- (UIWindowScene *)edgeToolsScene;
- (void)edgeToolsHome;
- (void)edgeToolsBack;
- (void)edgeToolsMoved;                 // the zones below changed: the kernel has to know
@end

void hk_edge_tools_start(id<HKEdgeToolsHost> host);
void hk_edge_tools_context(BOOL hidden);        // screen off, locked, landscape, Control Center
uint32_t hk_edge_tools_zones(void);             // for rw_edgeback_context.zones
