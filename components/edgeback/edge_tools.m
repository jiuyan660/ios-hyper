/* SPDX-License-Identifier: MPL-2.0 */
// Quick ball: a pale tab at the screen's edge; pulled out it is a ball that follows the finger and settles at the nearer edge,
// tapped it opens a fan of five buttons. Side toolbox: a thin line at the edge; pulled in it opens a column of apps, held it
// can be moved. Sizes are for a 400 point wide screen and scale with it. At rest each has a window no bigger than its handle,
// so that every other touch goes where it always went; what opens has a window of its own over the whole screen.
#import "edge_tools.h"
#import <objc/message.h>
#import <notify.h>
#import <fcntl.h>
#import <unistd.h>
#import "board/redwood_edgeback_zones.h"

#define SETTINGS_FILE @"/var/mobile/Library/Preferences/com.redwood.edgetools.plist"        // Settings writes it
#define STATE_FILE    @"/var/mobile/Library/Preferences/com.redwood.edgetools.state.plist"  // this file does
#define RELOAD        "com.redwood.edgetools/reload"
#define MOST_APPS     10

static id<HKEdgeToolsHost> g_host;
static NSMutableDictionary *g_state;
static CGFloat U = 1;                                       // a point of a 400 point wide screen

static void
tell(NSString *text)
{
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		dprintf(fd, "edgeback tools: %s\n", text.UTF8String);
		close(fd);
	}
}

static void
after(double secs, dispatch_block_t what)
{
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(secs * NSEC_PER_SEC)), dispatch_get_main_queue(), what);
}

static void
remember(NSString *key, id value)
{
	g_state[key] = value;
	NSDictionary *copy = [g_state copy];
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		[copy writeToFile:STATE_FILE atomically:YES];
	});
}

static UIColor *
two(UIColor *light, UIColor *dark)
{
	return [UIColor colorWithDynamicProvider:^UIColor *(UITraitCollection *t) {
		return t.userInterfaceStyle == UIUserInterfaceStyleDark ? dark : light;
	}];
}

@interface HKToolWindow : UIWindow
@end
@implementation HKToolWindow
+ (BOOL)_isSecure { return NO; }
- (BOOL)canBecomeKeyWindow { return NO; }
@end

@interface HKToolRoot : UIViewController
@end
@implementation HKToolRoot
- (BOOL)shouldAutorotate { return NO; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskPortrait; }
@end

static CGSize
screen_size(void)
{
	return UIScreen.mainScreen.bounds.size;
}

static HKToolWindow *
tool_window(CGRect frame, CGFloat above)
{
	UIWindowScene *scene = [g_host edgeToolsScene];
	if (scene == nil) {
		return nil;
	}
	HKToolWindow *w = [[HKToolWindow alloc] initWithWindowScene:scene];
	w.rootViewController = [HKToolRoot new];
	w.frame = frame;
	w.windowLevel = 1000000 - 10 + above;                // under the Back gesture's wave
	w.backgroundColor = UIColor.clearColor;
	w.opaque = NO;
	w.rootViewController.view.backgroundColor = UIColor.clearColor;
	return w;
}

// all around what is open: a touch there closes it. Not quite clear: where a window has nothing at all to show, the touch goes
// to the app under it
static UIControl *
outside_of(CGSize size, id target, SEL close)
{
	UIControl *c = [[UIControl alloc] initWithFrame:(CGRect){ CGPointZero, size }];
	c.backgroundColor = [UIColor colorWithWhite:0 alpha:0.03];
	[c addTarget:target action:close forControlEvents:UIControlEventTouchDown];
	return c;
}

// ---------- the icons of the apps ----------

static UIImage *
app_icon(NSString *bid)
{
	static NSCache *cache;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ cache = [NSCache new]; });
	UIImage *i = [cache objectForKey:bid];
	SEL s = sel_registerName("_applicationIconImageForBundleIdentifier:format:scale:");
	if (i == nil && [UIImage respondsToSelector:s]) {
		i = ((UIImage *(*)(id, SEL, NSString *, int, CGFloat))objc_msgSend)([UIImage class], s, bid, 2, UIScreen.mainScreen.scale);
		if (i != nil) {
			[cache setObject:i forKey:bid];
		}
	}
	return i;
}

static id
ask(id from, const char *sel)
{
	SEL s = sel_registerName(sel);
	return [from respondsToSelector:s] ? ((id (*)(id, SEL))objc_msgSend)(from, s) : nil;
}

static BOOL
ask_bool(id from, const char *sel)
{
	SEL s = sel_registerName(sel);
	return [from respondsToSelector:s] && ((BOOL (*)(id, SEL))objc_msgSend)(from, s);
}

// bundle id -> name, of what the Home Screen can show
static NSDictionary<NSString *, NSString *> *
installed_apps(void)
{
	NSMutableDictionary *all = [NSMutableDictionary dictionary];
	for (id app in ask(ask(NSClassFromString(@"SBApplicationController"), "sharedInstance"), "allInstalledApplications")) {
		NSString *bid = ask(app, "bundleIdentifier"), *name = ask(app, "displayName");
		id info = ask(app, "info");
		if (bid.length == 0 || name.length == 0 || ask_bool(info, "hasHiddenTag") || ask_bool(info, "isHidden")) {
			continue;
		}
		all[bid] = name;
	}
	return all;
}

static NSArray<NSString *> *
chosen_apps(void)
{
	NSArray *a = g_state[@"apps"];
	if (![a isKindOfClass:[NSArray class]]) {
		a = @[ @"com.apple.mobilephone", @"com.apple.MobileSMS", @"com.apple.mobilesafari", @"com.apple.mobileslideshow",
		       @"com.apple.camera", @"com.apple.mobiletimer", @"com.apple.mobilecal", @"com.apple.Preferences" ];
	}
	NSDictionary *there = installed_apps();
	NSMutableArray *out = [NSMutableArray array];
	for (NSString *bid in a) {
		if ([bid isKindOfClass:[NSString class]] && there[bid] != nil && out.count < MOST_APPS) {
			[out addObject:bid];
		}
	}
	return out;
}

static void
open_app(NSString *bid)
{
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		id ws = ask(NSClassFromString(@"LSApplicationWorkspace"), "defaultWorkspace");
		SEL s = sel_registerName("openApplicationWithBundleID:");
		BOOL ok = [ws respondsToSelector:s] && ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, s, bid);
		if (!ok) {
			tell(@"an app did not open");
		}
	});
}

// ---------- a handle at the edge: what both have in common ----------

@interface HKHandle : UIView
@property (nonatomic, strong) HKToolWindow *win;
@property (nonatomic) BOOL right;
@property (nonatomic) CGFloat y;                            // its middle, a part of the screen's height
@property (nonatomic, copy) NSString *key;
@property (nonatomic) NSUInteger turn;                      // a timer of an older state does nothing
@end

@implementation HKHandle
- (void)load:(NSString *)key right:(BOOL)right y:(CGFloat)y
{
	self.key = key;
	NSNumber *r = g_state[[key stringByAppendingString:@"Right"]], *h = g_state[[key stringByAppendingString:@"Y"]];
	self.right = [r isKindOfClass:[NSNumber class]] ? r.boolValue : right;
	self.y = [h isKindOfClass:[NSNumber class]] ? MIN(MAX(h.doubleValue, 0.14), 0.84) : y;
}

- (void)save
{
	remember([self.key stringByAppendingString:@"Right"], @(self.right));
	remember([self.key stringByAppendingString:@"Y"], @(self.y));
	[g_host edgeToolsMoved];
}

- (BOOL)attach:(CGRect)frame
{
	self.win = tool_window(frame, 0);
	if (self.win == nil) {
		return NO;
	}
	[self.win.rootViewController.view addSubview:self];
	self.win.hidden = NO;
	return YES;
}

- (CGPoint)onScreen:(UITouch *)t
{
	CGPoint p = [t locationInView:self.win];
	CGPoint o = self.win.frame.origin;
	return CGPointMake(p.x + o.x, p.y + o.y);
}

- (CGFloat)zoneHalf { return 0; }

// iOS gives a window the touches where something is drawn, and nowhere else: a fill too faint to change a pixel makes all of the handle count
- (void)takeAll:(BOOL)all
{
	self.backgroundColor = all ? [UIColor colorWithWhite:0.5 alpha:0.0018] : UIColor.clearColor;
	SEL s = sel_registerName("setHitTestsAsOpaque:");
	if ([self.layer respondsToSelector:s]) {
		((void (*)(id, SEL, BOOL))objc_msgSend)(self.layer, s, all);
	}
}
@end

// ---------- Quick ball ----------

typedef NS_ENUM(NSInteger, HKBallLook) { HKBallTab, HKBallPale, HKBallDark };
enum { FAN_HOME, FAN_RECENTS, FAN_LOCK, FAN_SHOT, FAN_BACK, FAN_CLOSE };

@interface HKQuickBall : HKHandle
@end

@implementation HKQuickBall {
	UIView *_ball, *_tab;
	CAShapeLayer *_ring, *_arc;
	HKBallLook _look;
	CGPoint _from, _grab;
	BOOL _moved, _fromTab, _crossed;
	HKToolWindow *_stage;
	NSArray<UIButton *> *_fan;
	CADisplayLink *_follow;                              // while a finger holds the ball
	CGPoint _finger;
}

#define BALL (50 * U)
#define BALL_BOX (56 * U)
#define TAB_W (30 * U)                                       // (what a finger can take, not what is seen)
#define TAB_H (72 * U)

- (instancetype)init
{
	self = [super initWithFrame:CGRectZero];
	if (self) {
		[self load:@"ball" right:YES y:0.56];
		_ball = [[UIView alloc] initWithFrame:CGRectMake(0, 0, BALL, BALL)];
		_ball.layer.cornerRadius = BALL / 2;
		_ball.userInteractionEnabled = NO;
		_ring = [CAShapeLayer layer];
		_ring.path = [UIBezierPath bezierPathWithOvalInRect:CGRectInset(_ball.bounds, 11 * U, 11 * U)].CGPath;
		_ring.fillColor = nil;
		_ring.strokeColor = [UIColor colorWithWhite:1 alpha:0.88].CGColor;
		_ring.lineWidth = 1.7 * U;
		[_ball.layer addSublayer:_ring];
		_tab = [[UIView alloc] initWithFrame:CGRectMake(0, 0, TAB_W, TAB_H)];
		_tab.userInteractionEnabled = NO;
		_arc = [CAShapeLayer layer];
		_arc.fillColor = [UIColor colorWithWhite:0.82 alpha:0.72].CGColor;
		_arc.strokeColor = [UIColor colorWithWhite:0.45 alpha:0.5].CGColor;
		_arc.lineWidth = 0.4 * U;
		[_tab.layer addSublayer:_arc];
		[self addSubview:_ball];
		[self addSubview:_tab];
	}
	return self;
}

- (CGFloat)zoneHalf { return TAB_H / 2; }

- (CGRect)boxFor:(HKBallLook)look
{
	CGSize z = screen_size();
	CGSize s = look == HKBallTab ? CGSizeMake(TAB_W, TAB_H) : CGSizeMake(BALL_BOX, BALL_BOX);
	CGFloat in = look == HKBallTab ? 0 : 3.6 * U;
	return CGRectMake(self.right ? z.width - s.width - in : in, self.y * z.height - s.height / 2, s.width, s.height);
}

- (void)look:(HKBallLook)look
{
	_look = look;
	CGRect box = [self boxFor:look];
	self.win.frame = box;
	self.frame = (CGRect){ CGPointZero, box.size };
	_tab.hidden = look != HKBallTab;
	[self takeAll:look == HKBallTab];
	_ball.hidden = look == HKBallTab;
	_ball.transform = CGAffineTransformIdentity;
	_ball.center = CGPointMake(box.size.width / 2, box.size.height / 2);
	[self paint];
	if (look == HKBallTab) {
// a thin band bent like a bracket, its middle 8 points from the screen's edge, its ends nearer
		CGFloat r = 40 * U, half = asin(15.8 / 40), cx = self.right ? TAB_W - 8 * U + r : 8 * U - r;
		UIBezierPath *mid = [UIBezierPath bezierPathWithArcCenter:CGPointMake(cx, TAB_H / 2) radius:r
		    startAngle:(self.right ? M_PI : 0) - half endAngle:(self.right ? M_PI : 0) + half clockwise:YES];
		CGPathRef band = CGPathCreateCopyByStrokingPath(mid.CGPath, NULL, 3.8 * U, kCGLineCapRound, kCGLineJoinRound, 0);
		_arc.path = band;
		CGPathRelease(band);
	}
}

- (void)paint
{
	_ball.backgroundColor = _look == HKBallPale ? [UIColor colorWithWhite:0.78 alpha:0.55] : [UIColor colorWithRed:0.40 green:0.41 blue:0.43 alpha:0.97];
}

- (void)rest                                                 // dark, then pale, then the tab
{
	NSUInteger mine = ++self.turn;
	__weak HKQuickBall *me = self;
	after(1.2, ^{
		HKQuickBall *b = me;
		if (b == nil || b.turn != mine) {
			return;
		}
		b->_look = HKBallPale;
		[UIView animateWithDuration:0.3 delay:0 options:UIViewAnimationOptionAllowUserInteraction animations:^{ [b paint]; } completion:nil];
		after(1.6, ^{
			if (b.turn != mine) {
				return;
			}
			[UIView animateWithDuration:0.22 delay:0 options:UIViewAnimationOptionAllowUserInteraction animations:^{
				b->_ball.transform = CGAffineTransformMakeTranslation(b.right ? BALL * 0.8 : -BALL * 0.8, 0);
			} completion:^(BOOL done) {
				(void)done;
				if (b.turn == mine) {
					[b look:HKBallTab];
				}
			}];
		});
	});
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	(void)event;
	CGPoint p = [self onScreen:touches.anyObject];
	CGRect w = self.win.frame;
	self.turn++;
	_moved = _crossed = NO;
	_fromTab = _look == HKBallTab;
	_from = p;
	_grab = _fromTab ? CGPointZero : CGPointMake(CGRectGetMidX(w) - p.x, CGRectGetMidY(w) - p.y);
	if (!_fromTab) {
		_ball.transform = CGAffineTransformIdentity;
		_look = HKBallDark;
		[self paint];
	}
}

- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	(void)event;
	CGPoint p = [self onScreen:touches.anyObject];
	if (!_moved) {
		if (hypot(p.x - _from.x, p.y - _from.y) < 8 * U) {
			return;
		}
		_moved = YES;
		[self look:HKBallDark];
		_ball.transform = CGAffineTransformMakeScale(0.88, 0.88);
	}
	_finger = CGPointMake(p.x, p.y + _grab.y);
	BOOL right = p.x > screen_size().width / 2;
	if (right != self.right) {                           // past the middle: over to the other side
		self.right = right;
		_crossed = YES;
		[[[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight] impactOccurred];
	}
	if (_follow == nil) {
		_follow = [CADisplayLink displayLinkWithTarget:self selector:@selector(follow:)];
		[_follow addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
	}
}

// the ball never stays in the middle: it keeps to its side, leans a little to the finger and glides across when the side changes
- (void)follow:(CADisplayLink *)link
{
	CGSize z = screen_size();
	double dt = MIN(MAX(link.targetTimestamp - link.timestamp, 0.004), 0.05);
	CGFloat edge = CGRectGetMidX([self boxFor:HKBallDark]), away = self.right ? edge - _finger.x : _finger.x - edge;
	CGFloat lean = MIN(MAX(away, 0) * 0.16, 28 * U);
	CGPoint c = self.win.center, to = CGPointMake(self.right ? edge - lean : edge + lean, MIN(MAX(_finger.y, 60 * U), z.height - 60 * U));
	c.x += (to.x - c.x) * (1 - exp(-dt / 0.11));
	c.y += (to.y - c.y) * (1 - exp(-dt / 0.035));
	self.win.center = c;
}

- (void)letGo
{
	[_follow invalidate];
	_follow = nil;
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	(void)touches, (void)event;
	if (!_moved) {
		[self look:HKBallDark];
		[self openFan];
		return;
	}
	[self letGo];
	BOOL near = _fromTab && !_crossed && fabs(_finger.y - _from.y) < 70 * U;       // only pulled out: the fan at once
	self.y = MIN(MAX(_finger.y / screen_size().height, 0.14), 0.84);
	CGRect box = [self boxFor:HKBallDark];
	[UIView animateWithDuration:0.34 delay:0 usingSpringWithDamping:0.78 initialSpringVelocity:0 options:UIViewAnimationOptionAllowUserInteraction animations:^{
		self->_ball.transform = CGAffineTransformIdentity;
		self.win.frame = box;
	} completion:nil];
	[self save];
	if (near) {
		[self openFan];
	} else {
		[self rest];
	}
}

- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	(void)touches, (void)event;
	[self letGo];
	[self look:_moved ? HKBallDark : _look];
	[self rest];
}

static UIImage *
fan_picture(int which)
{
	CGFloat z = 24 * U;
	return [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(z, z)] imageWithActions:^(UIGraphicsImageRendererContext *c) {
		(void)c;
		CGFloat k = z / 24;
		UIBezierPath *p = [UIBezierPath bezierPath];
		p.lineWidth = (which == FAN_CLOSE ? 1.3 : 1.7) * k;
		p.lineCapStyle = kCGLineCapRound;
		p.lineJoinStyle = kCGLineJoinRound;
		void (^line)(CGFloat, CGFloat, CGFloat, CGFloat) = ^(CGFloat x, CGFloat y, CGFloat xx, CGFloat yy) {
			[p moveToPoint:CGPointMake(x * k, y * k)];
			[p addLineToPoint:CGPointMake(xx * k, yy * k)];
		};
		switch (which) {
		case FAN_HOME:
			[p appendPath:[UIBezierPath bezierPathWithRoundedRect:CGRectMake(3.5 * k, 3.5 * k, 17 * k, 17 * k) cornerRadius:4.5 * k]];
			break;
		case FAN_RECENTS:
			line(3.5, 5, 20.5, 5), line(3.5, 12, 20.5, 12), line(3.5, 19, 20.5, 19);
			break;
		case FAN_LOCK:
			[p appendPath:[UIBezierPath bezierPathWithRoundedRect:CGRectMake(4.3 * k, 10 * k, 15.4 * k, 11.5 * k) cornerRadius:3 * k]];
			[p moveToPoint:CGPointMake(7.6 * k, 10 * k)];
			[p addLineToPoint:CGPointMake(7.6 * k, 7 * k)];
			[p addArcWithCenter:CGPointMake(12 * k, 7 * k) radius:4.4 * k startAngle:M_PI endAngle:0 clockwise:YES];
			[p addLineToPoint:CGPointMake(16.4 * k, 10 * k)];
			break;
		case FAN_SHOT:
			[p moveToPoint:CGPointMake(4 * k, 10 * k)];
			[p addLineToPoint:CGPointMake(4 * k, 6.5 * k)];
			[p addQuadCurveToPoint:CGPointMake(7 * k, 3.5 * k) controlPoint:CGPointMake(4 * k, 3.5 * k)];
			[p addLineToPoint:CGPointMake(17 * k, 3.5 * k)];
			[p addQuadCurveToPoint:CGPointMake(20 * k, 6.5 * k) controlPoint:CGPointMake(20 * k, 3.5 * k)];
			[p addLineToPoint:CGPointMake(20 * k, 10 * k)];
			line(8.5, 7.5, 15.2, 16.6), line(15.5, 7.5, 8.8, 16.6);
			[p appendPath:[UIBezierPath bezierPathWithOvalInRect:CGRectMake(4.8 * k, 16 * k, 5 * k, 5 * k)]];
			[p appendPath:[UIBezierPath bezierPathWithOvalInRect:CGRectMake(14.2 * k, 16 * k, 5 * k, 5 * k)]];
			break;
		case FAN_BACK:
			line(15.5, 3.5, 7.5, 12), line(7.5, 12, 15.5, 20.5);
			break;
		default:
			line(8, 8, 16, 16), line(16, 8, 8, 16);
			break;
		}
		[UIColor.whiteColor setStroke];
		[p stroke];
	}];
}

- (void)openFan
{
	static NSString *const names[] = { @"Home", @"App Switcher", @"Lock Screen", @"Screenshot", @"Back", @"Close" };
	self.turn++;
	CGSize z = screen_size();
	_stage = tool_window((CGRect){ CGPointZero, z }, 1);
	if (_stage == nil) {
		return [self rest];
	}
	UIView *in = _stage.rootViewController.view;
	[in addSubview:outside_of(z, self, @selector(closeFan))];
	CGFloat sign = self.right ? -1 : 1, x = self.right ? z.width - 31 * U : 31 * U;
	CGFloat y = MIN(MAX(self.y * z.height, 180 * U), z.height - 160 * U);
	NSMutableArray *fan = [NSMutableArray array];
	for (int i = 0; i <= FAN_CLOSE; i++) {
		CGFloat d = (i == FAN_CLOSE ? 44 : 52) * U, a = (i - 2) * 42.5 * M_PI / 180;
		UIButton *b = [UIButton buttonWithType:UIButtonTypeCustom];
		b.bounds = CGRectMake(0, 0, d, d);
		b.layer.cornerRadius = d / 2;
		b.backgroundColor = [UIColor colorWithRed:0.28 green:0.28 blue:0.31 alpha:0.82];
		b.tag = i;
		b.accessibilityLabel = names[i];
		[b setImage:fan_picture(i) forState:UIControlStateNormal];
		[b addTarget:self action:@selector(tapped:) forControlEvents:UIControlEventTouchUpInside];
		b.center = CGPointMake(x, y);
		b.alpha = 0;
		b.transform = CGAffineTransformMakeScale(0.4, 0.4);
		[in addSubview:b];
		[fan addObject:b];
		CGPoint to = i == FAN_CLOSE ? CGPointMake(x, y) : CGPointMake(x + sign * 95 * U * cos(a), y + 95 * U * sin(a));
		[UIView animateWithDuration:0.28 delay:0 usingSpringWithDamping:0.82 initialSpringVelocity:0 options:UIViewAnimationOptionAllowUserInteraction animations:^{
			b.center = to;
			b.alpha = 1;
			b.transform = CGAffineTransformIdentity;
		} completion:nil];
	}
	_fan = fan;
	_stage.hidden = NO;
	self.win.hidden = YES;
}

- (void)closeFan
{
	HKToolWindow *stage = _stage;
	CGPoint mid = _fan.lastObject.center;
	if (stage == nil) {
		return;
	}
	_stage = nil;
	stage.userInteractionEnabled = NO;
	[UIView animateWithDuration:0.15 animations:^{
		for (UIButton *b in self->_fan) {
			b.center = mid;
			b.alpha = 0;
			b.transform = CGAffineTransformMakeScale(0.4, 0.4);
		}
	} completion:^(BOOL done) {
		(void)done;
		stage.hidden = YES;
	}];
	_fan = nil;
	self.win.hidden = NO;
	[self look:HKBallDark];
	[self rest];
}

- (void)gone                                                 // the phone was locked, turned, ...
{
	self.turn++;
	[self letGo];
	_stage.hidden = YES;
	_stage = nil;
	_fan = nil;
	[self look:HKBallTab];
}

- (void)tapped:(UIButton *)b
{
	NSInteger what = b.tag;
	[self closeFan];
	if (what == FAN_CLOSE) {
		return;
	}
	if (what == FAN_SHOT) {                              // not in the picture itself
		self.win.hidden = YES;
	}
	__weak HKQuickBall *me = self;
	after(what == FAN_SHOT ? 0.35 : 0.2, ^{
		UIApplication *sb = UIApplication.sharedApplication;
		SEL recents = sel_registerName("_handleOpenAppSwitcherShortcut:"), shot = sel_registerName("takeScreenshot"), lock = sel_registerName("lockAndDimDevice"), key = sel_registerName("_handleLockShortcut:");
		id agent = ask(sb, "pluginUserAgent");
		BOOL ok = YES;
		switch (what) {
		case FAN_HOME:
			[g_host edgeToolsHome];
			break;
		case FAN_BACK:
			[g_host edgeToolsBack];
			break;
		case FAN_RECENTS:
			if ((ok = [sb respondsToSelector:recents])) {
				((void (*)(id, SEL, id))objc_msgSend)(sb, recents, nil);
			}
			break;
		case FAN_LOCK:
			if ((ok = [agent respondsToSelector:lock])) {
				((void (*)(id, SEL))objc_msgSend)(agent, lock);
			} else if ((ok = [sb respondsToSelector:key])) {
				((void (*)(id, SEL, id))objc_msgSend)(sb, key, nil);
			}
			break;
		case FAN_SHOT:
			if ((ok = [sb respondsToSelector:shot])) {
				((void (*)(id, SEL))objc_msgSend)(sb, shot);
			}
			after(0.6, ^{ me.win.hidden = NO; });
			break;
		}
		tell([NSString stringWithFormat:@"ball button %ld %@", (long)what, ok ? @"done" : @"NOT THERE"]);
	});
}
@end

// ---------- Side toolbox ----------

@class HKToolbox;
@interface HKToolboxEdit : UIView <UICollectionViewDataSource, UICollectionViewDelegate>
- (instancetype)initWithFrame:(CGRect)frame done:(dispatch_block_t)done;
@end

@interface HKAppCell : UICollectionViewCell
@property (nonatomic, strong) UIImageView *icon, *badge;
@property (nonatomic, strong) UILabel *name;
@end
@implementation HKAppCell
- (instancetype)initWithFrame:(CGRect)frame
{
	self = [super initWithFrame:frame];
	if (self) {
		CGFloat s = 52 * U, w = frame.size.width;
		self.icon = [[UIImageView alloc] initWithFrame:CGRectMake((w - s) / 2, 6 * U, s, s)];
		self.icon.layer.cornerRadius = 12 * U;
		self.icon.layer.cornerCurve = kCACornerCurveContinuous;
		self.icon.clipsToBounds = YES;
		self.badge = [[UIImageView alloc] initWithFrame:CGRectMake((w + s) / 2 - 14 * U, 0, 21 * U, 21 * U)];
		self.name = [[UILabel alloc] initWithFrame:CGRectMake(0, s + 9 * U, w, 15 * U)];
		self.name.font = [UIFont systemFontOfSize:11 * U];
		self.name.textAlignment = NSTextAlignmentCenter;
		self.name.textColor = UIColor.whiteColor;
		for (UIView *v in @[ self.icon, self.badge, self.name ]) {
			[self.contentView addSubview:v];
		}
	}
	return self;
}
@end

@implementation HKToolboxEdit {
	NSMutableArray<NSString *> *_mine;
	NSArray<NSString *> *_all;
	NSDictionary<NSString *, NSString *> *_names;
	UICollectionView *_left, *_grid;
	dispatch_block_t _done;
}

- (UICollectionView *)list:(CGRect)frame cell:(CGSize)cell
{
	UICollectionViewFlowLayout *l = [UICollectionViewFlowLayout new];
	l.itemSize = cell;
	l.minimumInteritemSpacing = 0;
	l.minimumLineSpacing = 6 * U;
	UICollectionView *v = [[UICollectionView alloc] initWithFrame:frame collectionViewLayout:l];
	v.backgroundColor = UIColor.clearColor;
	v.dataSource = self;
	v.delegate = self;
	v.showsVerticalScrollIndicator = NO;
	v.contentInset = UIEdgeInsetsMake(0, 0, 40 * U, 0);
	[v registerClass:[HKAppCell class] forCellWithReuseIdentifier:@"a"];
	[self addSubview:v];
	return v;
}

- (instancetype)initWithFrame:(CGRect)frame done:(dispatch_block_t)done
{
	self = [super initWithFrame:frame];
	if (self) {
		BOOL zh = [NSLocale.preferredLanguages.firstObject hasPrefix:@"zh"];
		CGFloat w = frame.size.width, h = frame.size.height, top = 176 * U;
		_done = [done copy];
		_mine = [chosen_apps() mutableCopy];
		_names = installed_apps();
		_all = [_names keysSortedByValueUsingSelector:@selector(localizedCaseInsensitiveCompare:)];
		UIVisualEffectView *back = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemMaterialDark]];
		back.frame = self.bounds;
		[self addSubview:back];
		UILabel *title = [[UILabel alloc] initWithFrame:CGRectMake(20 * U, 72 * U, w - 120 * U, 32 * U)];
		title.text = zh ? @"编辑侧边工具箱" : @"Edit side toolbox";
		title.font = [UIFont systemFontOfSize:25 * U weight:UIFontWeightRegular];
		title.textColor = UIColor.whiteColor;
		UILabel *text = [[UILabel alloc] initWithFrame:CGRectMake(20 * U, 108 * U, w - 40 * U, 40 * U)];
		text.text = zh ? @"最多添加 10 个 App。长按可重新排列。" : @"Add up to 10 apps. Press and hold to rearrange.";
		text.font = [UIFont systemFontOfSize:13 * U];
		text.numberOfLines = 2;
		text.textColor = [UIColor colorWithWhite:1 alpha:0.6];
		UIButton *ok = [UIButton buttonWithType:UIButtonTypeSystem];
		ok.frame = CGRectMake(w - 88 * U, 74 * U, 68 * U, 32 * U);
		ok.backgroundColor = [UIColor colorWithWhite:1 alpha:0.9];
		ok.layer.cornerRadius = 16 * U;
		ok.titleLabel.font = [UIFont systemFontOfSize:14 * U weight:UIFontWeightMedium];
		[ok setTitleColor:UIColor.blackColor forState:UIControlStateNormal];
		[ok setTitle:zh ? @"完成" : @"Done" forState:UIControlStateNormal];
		[ok addTarget:self action:@selector(finish) forControlEvents:UIControlEventTouchUpInside];
		for (UIView *v in @[ title, text, ok ]) {
			[self addSubview:v];
		}
		UIView *plate = [[UIView alloc] initWithFrame:CGRectMake(12 * U, top - 10 * U, 84 * U, h - top - 30 * U)];
		plate.backgroundColor = [UIColor colorWithWhite:1 alpha:0.1];
		plate.layer.cornerRadius = 20 * U;
		[self addSubview:plate];
		_left = [self list:CGRectMake(12 * U, top, 84 * U, h - top - 50 * U) cell:CGSizeMake(84 * U, 66 * U)];
		_grid = [self list:CGRectMake(108 * U, top, w - 120 * U, h - top) cell:CGSizeMake(floor((w - 120 * U) / 3), 84 * U)];
		[_left addGestureRecognizer:[[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(arrange:)]];
	}
	return self;
}

- (void)finish
{
	remember(@"apps", [_mine copy]);
	_done();
}

- (void)arrange:(UILongPressGestureRecognizer *)g
{
	CGPoint p = [g locationInView:_left];
	NSIndexPath *at = [_left indexPathForItemAtPoint:p];
	switch (g.state) {
	case UIGestureRecognizerStateBegan:
		if (at != nil) {
			[_left beginInteractiveMovementForItemAtIndexPath:at];
		}
		break;
	case UIGestureRecognizerStateChanged:
		[_left updateInteractiveMovementTargetPosition:CGPointMake(42 * U, p.y)];
		break;
	case UIGestureRecognizerStateEnded:
		[_left endInteractiveMovement];
		break;
	default:
		[_left cancelInteractiveMovement];
		break;
	}
}

- (BOOL)collectionView:(UICollectionView *)v canMoveItemAtIndexPath:(NSIndexPath *)at { (void)at; return v == _left; }

- (void)collectionView:(UICollectionView *)v moveItemAtIndexPath:(NSIndexPath *)from toIndexPath:(NSIndexPath *)to
{
	(void)v;
	NSString *bid = _mine[(NSUInteger)from.item];
	[_mine removeObjectAtIndex:(NSUInteger)from.item];
	[_mine insertObject:bid atIndex:(NSUInteger)to.item];
}

- (NSInteger)collectionView:(UICollectionView *)v numberOfItemsInSection:(NSInteger)section
{
	(void)section;
	return (NSInteger)(v == _left ? _mine.count : _all.count);
}

- (UICollectionViewCell *)collectionView:(UICollectionView *)v cellForItemAtIndexPath:(NSIndexPath *)at
{
	HKAppCell *c = [v dequeueReusableCellWithReuseIdentifier:@"a" forIndexPath:at];
	BOOL left = v == _left;
	NSString *bid = left ? _mine[(NSUInteger)at.item] : _all[(NSUInteger)at.item];
	c.icon.image = app_icon(bid);
	c.name.text = left ? nil : _names[bid];
	c.badge.hidden = !left && [_mine containsObject:bid];
	c.badge.image = [[UIImage systemImageNamed:left ? @"minus.circle.fill" : @"plus.circle.fill"]
	    imageByApplyingSymbolConfiguration:[UIImageSymbolConfiguration configurationWithPaletteColors:
	        @[ UIColor.whiteColor, left ? UIColor.systemRedColor : UIColor.systemGreenColor ]]];
	return c;
}

- (void)collectionView:(UICollectionView *)v didSelectItemAtIndexPath:(NSIndexPath *)at
{
	if (v == _left) {
		[_mine removeObjectAtIndex:(NSUInteger)at.item];
	} else {
		NSString *bid = _all[(NSUInteger)at.item];
		if ([_mine containsObject:bid] || _mine.count >= MOST_APPS) {
			return;
		}
		[_mine addObject:bid];
	}
	[_left reloadData];
	[_grid reloadData];
}
@end

@interface HKToolbox : HKHandle
@end

@implementation HKToolbox {
	UIView *_line;
	CGPoint _from;
	BOOL _held, _opened;
	HKToolWindow *_stage;
	UIView *_panel;
}

#define LINE_H (66 * U)
#define LINE_BOX_W (34 * U)                                  // what a finger can take

- (instancetype)init
{
	self = [super initWithFrame:CGRectZero];
	if (self) {
		[self load:@"box" right:NO y:0.4];
		_line = [UIView new];
		_line.userInteractionEnabled = NO;
		_line.backgroundColor = [UIColor colorWithWhite:0.56 alpha:0.95];
		[self addSubview:_line];
	}
	return self;
}

- (CGFloat)zoneHalf { return LINE_H / 2 + 15 * U; }

- (CGRect)box
{
	CGSize z = screen_size();
	CGFloat h = LINE_H + 30 * U;
	return CGRectMake(self.right ? z.width - LINE_BOX_W : 0, self.y * z.height - h / 2, LINE_BOX_W, h);
}

- (void)place:(BOOL)thick
{
	CGSize s = [self box].size;
	CGFloat w = (thick ? 15 : 3) * U, h = (thick ? 69 : 66) * U, in = (thick ? 5 : 6) * U;
	self.frame = (CGRect){ CGPointZero, s };
	_line.frame = CGRectMake(self.right ? s.width - in - w : in, (s.height - h) / 2, w, h);
	_line.layer.cornerRadius = w / 2;
	[self takeAll:!thick];
}

- (void)settle
{
	_held = NO;
	CGRect box = [self box];
	[UIView animateWithDuration:0.25 delay:0 options:UIViewAnimationOptionAllowUserInteraction | UIViewAnimationOptionCurveEaseOut animations:^{
		self.win.frame = box;
		[self place:NO];
	} completion:nil];
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	(void)event;
	_from = [self onScreen:touches.anyObject];
	_held = _opened = NO;
	NSUInteger mine = ++self.turn;
	__weak HKToolbox *me = self;
	after(0.28, ^{
		if (me.turn == mine) {
			[me hold];
		}
	});
}

- (void)hold                                                 // from now on it moves with the finger
{
	self.turn++;
	_held = YES;
	[[[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium] impactOccurred];
	[UIView animateWithDuration:0.15 delay:0 options:UIViewAnimationOptionAllowUserInteraction animations:^{ [self place:YES]; } completion:nil];
}

- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	(void)event;
	CGPoint p = [self onScreen:touches.anyObject];
	CGSize z = screen_size();
	if (_held) {
		BOOL right = p.x > z.width / 2, over = right != self.right;
		self.y = MIN(MAX(p.y / z.height, 0.14), 0.84);
		self.right = right;
		void (^move)(void) = ^{
			self.win.frame = [self box];
			[self place:YES];
		};
		if (over) {
			[UIView animateWithDuration:0.12 delay:0 options:UIViewAnimationOptionAllowUserInteraction animations:move completion:nil];
		} else {
			move();
		}
		return;
	}
	CGFloat in = self.right ? _from.x - p.x : p.x - _from.x;
	if (_opened) {
		return;
	}
	if (in > 10 * U && in > fabs(p.y - _from.y)) {
		_opened = YES;
		self.turn++;
		[self openPanel];
	} else if (fabs(p.y - _from.y) > 14 * U) {
		[self hold];                                 // pulled along the edge: moved, without the wait
	}
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	(void)touches, (void)event;
	self.turn++;
	if (_held) {
		[self settle];
		[self save];
	}
}

- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	tell([NSString stringWithFormat:@"toolbox: iOS took the touch away (%@)", _held ? @"moving" : _opened ? @"open" : @"waiting"]);
	[self touchesEnded:touches withEvent:event];
}

- (void)openPanel
{
	CGSize z = screen_size();
	[self closeNow];                                     // never two of them
	_stage = tool_window((CGRect){ CGPointZero, z }, 2);
	if (_stage == nil) {
		return;
	}
	UIView *in = _stage.rootViewController.view;
	[in addSubview:outside_of(z, self, @selector(closePanel))];

	NSArray<NSString *> *apps = chosen_apps();
	CGFloat w = 66 * U, step = 55 * U, icon = 40 * U, edge = 15 * U, all = edge + step * (apps.count + 1);
	CGFloat h = MIN(all, 361 * U), y = MIN(MAX(self.y * z.height - h / 2, 70 * U), z.height - h - 60 * U);
	_panel = [[UIView alloc] initWithFrame:CGRectMake(self.right ? z.width - w - 11 * U : 11 * U, y, w, h)];
	_panel.backgroundColor = two([UIColor colorWithRed:0.973 green:0.965 blue:0.98 alpha:1], [UIColor colorWithWhite:0.17 alpha:1]);
	_panel.layer.cornerRadius = 17 * U;
	_panel.layer.cornerCurve = kCACornerCurveContinuous;
	_panel.layer.shadowOpacity = 0.22f;
	_panel.layer.shadowRadius = 18 * U;
	_panel.layer.shadowOffset = CGSizeMake(0, 5 * U);
	_panel.layer.shadowPath = [UIBezierPath bezierPathWithRoundedRect:_panel.bounds cornerRadius:17 * U].CGPath;
	UIScrollView *list = [[UIScrollView alloc] initWithFrame:_panel.bounds];
	list.layer.cornerRadius = 17 * U;
	list.layer.cornerCurve = kCACornerCurveContinuous;
	list.clipsToBounds = YES;
	list.showsVerticalScrollIndicator = NO;
	list.contentSize = CGSizeMake(w, all);
	list.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
	NSDictionary *names = installed_apps();
	for (NSUInteger i = 0; i <= apps.count; i++) {
		NSString *bid = i < apps.count ? apps[i] : nil;
		UIButton *b = [UIButton buttonWithType:UIButtonTypeCustom];
		b.frame = CGRectMake((w - icon) / 2, edge + step * i, icon, icon);
		b.layer.cornerRadius = 9.5 * U;
		b.layer.cornerCurve = kCACornerCurveContinuous;
		b.clipsToBounds = YES;
		if (bid != nil) {
			[b setBackgroundImage:app_icon(bid) forState:UIControlStateNormal];
			b.accessibilityLabel = names[bid];
		} else {
			b.backgroundColor = two([UIColor colorWithWhite:0.8 alpha:1], [UIColor colorWithWhite:0.32 alpha:1]);
			b.tintColor = UIColor.whiteColor;
			b.accessibilityLabel = @"Edit";
			[b setImage:[UIImage systemImageNamed:@"plus" withConfiguration:[UIImageSymbolConfiguration configurationWithPointSize:17 * U weight:UIImageSymbolWeightMedium]]
			    forState:UIControlStateNormal];
		}
		__weak HKToolbox *me = self;
		[b addAction:[UIAction actionWithHandler:^(UIAction *a) {
			(void)a;
			if (bid == nil) {
				[me edit];
			} else {
				[me closePanel];
				open_app(bid);
			}
		}] forControlEvents:UIControlEventTouchUpInside];
		[list addSubview:b];
	}
	[_panel addSubview:list];
	[in addSubview:_panel];
	UISwipeGestureRecognizer *back = [[UISwipeGestureRecognizer alloc] initWithTarget:self action:@selector(closePanel)];
	back.direction = self.right ? UISwipeGestureRecognizerDirectionRight : UISwipeGestureRecognizerDirectionLeft;
	[_panel addGestureRecognizer:back];
	_panel.transform = CGAffineTransformMakeTranslation(self.right ? w + 24 * U : -w - 24 * U, 0);
	_stage.hidden = NO;
	_line.hidden = YES;
	[UIView animateWithDuration:0.3 delay:0 usingSpringWithDamping:0.86 initialSpringVelocity:0 options:UIViewAnimationOptionAllowUserInteraction animations:^{
		self->_panel.transform = CGAffineTransformIdentity;
	} completion:nil];
	tell([NSString stringWithFormat:@"toolbox open, %lu apps", (unsigned long)apps.count]);
}

- (void)closeNow
{
	_stage.hidden = YES;
	_stage = nil;
	_panel = nil;
	_line.hidden = NO;
}

- (void)closePanel
{
	HKToolWindow *stage = _stage;
	UIView *panel = _panel;
	if (stage == nil) {
		return;
	}
	_stage = nil;
	_panel = nil;
	tell(@"toolbox closed");
	stage.userInteractionEnabled = NO;
	[UIView animateWithDuration:0.18 animations:^{
		panel.transform = CGAffineTransformMakeTranslation(self.right ? 90 * U : -90 * U, 0);
		panel.alpha = 0;
	} completion:^(BOOL done) {
		(void)done;
		stage.hidden = YES;
	}];
	_line.hidden = NO;
}

- (void)edit
{
	UIView *in = _stage.rootViewController.view;
	__weak HKToolbox *me = self;
	HKToolboxEdit *e = [[HKToolboxEdit alloc] initWithFrame:in.bounds done:^{ [me closePanel]; }];
	e.alpha = 0;
	[in addSubview:e];
	[UIView animateWithDuration:0.22 animations:^{ e.alpha = 1; self->_panel.alpha = 0; }];
}

- (void)gone
{
	self.turn++;
	[self closeNow];
	_held = NO;
	self.win.frame = [self box];
	[self place:NO];
}
@end

// ---------- on and off ----------

static void apply(void);
static HKQuickBall *g_ball;
static HKToolbox *g_box;
static BOOL g_hidden = YES;

static void
apply(void)
{
	NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:SETTINGS_FILE];
	BOOL ball = [d[@"quickBall"] respondsToSelector:@selector(boolValue)] && [d[@"quickBall"] boolValue];
	BOOL box = [d[@"sideToolbox"] respondsToSelector:@selector(boolValue)] && [d[@"sideToolbox"] boolValue];
	CGSize z = screen_size();
	U = MIN(z.width, z.height) / 400;
	if (ball && g_ball == nil) {
		HKQuickBall *b = [HKQuickBall new];
		if ([b attach:[b boxFor:HKBallTab]]) {
			g_ball = b;
			[b look:HKBallTab];
		}
	} else if (!ball && g_ball != nil) {
		[g_ball gone];
		g_ball.win.hidden = YES;
		g_ball = nil;
	}
	if (box && g_box == nil) {
		HKToolbox *b = [HKToolbox new];
		if ([b attach:[b box]]) {
			g_box = b;
			[b place:NO];
		}
	} else if (!box && g_box != nil) {
		[g_box gone];
		g_box.win.hidden = YES;
		g_box = nil;
	}
	g_ball.win.hidden = g_hidden;
	g_box.win.hidden = g_hidden;
	static int told = -1;
	int now = (g_ball != nil) | (g_box != nil) << 1 | (int)ball << 2 | (int)box << 3;
	if (told != now) {
		told = now;
		tell([NSString stringWithFormat:@"quick ball %@, side toolbox %@", !ball ? @"off" : g_ball ? @"on" : @"waits for the screen",
		      !box ? @"off" : g_box ? @"on" : @"waits for the screen"]);
	}
	[g_host edgeToolsMoved];
	static int tries;
	if (!g_hidden && ((ball && g_ball == nil) || (box && g_box == nil)) && tries++ < 20) {
		after(1, ^{ apply(); });                     // SpringBoard has no scene yet
	}
}

void
hk_edge_tools_context(BOOL hidden)
{
	if (hidden == g_hidden) {
		return;
	}
	g_hidden = hidden;
	if (hidden) {
		[g_ball gone];
		[g_box gone];
	}
	apply();
}

static uint32_t
zone_of(HKHandle *h)
{
	if (h == nil || g_hidden) {
		return 0;
	}
	CGFloat half = [h zoneHalf] / screen_size().height;
	return rw_eb_zone_pack(h.right, (uint32_t)MAX((h.y - half) * 1000, 0), (uint32_t)MIN((h.y + half) * 1000, 1000));
}

uint32_t
hk_edge_tools_zones(void)
{
	return zone_of(g_ball) | zone_of(g_box) << 16;
}

void
hk_edge_tools_start(id<HKEdgeToolsHost> host)
{
	static int token;
	g_host = host;
	g_state = [NSMutableDictionary dictionaryWithContentsOfFile:STATE_FILE] ?: [NSMutableDictionary dictionary];
	notify_register_dispatch(RELOAD, &token, dispatch_get_main_queue(), ^(int t) {
		(void)t;
		apply();
	});
}
