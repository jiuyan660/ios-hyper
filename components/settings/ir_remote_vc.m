/*
 * ir_remote_vc.m -- Apple-native UIKit IR Remote panel (0 PrivateFrameworks) for Settings > Xiaomi.
 *
 * Uses direct /dev/hakios-ir ioctl when permitted, and automatically falls back to spawning
 * the unsandboxed /hakios/bin/irtool helper when running inside sandboxed Preferences.app.
 *
 * Copyright (c) 2026 Hyper-IOS contributors. MIT License.
 */
#import "ir_remote_vc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "board/hakios_ir.h"
#include "ir_codes.h"

extern char **environ;

typedef NS_ENUM(NSInteger, HKIRTab) {
	HKIRTabMiTV = 0,
	HKIRTabTV = 1,
	HKIRTabSTB = 2,
	HKIRTabAC = 3,
};

struct hk_nec_key {
	const char *name;
	uint8_t cmd;
};

static const struct hk_nec_key k_lg_tv_keys[] = {
	{ "power",    0x10u },
	{ "mute",     0x90u },
	{ "source",   0xd0u },
	{ "vol+",     0x40u },
	{ "vol-",     0xc0u },
	{ "up",       0x02u },
	{ "down",     0x82u },
	{ "left",     0xe0u },
	{ "right",    0x60u },
	{ "ok",       0x22u },
	{ "back",     0x14u },
	{ "home",     0x3eu },
	{ "menu",     0xc2u },
	{ "settings", 0xc2u },
};

static NSArray<NSString *> *
stb_preset_names(BOOL zh)
{
	if (zh) {
		return @[
			@"中兴 / 移动魔百盒 (22:DD)",
			@"移动机顶盒 #2 (B3:4C)",
			@"移动机顶盒 #3 (B2:4D)",
			@"通用 NEC 机顶盒 #4 (00:FF)",
			@"电信 / 联通机顶盒 #5 (01:FD)",
			@"通用机顶盒 #6 (00:FF)",
			@"移动机顶盒 #7 (B1:4E)",
			@"广电 / 定制机顶盒 #8 (3B:C4)",
		];
	}
	return @[
		@"ZTE / Mobile STB #1 (22:DD)",
		@"Mobile STB #2 (B3:4C)",
		@"Mobile STB #3 (B2:4D)",
		@"Generic NEC STB #4 (00:FF)",
		@"Telecom / Unicom #5 (01:FD)",
		@"Generic STB #6 (00:FF)",
		@"Mobile STB #7 (B1:4E)",
		@"Cable STB #8 (3B:C4)",
	];
}

@interface HKIRKeyButton : UIButton
@property (nonatomic, copy) NSString *keyName;
@property (nonatomic, assign) BOOL repeatable;
@end

@implementation HKIRKeyButton
- (void)setHighlighted:(BOOL)highlighted
{
	[super setHighlighted:highlighted];
	[UIView animateWithDuration:0.12 delay:0 options:UIViewAnimationOptionAllowUserInteraction animations:^{
		self.transform = highlighted ? CGAffineTransformMakeScale(0.93, 0.93) : CGAffineTransformIdentity;
		self.alpha = highlighted ? 0.78 : 1.0;
	} completion:nil];
}
@end

@implementation HKIRRemoteController {
	BOOL _zh;
	dispatch_queue_t _txQueue;
	UIImpactFeedbackGenerator *_haptic;

	/* Compact status pill + detail cache */
	UIView *_statusDot;
	UILabel *_statusText;
	NSString *_lastProbeDetail;

	UISegmentedControl *_tabSeg;
	UIView *_panelHost;

	NSUInteger _stbPreset;

	/* AC state */
	NSInteger _acBrand; /* 0 = Gree, 1 = Coolix */
	NSInteger _acMode;  /* 0=auto, 1=cool, 2=dry, 3=fan, 4=heat */
	NSInteger _acTemp;  /* 16..30 */
	NSInteger _acFan;   /* 0..3 */
	BOOL _acSwing;
	UILabel *_acTempLabel;
	UILabel *_acSubLabel;
	UISegmentedControl *_acBrandSeg;
	NSArray<UIButton *> *_acModeButtons;
	UISegmentedControl *_acFanSeg;
	UISwitch *_acSwingSwitch;

	/* Long-press repeat */
	NSTimer *_repeatTimer;
	NSString *_repeatKey;
}

- (instancetype)initWithChinese:(BOOL)zh
{
	self = [super initWithNibName:nil bundle:nil];
	if (self) {
		_zh = zh;
		_txQueue = dispatch_queue_create("com.ioshyper.ir.tx", DISPATCH_QUEUE_SERIAL);
		_haptic = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
		_stbPreset = 0;
		_acBrand = 0;
		_acMode = 1;
		_acTemp = 26;
		_acFan = 0;
		_acSwing = YES;
		_lastProbeDetail = @"";
		self.title = zh ? @"红外遥控" : @"IR Remote";
	}
	return self;
}

- (void)dealloc
{
	[_repeatTimer invalidate];
	_repeatTimer = nil;
}

- (void)viewWillDisappear:(BOOL)animated
{
	[super viewWillDisappear:animated];
	[self stopRepeat];
}

- (NSString *)t:(NSString *)zh en:(NSString *)en
{
	return _zh ? zh : en;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;

	/* Clean nav bar actions: Camera Test + Hardware Info */
	UIBarButtonItem *camItem = [[UIBarButtonItem alloc]
	    initWithImage:[UIImage systemImageNamed:@"camera.metering.spot"]
	            style:UIBarButtonItemStylePlain
	           target:self
	           action:@selector(onTapCameraTest)];
	UIBarButtonItem *infoItem = [[UIBarButtonItem alloc]
	    initWithImage:[UIImage systemImageNamed:@"info.circle"]
	            style:UIBarButtonItemStylePlain
	           target:self
	           action:@selector(onShowHwSheet)];
	self.navigationItem.rightBarButtonItems = @[ infoItem, camItem ];

	UIScrollView *scroll = [UIScrollView new];
	scroll.translatesAutoresizingMaskIntoConstraints = NO;
	scroll.alwaysBounceVertical = YES;
	scroll.showsVerticalScrollIndicator = NO;
	[self.view addSubview:scroll];

	UIStackView *root = [UIStackView new];
	root.axis = UILayoutConstraintAxisVertical;
	root.spacing = 18;
	root.translatesAutoresizingMaskIntoConstraints = NO;
	[scroll addSubview:root];

	[NSLayoutConstraint activateConstraints:@[
		[scroll.topAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.topAnchor],
		[scroll.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor],
		[scroll.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor],
		[scroll.bottomAnchor constraintEqualToAnchor:self.view.bottomAnchor],

		[root.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor constant:12],
		[root.leadingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.leadingAnchor constant:20],
		[root.trailingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.trailingAnchor constant:-20],
		[root.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor constant:-28],
	]];

	/* 1. Minimal Apple-style status pill */
	UIView *pill = [UIView new];
	pill.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
	pill.layer.cornerRadius = 14;
	pill.translatesAutoresizingMaskIntoConstraints = NO;
	UITapGestureRecognizer *pillTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(onShowHwSheet)];
	[pill addGestureRecognizer:pillTap];

	_statusDot = [UIView new];
	_statusDot.backgroundColor = UIColor.systemOrangeColor;
	_statusDot.layer.cornerRadius = 4.5;
	_statusDot.translatesAutoresizingMaskIntoConstraints = NO;

	_statusText = [UILabel new];
	_statusText.font = [UIFont systemFontOfSize:13 weight:UIFontWeightMedium];
	_statusText.textColor = UIColor.secondaryLabelColor;
	_statusText.numberOfLines = 1;
	_statusText.lineBreakMode = NSLineBreakByTruncatingTail;
	_statusText.text = [self t:@"正在初始化红外硬件..." en:@"Checking IR hardware..."];
	_statusText.translatesAutoresizingMaskIntoConstraints = NO;

	UIImageView *chev = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"chevron.right"]];
	chev.tintColor = UIColor.tertiaryLabelColor;
	chev.contentMode = UIViewContentModeScaleAspectFit;
	chev.translatesAutoresizingMaskIntoConstraints = NO;

	[pill addSubview:_statusDot];
	[pill addSubview:_statusText];
	[pill addSubview:chev];
	[NSLayoutConstraint activateConstraints:@[
		[pill.heightAnchor constraintEqualToConstant:38],
		[_statusDot.leadingAnchor constraintEqualToAnchor:pill.leadingAnchor constant:14],
		[_statusDot.centerYAnchor constraintEqualToAnchor:pill.centerYAnchor],
		[_statusDot.widthAnchor constraintEqualToConstant:9],
		[_statusDot.heightAnchor constraintEqualToConstant:9],

		[_statusText.leadingAnchor constraintEqualToAnchor:_statusDot.trailingAnchor constant:9],
		[_statusText.centerYAnchor constraintEqualToAnchor:pill.centerYAnchor],
		[_statusText.trailingAnchor constraintEqualToAnchor:chev.leadingAnchor constant:-8],

		[chev.trailingAnchor constraintEqualToAnchor:pill.trailingAnchor constant:-12],
		[chev.centerYAnchor constraintEqualToAnchor:pill.centerYAnchor],
		[chev.widthAnchor constraintEqualToConstant:11],
		[chev.heightAnchor constraintEqualToConstant:13],
	]];
	[root addArrangedSubview:pill];

	/* 2. Device category bar */
	_tabSeg = [[UISegmentedControl alloc] initWithItems:@[
		[self t:@"小米电视" en:@"MiTV"],
		[self t:@"通用TV" en:@"TV"],
		[self t:@"机顶盒" en:@"STB"],
		[self t:@"空调" en:@"AC"],
	]];
	_tabSeg.selectedSegmentIndex = HKIRTabMiTV;
	[_tabSeg addTarget:self action:@selector(onTabChanged) forControlEvents:UIControlEventValueChanged];
	[root addArrangedSubview:_tabSeg];

	/* 3. Remote body host */
	_panelHost = [UIView new];
	_panelHost.translatesAutoresizingMaskIntoConstraints = NO;
	[root addArrangedSubview:_panelHost];

	[self rebuildPanel];
	[self runProbe];
}

/* ---- UI Factories ---- */

- (UIView *)makeCard:(CGFloat)radius
{
	UIView *v = [UIView new];
	v.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
	v.layer.cornerRadius = radius;
	v.translatesAutoresizingMaskIntoConstraints = NO;
	return v;
}

- (void)pin:(UIView *)child in:(UIView *)parent inset:(UIEdgeInsets)in
{
	[NSLayoutConstraint activateConstraints:@[
		[child.topAnchor constraintEqualToAnchor:parent.topAnchor constant:in.top],
		[child.leadingAnchor constraintEqualToAnchor:parent.leadingAnchor constant:in.left],
		[child.trailingAnchor constraintEqualToAnchor:parent.trailingAnchor constant:-in.right],
		[child.bottomAnchor constraintEqualToAnchor:parent.bottomAnchor constant:-in.bottom],
	]];
}

- (HKIRKeyButton *)makeCircleBtnWithSymbol:(NSString *)sym
                                      size:(CGFloat)d
                                     ptSz:(CGFloat)pt
                                       bg:(UIColor *)bg
                                     tint:(UIColor *)tint
                                      key:(NSString *)key
                               repeatable:(BOOL)rep
{
	HKIRKeyButton *b = [HKIRKeyButton buttonWithType:UIButtonTypeSystem];
	b.keyName = key;
	b.repeatable = rep;
	UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:pt weight:UIImageSymbolWeightSemibold];
	[b setImage:[UIImage systemImageNamed:sym withConfiguration:cfg] forState:UIControlStateNormal];
	b.tintColor = tint;
	b.backgroundColor = bg;
	b.layer.cornerRadius = d / 2.0;
	b.translatesAutoresizingMaskIntoConstraints = NO;
	[b.widthAnchor constraintEqualToConstant:d].active = YES;
	[b.heightAnchor constraintEqualToConstant:d].active = YES;
	[b addTarget:self action:@selector(onKeyTap:) forControlEvents:UIControlEventTouchUpInside];
	if (rep) {
		UILongPressGestureRecognizer *lp = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(onKeyLongPress:)];
		lp.minimumPressDuration = 0.35;
		[b addGestureRecognizer:lp];
	}
	return b;
}

- (HKIRKeyButton *)makeTileBtnWithSymbol:(NSString *)sym
                                   title:(NSString *)title
                                     key:(NSString *)key
                                   tint:(UIColor *)tint
                              repeatable:(BOOL)rep
{
	HKIRKeyButton *b = [HKIRKeyButton buttonWithType:UIButtonTypeSystem];
	b.keyName = key;
	b.repeatable = rep;
	b.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
	b.layer.cornerRadius = 18;
	b.translatesAutoresizingMaskIntoConstraints = NO;
	[b.heightAnchor constraintEqualToConstant:62].active = YES;

	UIStackView *sv = [UIStackView new];
	sv.axis = UILayoutConstraintAxisVertical;
	sv.alignment = UIStackViewAlignmentCenter;
	sv.spacing = 4;
	sv.userInteractionEnabled = NO;
	sv.translatesAutoresizingMaskIntoConstraints = NO;

	UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:17 weight:UIImageSymbolWeightMedium];
	UIImageView *iv = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:sym withConfiguration:cfg]];
	iv.tintColor = tint ?: UIColor.labelColor;
	UILabel *lb = [UILabel new];
	lb.text = title;
	lb.font = [UIFont systemFontOfSize:11.5 weight:UIFontWeightMedium];
	lb.textColor = UIColor.secondaryLabelColor;

	[sv addArrangedSubview:iv];
	[sv addArrangedSubview:lb];
	[b addSubview:sv];
	[NSLayoutConstraint activateConstraints:@[
		[sv.centerXAnchor constraintEqualToAnchor:b.centerXAnchor],
		[sv.centerYAnchor constraintEqualToAnchor:b.centerYAnchor],
	]];

	[b addTarget:self action:@selector(onKeyTap:) forControlEvents:UIControlEventTouchUpInside];
	if (rep) {
		UILongPressGestureRecognizer *lp = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(onKeyLongPress:)];
		lp.minimumPressDuration = 0.35;
		[b addGestureRecognizer:lp];
	}
	return b;
}

- (UIView *)buildDPadRing
{
	const CGFloat D = 216.0;
	const CGFloat C = 80.0;

	UIView *wrap = [UIView new];
	wrap.translatesAutoresizingMaskIntoConstraints = NO;
	[wrap.heightAnchor constraintEqualToConstant:D].active = YES;

	UIView *ring = [UIView new];
	ring.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
	ring.layer.cornerRadius = D / 2.0;
	ring.layer.shadowColor = UIColor.blackColor.CGColor;
	ring.layer.shadowOpacity = 0.08;
	ring.layer.shadowRadius = 14;
	ring.layer.shadowOffset = CGSizeMake(0, 6);
	ring.translatesAutoresizingMaskIntoConstraints = NO;
	[wrap addSubview:ring];

	[NSLayoutConstraint activateConstraints:@[
		[ring.centerXAnchor constraintEqualToAnchor:wrap.centerXAnchor],
		[ring.centerYAnchor constraintEqualToAnchor:wrap.centerYAnchor],
		[ring.widthAnchor constraintEqualToConstant:D],
		[ring.heightAnchor constraintEqualToConstant:D],
	]];

	HKIRKeyButton *up = [self makeCircleBtnWithSymbol:@"chevron.up" size:56 ptSz:20 bg:UIColor.clearColor tint:UIColor.labelColor key:@"up" repeatable:YES];
	HKIRKeyButton *dn = [self makeCircleBtnWithSymbol:@"chevron.down" size:56 ptSz:20 bg:UIColor.clearColor tint:UIColor.labelColor key:@"down" repeatable:YES];
	HKIRKeyButton *lt = [self makeCircleBtnWithSymbol:@"chevron.left" size:56 ptSz:20 bg:UIColor.clearColor tint:UIColor.labelColor key:@"left" repeatable:YES];
	HKIRKeyButton *rt = [self makeCircleBtnWithSymbol:@"chevron.right" size:56 ptSz:20 bg:UIColor.clearColor tint:UIColor.labelColor key:@"right" repeatable:YES];

	HKIRKeyButton *ok = [HKIRKeyButton buttonWithType:UIButtonTypeSystem];
	ok.keyName = @"ok";
	[ok setTitle:@"OK" forState:UIControlStateNormal];
	[ok setTitleColor:UIColor.labelColor forState:UIControlStateNormal];
	ok.titleLabel.font = [UIFont systemFontOfSize:17 weight:UIFontWeightSemibold];
	ok.backgroundColor = UIColor.tertiarySystemGroupedBackgroundColor;
	ok.layer.cornerRadius = C / 2.0;
	ok.layer.borderWidth = 1.0;
	ok.layer.borderColor = UIColor.separatorColor.CGColor;
	ok.translatesAutoresizingMaskIntoConstraints = NO;
	[ok addTarget:self action:@selector(onKeyTap:) forControlEvents:UIControlEventTouchUpInside];

	[ring addSubview:up];
	[ring addSubview:dn];
	[ring addSubview:lt];
	[ring addSubview:rt];
	[ring addSubview:ok];

	[NSLayoutConstraint activateConstraints:@[
		[up.centerXAnchor constraintEqualToAnchor:ring.centerXAnchor],
		[up.topAnchor constraintEqualToAnchor:ring.topAnchor constant:8],
		[dn.centerXAnchor constraintEqualToAnchor:ring.centerXAnchor],
		[dn.bottomAnchor constraintEqualToAnchor:ring.bottomAnchor constant:-8],
		[lt.centerYAnchor constraintEqualToAnchor:ring.centerYAnchor],
		[lt.leadingAnchor constraintEqualToAnchor:ring.leadingAnchor constant:8],
		[rt.centerYAnchor constraintEqualToAnchor:ring.centerYAnchor],
		[rt.trailingAnchor constraintEqualToAnchor:ring.trailingAnchor constant:-8],

		[ok.centerXAnchor constraintEqualToAnchor:ring.centerXAnchor],
		[ok.centerYAnchor constraintEqualToAnchor:ring.centerYAnchor],
		[ok.widthAnchor constraintEqualToConstant:C],
		[ok.heightAnchor constraintEqualToConstant:C],
	]];
	return wrap;
}

- (UIView *)buildVolumeRocker
{
	UIView *pill = [self makeCard:24];
	[pill.heightAnchor constraintEqualToConstant:136].active = YES;

	UIStackView *sv = [UIStackView new];
	sv.axis = UILayoutConstraintAxisVertical;
	sv.alignment = UIStackViewAlignmentCenter;
	sv.distribution = UIStackViewDistributionEqualCentering;
	sv.translatesAutoresizingMaskIntoConstraints = NO;
	[pill addSubview:sv];
	[self pin:sv in:pill inset:UIEdgeInsetsMake(10, 6, 10, 6)];

	HKIRKeyButton *vp = [self makeCircleBtnWithSymbol:@"plus" size:44 ptSz:19 bg:UIColor.clearColor tint:UIColor.labelColor key:@"vol+" repeatable:YES];
	UIImageView *mid = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"speaker.wave.2.fill"]];
	mid.tintColor = UIColor.tertiaryLabelColor;
	mid.contentMode = UIViewContentModeScaleAspectFit;
	[mid.heightAnchor constraintEqualToConstant:16].active = YES;
	HKIRKeyButton *vm = [self makeCircleBtnWithSymbol:@"minus" size:44 ptSz:19 bg:UIColor.clearColor tint:UIColor.labelColor key:@"vol-" repeatable:YES];

	[sv addArrangedSubview:vp];
	[sv addArrangedSubview:mid];
	[sv addArrangedSubview:vm];
	return pill;
}

- (void)onTabChanged
{
	[self stopRepeat];
	[self rebuildPanel];
}

- (void)rebuildPanel
{
	for (UIView *sub in _panelHost.subviews) {
		[sub removeFromSuperview];
	}

	UIStackView *body = [UIStackView new];
	body.axis = UILayoutConstraintAxisVertical;
	body.spacing = 18;
	body.translatesAutoresizingMaskIntoConstraints = NO;
	[_panelHost addSubview:body];
	[self pin:body in:_panelHost inset:UIEdgeInsetsZero];

	HKIRTab tab = (HKIRTab)_tabSeg.selectedSegmentIndex;

	if (tab == HKIRTabSTB) {
		NSArray<NSString *> *names = stb_preset_names(_zh);
		NSString *cur = names[_stbPreset % names.count];
		UIButton *pick = [UIButton buttonWithType:UIButtonTypeSystem];
		pick.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
		pick.layer.cornerRadius = 14;
		pick.contentHorizontalAlignment = UIControlContentHorizontalAlignmentFill;
		pick.translatesAutoresizingMaskIntoConstraints = NO;
		[pick.heightAnchor constraintEqualToConstant:44].active = YES;
		[pick addTarget:self action:@selector(onPickStbPreset) forControlEvents:UIControlEventTouchUpInside];

		UILabel *lbl = [UILabel new];
		lbl.text = [NSString stringWithFormat:@"%@ · %@", [self t:@"预设" en:@"Preset"], cur];
		lbl.font = [UIFont systemFontOfSize:14 weight:UIFontWeightMedium];
		lbl.textColor = UIColor.labelColor;
		lbl.translatesAutoresizingMaskIntoConstraints = NO;
		lbl.userInteractionEnabled = NO;

		UIImageView *icon = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"chevron.up.chevron.down"]];
		icon.tintColor = UIColor.systemBlueColor;
		icon.translatesAutoresizingMaskIntoConstraints = NO;
		icon.userInteractionEnabled = NO;

		[pick addSubview:lbl];
		[pick addSubview:icon];
		[NSLayoutConstraint activateConstraints:@[
			[lbl.leadingAnchor constraintEqualToAnchor:pick.leadingAnchor constant:16],
			[lbl.centerYAnchor constraintEqualToAnchor:pick.centerYAnchor],
			[lbl.trailingAnchor constraintLessThanOrEqualToAnchor:icon.leadingAnchor constant:-8],
			[icon.trailingAnchor constraintEqualToAnchor:pick.trailingAnchor constant:-14],
			[icon.centerYAnchor constraintEqualToAnchor:pick.centerYAnchor],
		]];
		[body addArrangedSubview:pick];
	}

	if (tab == HKIRTabMiTV || tab == HKIRTabTV || tab == HKIRTabSTB) {
		/* Row 1: Top circular controls (Power / Mute / Source or Home) */
		UIStackView *topRow = [UIStackView new];
		topRow.axis = UILayoutConstraintAxisHorizontal;
		topRow.distribution = UIStackViewDistributionEqualCentering;
		topRow.alignment = UIStackViewAlignmentCenter;
		topRow.layoutMarginsRelativeArrangement = YES;
		topRow.layoutMargins = UIEdgeInsetsMake(0, 18, 0, 18);

		HKIRKeyButton *pwr = [self makeCircleBtnWithSymbol:@"power" size:56 ptSz:22
		                                                bg:[UIColor.systemRedColor colorWithAlphaComponent:0.16]
		                                              tint:UIColor.systemRedColor key:@"power" repeatable:NO];
		HKIRKeyButton *mid = (tab == HKIRTabSTB)
		    ? [self makeCircleBtnWithSymbol:@"house.fill" size:56 ptSz:20
		                                 bg:UIColor.secondarySystemGroupedBackgroundColor
		                               tint:UIColor.labelColor key:@"home" repeatable:NO]
		    : [self makeCircleBtnWithSymbol:@"speaker.slash.fill" size:56 ptSz:20
		                                 bg:UIColor.secondarySystemGroupedBackgroundColor
		                               tint:UIColor.labelColor key:@"mute" repeatable:NO];
		HKIRKeyButton *src = (tab == HKIRTabSTB)
		    ? [self makeCircleBtnWithSymbol:@"line.3.horizontal" size:56 ptSz:20
		                                 bg:UIColor.secondarySystemGroupedBackgroundColor
		                               tint:UIColor.labelColor key:@"menu" repeatable:NO]
		    : [self makeCircleBtnWithSymbol:@"rectangle.portrait.and.arrow.right" size:56 ptSz:19
		                                 bg:UIColor.secondarySystemGroupedBackgroundColor
		                               tint:UIColor.labelColor key:@"source" repeatable:NO];
		[topRow addArrangedSubview:pwr];
		[topRow addArrangedSubview:mid];
		[topRow addArrangedSubview:src];
		[body addArrangedSubview:topRow];

		/* Row 2: Circular Apple Remote D-Pad */
		[body addArrangedSubview:[self buildDPadRing]];

		/* Row 3: Volume rocker (left) + 2x2 function tiles (right) */
		UIStackView *lower = [UIStackView new];
		lower.axis = UILayoutConstraintAxisHorizontal;
		lower.spacing = 12;
		lower.alignment = UIStackViewAlignmentFill;

		UIView *vol = [self buildVolumeRocker];
		[vol.widthAnchor constraintEqualToConstant:88].active = YES;

		UIStackView *grid = [UIStackView new];
		grid.axis = UILayoutConstraintAxisVertical;
		grid.spacing = 12;
		grid.distribution = UIStackViewDistributionFillEqually;

		UIStackView *r1 = [[UIStackView alloc] initWithArrangedSubviews:@[
			[self makeTileBtnWithSymbol:@"arrow.uturn.backward" title:[self t:@"返回" en:@"Back"] key:@"back" tint:UIColor.labelColor repeatable:NO],
			[self makeTileBtnWithSymbol:@"house" title:[self t:@"主页" en:@"Home"] key:@"home" tint:UIColor.labelColor repeatable:NO],
		]];
		r1.axis = UILayoutConstraintAxisHorizontal;
		r1.distribution = UIStackViewDistributionFillEqually;
		r1.spacing = 12;

		HKIRKeyButton *r2b = (tab == HKIRTabMiTV)
		    ? [self makeTileBtnWithSymbol:@"power.circle" title:[self t:@"长按关机" en:@"Hold Pwr"] key:@"power_long" tint:UIColor.systemOrangeColor repeatable:NO]
		    : (tab == HKIRTabTV
		        ? [self makeTileBtnWithSymbol:@"gearshape" title:[self t:@"设置" en:@"Settings"] key:@"settings" tint:UIColor.labelColor repeatable:NO]
		        : [self makeTileBtnWithSymbol:@"checkmark.circle" title:[self t:@"确认" en:@"OK"] key:@"ok" tint:UIColor.systemBlueColor repeatable:NO]);
		UIStackView *r2 = [[UIStackView alloc] initWithArrangedSubviews:@[
			[self makeTileBtnWithSymbol:@"line.3.horizontal" title:[self t:@"菜单" en:@"Menu"] key:@"menu" tint:UIColor.labelColor repeatable:NO],
			r2b,
		]];
		r2.axis = UILayoutConstraintAxisHorizontal;
		r2.distribution = UIStackViewDistributionFillEqually;
		r2.spacing = 12;

		[grid addArrangedSubview:r1];
		[grid addArrangedSubview:r2];
		[lower addArrangedSubview:vol];
		[lower addArrangedSubview:grid];
		[body addArrangedSubview:lower];
		return;
	}

	/* ---- AC Panel ---- */
	_acBrandSeg = [[UISegmentedControl alloc] initWithItems:@[
		[self t:@"格力 (Gree)" en:@"Gree"],
		[self t:@"美的 (Coolix)" en:@"Coolix"],
	]];
	_acBrandSeg.selectedSegmentIndex = _acBrand;
	[_acBrandSeg addTarget:self action:@selector(onAcChanged) forControlEvents:UIControlEventValueChanged];
	[body addArrangedSubview:_acBrandSeg];

	/* Temperature dial card */
	UIView *dialCard = [self makeCard:24];
	UIStackView *dialStack = [UIStackView new];
	dialStack.axis = UILayoutConstraintAxisVertical;
	dialStack.alignment = UIStackViewAlignmentCenter;
	dialStack.spacing = 10;
	dialStack.translatesAutoresizingMaskIntoConstraints = NO;
	[dialCard addSubview:dialStack];
	[self pin:dialStack in:dialCard inset:UIEdgeInsetsMake(20, 20, 20, 20)];

	_acSubLabel = [UILabel new];
	_acSubLabel.font = [UIFont systemFontOfSize:13 weight:UIFontWeightMedium];
	_acSubLabel.textColor = UIColor.secondaryLabelColor;
	[dialStack addArrangedSubview:_acSubLabel];

	UIStackView *tempRow = [UIStackView new];
	tempRow.axis = UILayoutConstraintAxisHorizontal;
	tempRow.alignment = UIStackViewAlignmentCenter;
	tempRow.spacing = 26;

	UIButton *minus = [self makeAcStepBtn:@"minus" action:@selector(onAcTempDown)];
	UIButton *plus = [self makeAcStepBtn:@"plus" action:@selector(onAcTempUp)];

	_acTempLabel = [UILabel new];
	_acTempLabel.font = [UIFont systemFontOfSize:54 weight:UIFontWeightLight];
	_acTempLabel.textColor = UIColor.labelColor;
	_acTempLabel.textAlignment = NSTextAlignmentCenter;
	[_acTempLabel.widthAnchor constraintGreaterThanOrEqualToConstant:110].active = YES;

	[tempRow addArrangedSubview:minus];
	[tempRow addArrangedSubview:_acTempLabel];
	[tempRow addArrangedSubview:plus];
	[dialStack addArrangedSubview:tempRow];
	[body addArrangedSubview:dialCard];

	/* Mode icon strip */
	NSArray<NSString *> *modeSyms = @[ @"sparkles", @"snowflake", @"drop.fill", @"wind", @"flame.fill" ];
	NSArray<NSString *> *modeNames = _zh ? @[ @"自动", @"制冷", @"除湿", @"送风", @"制热" ]
	                                     : @[ @"Auto", @"Cool", @"Dry", @"Fan", @"Heat" ];
	UIStackView *modeRow = [UIStackView new];
	modeRow.axis = UILayoutConstraintAxisHorizontal;
	modeRow.distribution = UIStackViewDistributionFillEqually;
	modeRow.spacing = 8;
	NSMutableArray<UIButton *> *mbtns = [NSMutableArray array];
	for (NSInteger i = 0; i < 5; i++) {
		UIButton *mb = [UIButton buttonWithType:UIButtonTypeSystem];
		mb.tag = i;
		mb.layer.cornerRadius = 14;
		mb.translatesAutoresizingMaskIntoConstraints = NO;
		[mb.heightAnchor constraintEqualToConstant:58].active = YES;
		[mb addTarget:self action:@selector(onTapAcMode:) forControlEvents:UIControlEventTouchUpInside];

		UIStackView *ms = [UIStackView new];
		ms.axis = UILayoutConstraintAxisVertical;
		ms.alignment = UIStackViewAlignmentCenter;
		ms.spacing = 3;
		ms.userInteractionEnabled = NO;
		ms.translatesAutoresizingMaskIntoConstraints = NO;
		UIImageView *mi = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:modeSyms[(NSUInteger)i]]];
		mi.tag = 101;
		mi.contentMode = UIViewContentModeScaleAspectFit;
		UILabel *ml = [UILabel new];
		ml.tag = 102;
		ml.text = modeNames[(NSUInteger)i];
		ml.font = [UIFont systemFontOfSize:11 weight:UIFontWeightMedium];
		[ms addArrangedSubview:mi];
		[ms addArrangedSubview:ml];
		[mb addSubview:ms];
		[NSLayoutConstraint activateConstraints:@[
			[ms.centerXAnchor constraintEqualToAnchor:mb.centerXAnchor],
			[ms.centerYAnchor constraintEqualToAnchor:mb.centerYAnchor],
		]];
		[mbtns addObject:mb];
		[modeRow addArrangedSubview:mb];
	}
	_acModeButtons = mbtns;
	[body addArrangedSubview:modeRow];

	/* Fan + Swing card */
	UIView *optCard = [self makeCard:18];
	UIStackView *optStack = [UIStackView new];
	optStack.axis = UILayoutConstraintAxisVertical;
	optStack.spacing = 12;
	optStack.translatesAutoresizingMaskIntoConstraints = NO;
	[optCard addSubview:optStack];
	[self pin:optStack in:optCard inset:UIEdgeInsetsMake(14, 16, 14, 16)];

	_acFanSeg = [[UISegmentedControl alloc] initWithItems:@[
		[self t:@"自动风" en:@"Auto"],
		[self t:@"低风" en:@"Low"],
		[self t:@"中风" en:@"Mid"],
		[self t:@"高风" en:@"High"],
	]];
	_acFanSeg.selectedSegmentIndex = _acFan;
	[_acFanSeg addTarget:self action:@selector(onAcChanged) forControlEvents:UIControlEventValueChanged];
	[optStack addArrangedSubview:_acFanSeg];

	UIStackView *swRow = [UIStackView new];
	swRow.axis = UILayoutConstraintAxisHorizontal;
	swRow.alignment = UIStackViewAlignmentCenter;
	UILabel *swL = [UILabel new];
	swL.text = [self t:@"上下扫风（格力）" en:@"Vertical Swing (Gree)"];
	swL.font = [UIFont systemFontOfSize:15 weight:UIFontWeightRegular];
	_acSwingSwitch = [UISwitch new];
	_acSwingSwitch.on = _acSwing;
	[_acSwingSwitch addTarget:self action:@selector(onAcChanged) forControlEvents:UIControlEventValueChanged];
	[swRow addArrangedSubview:swL];
	[swRow addArrangedSubview:_acSwingSwitch];
	[optStack addArrangedSubview:swRow];
	[body addArrangedSubview:optCard];

	/* Send ON / OFF pills */
	UIStackView *acBtns = [UIStackView new];
	acBtns.axis = UILayoutConstraintAxisHorizontal;
	acBtns.distribution = UIStackViewDistributionFillEqually;
	acBtns.spacing = 12;
	[acBtns addArrangedSubview:[self makeActionPill:[self t:@"开启 / 发送设定" en:@"Send ON"] bg:UIColor.systemBlueColor fg:UIColor.whiteColor action:@selector(onAcSendOn)]];
	[acBtns addArrangedSubview:[self makeActionPill:[self t:@"关闭空调" en:@"Power OFF"] bg:[UIColor.systemRedColor colorWithAlphaComponent:0.15] fg:UIColor.systemRedColor action:@selector(onAcSendOff)]];
	[body addArrangedSubview:acBtns];

	[self refreshAcUi];
}

- (UIButton *)makeAcStepBtn:(NSString *)sym action:(SEL)sel
{
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	UIImageSymbolConfiguration *cfg = [UIImageSymbolConfiguration configurationWithPointSize:20 weight:UIImageSymbolWeightSemibold];
	[b setImage:[UIImage systemImageNamed:sym withConfiguration:cfg] forState:UIControlStateNormal];
	b.tintColor = UIColor.labelColor;
	b.backgroundColor = UIColor.tertiarySystemFillColor;
	b.layer.cornerRadius = 24;
	b.translatesAutoresizingMaskIntoConstraints = NO;
	[b.widthAnchor constraintEqualToConstant:48].active = YES;
	[b.heightAnchor constraintEqualToConstant:48].active = YES;
	[b addTarget:self action:sel forControlEvents:UIControlEventTouchUpInside];
	return b;
}

- (UIButton *)makeActionPill:(NSString *)title bg:(UIColor *)bg fg:(UIColor *)fg action:(SEL)sel
{
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	[b setTitle:title forState:UIControlStateNormal];
	[b setTitleColor:fg forState:UIControlStateNormal];
	b.titleLabel.font = [UIFont systemFontOfSize:15 weight:UIFontWeightSemibold];
	b.backgroundColor = bg;
	b.layer.cornerRadius = 16;
	b.translatesAutoresizingMaskIntoConstraints = NO;
	[b.heightAnchor constraintEqualToConstant:50].active = YES;
	[b addTarget:self action:sel forControlEvents:UIControlEventTouchUpInside];
	return b;
}

- (void)refreshAcUi
{
	if (!_acTempLabel) return;
	_acTempLabel.text = [NSString stringWithFormat:@"%ld°", (long)_acTemp];
	NSArray<NSString *> *mNames = _zh ? @[ @"自动", @"制冷", @"除湿", @"送风", @"制热" ]
	                                  : @[ @"Auto", @"Cool", @"Dry", @"Fan", @"Heat" ];
	NSArray<NSString *> *fNames = _zh ? @[ @"自动风", @"低风", @"中风", @"高风" ]
	                                  : @[ @"Auto Fan", @"Low", @"Mid", @"High" ];
	_acSubLabel.text = [NSString stringWithFormat:@"%@ · %@ · %@",
	                    _acBrand == 0 ? [self t:@"格力" en:@"Gree"] : [self t:@"美的" en:@"Coolix"],
	                    mNames[(NSUInteger)_acMode], fNames[(NSUInteger)_acFan]];

	UIColor *activeTint = (_acMode == 4) ? UIColor.systemOrangeColor : UIColor.systemBlueColor;
	for (UIButton *mb in _acModeButtons) {
		BOOL sel = (mb.tag == _acMode);
		mb.backgroundColor = sel ? [activeTint colorWithAlphaComponent:0.18] : UIColor.secondarySystemGroupedBackgroundColor;
		UIImageView *iv = (UIImageView *)[mb viewWithTag:101];
		UILabel *lb = (UILabel *)[mb viewWithTag:102];
		iv.tintColor = sel ? activeTint : UIColor.secondaryLabelColor;
		lb.textColor = sel ? activeTint : UIColor.secondaryLabelColor;
	}
}

/* ---- Actions ---- */

- (void)onShowHwSheet
{
	NSString *msg = _lastProbeDetail.length
	    ? _lastProbeDetail
	    : [self t:@"点击下方「重新自检」获取 QUP1 SE0 硬件状态；相机测试请对准背面广角镜头旁红外窗。"
	           en:@"Tap Re-Probe for QUP1 SE0 status. Point a camera beside the rear ultrawide lens for Cam Test."];
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:[self t:@"红外硬件状态" en:@"IR Hardware Status"]
	                                                            message:msg
	                                                     preferredStyle:UIAlertControllerStyleAlert];
	[ac addAction:[UIAlertAction actionWithTitle:[self t:@"38kHz 相机测试（广角旁）" en:@"38kHz Cam Test"]
	                                       style:UIAlertActionStyleDefault
	                                     handler:^(UIAlertAction *a) {
		(void)a;
		[self onTapCameraTest];
	}]];
	[ac addAction:[UIAlertAction actionWithTitle:[self t:@"重新自检 (Probe)" en:@"Re-Probe"]
	                                       style:UIAlertActionStyleDefault
	                                     handler:^(UIAlertAction *a) {
		(void)a;
		[self runProbe];
	}]];
	[ac addAction:[UIAlertAction actionWithTitle:[self t:@"好" en:@"OK"]
	                                       style:UIAlertActionStyleCancel
	                                     handler:nil]];
	[self presentViewController:ac animated:YES completion:nil];
}

- (void)onTapCameraTest
{
	[_haptic impactOccurred];
	struct hakios_ir_frame f;
	memset(&f, 0, sizeof(f));
	f.carrier_hz = 38000u;
	f.count = 5u;
	f.durations_us[0] = 8000u;
	f.durations_us[1] = 4000u;
	f.durations_us[2] = 8000u;
	f.durations_us[3] = 4000u;
	f.durations_us[4] = 8000u;
	[self transmitFrame:&f
	         irtoolArgs:@[ @"raw", @"38000", @"8000", @"4000", @"8000", @"4000", @"8000" ]
	              label:[self t:@"38kHz 测试波（看广角旁）" en:@"38kHz Test"]];
}

- (void)onPickStbPreset
{
	NSArray<NSString *> *names = stb_preset_names(_zh);
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:[self t:@"选择机顶盒预设" en:@"Select STB Preset"]
	                                                            message:nil
	                                                     preferredStyle:UIAlertControllerStyleActionSheet];
	for (NSUInteger i = 0; i < names.count; i++) {
		[ac addAction:[UIAlertAction actionWithTitle:names[i]
		                                       style:UIAlertActionStyleDefault
		                                     handler:^(UIAlertAction *a) {
			(void)a;
			self->_stbPreset = i;
			[self rebuildPanel];
		}]];
	}
	[ac addAction:[UIAlertAction actionWithTitle:[self t:@"取消" en:@"Cancel"]
	                                       style:UIAlertActionStyleCancel
	                                     handler:nil]];
	[self presentViewController:ac animated:YES completion:nil];
}

- (void)onKeyTap:(HKIRKeyButton *)btn
{
	[self sendCurrentKey:btn.keyName];
}

- (void)onKeyLongPress:(UILongPressGestureRecognizer *)gr
{
	HKIRKeyButton *btn = (HKIRKeyButton *)gr.view;
	if (gr.state == UIGestureRecognizerStateBegan) {
		[self stopRepeat];
		_repeatKey = btn.keyName;
		[self sendCurrentKey:_repeatKey];
		__weak typeof(self) ws = self;
		_repeatTimer = [NSTimer scheduledTimerWithTimeInterval:0.18 repeats:YES block:^(NSTimer *t) {
			(void)t;
			typeof(self) s = ws;
			if (s && s->_repeatKey) {
				[s sendCurrentKey:s->_repeatKey];
			}
		}];
	} else if (gr.state == UIGestureRecognizerStateChanged) {
		CGPoint pt = [gr locationInView:btn];
		if (!CGRectContainsPoint(CGRectInset(btn.bounds, -16, -16), pt)) {
			[self stopRepeat];
		}
	} else {
		[self stopRepeat];
	}
}

- (void)stopRepeat
{
	[_repeatTimer invalidate];
	_repeatTimer = nil;
	_repeatKey = nil;
}

- (void)onTapAcMode:(UIButton *)sender
{
	[_haptic impactOccurred];
	_acMode = sender.tag;
	[self refreshAcUi];
}

- (void)onAcChanged
{
	_acBrand = _acBrandSeg.selectedSegmentIndex;
	_acFan = _acFanSeg.selectedSegmentIndex;
	_acSwing = _acSwingSwitch.isOn;
	if (_acBrand == 1 && _acTemp < 17) {
		_acTemp = 17;
	}
	[self refreshAcUi];
}

- (void)onAcTempDown
{
	[_haptic impactOccurred];
	NSInteger minT = (_acBrand == 1) ? 17 : 16;
	if (_acTemp > minT) {
		_acTemp--;
		[self refreshAcUi];
	}
}

- (void)onAcTempUp
{
	[_haptic impactOccurred];
	if (_acTemp < 30) {
		_acTemp++;
		[self refreshAcUi];
	}
}

- (void)onAcSendOn  { [self sendAcPower:YES]; }
- (void)onAcSendOff { [self sendAcPower:NO]; }

- (void)sendAcPower:(BOOL)powerOn
{
	[self onAcChanged];
	[_haptic impactOccurred];
	struct hakios_ir_frame f;
	bool ok = false;
	if (_acBrand == 0) {
		ok = ir_encode_ac_gree(&f, powerOn, (uint8_t)_acMode, (uint8_t)_acTemp, (uint8_t)_acFan, _acSwing);
	} else {
		ok = ir_encode_ac_coolix(&f, powerOn, (uint8_t)_acMode, (uint8_t)_acTemp, (uint8_t)_acFan);
	}
	if (!ok) {
		[self setStatusOk:NO text:[self t:@"空调指令编码失败" en:@"AC encode failed"]];
		return;
	}
	static NSString *const modeStrs[] = { @"auto", @"cool", @"dry", @"fan", @"heat" };
	NSMutableArray<NSString *> *args = [NSMutableArray arrayWithObjects:
	    @"ac", (_acBrand == 0 ? @"gree" : @"coolix"),
	    (powerOn ? @"on" : @"off"),
	    modeStrs[_acMode % 5],
	    [NSString stringWithFormat:@"%ld", (long)_acTemp],
	    [NSString stringWithFormat:@"%ld", (long)_acFan],
	    nil];
	if (_acBrand == 0) {
		[args addObject:(_acSwing ? @"1" : @"0")];
	}
	NSString *lbl = [NSString stringWithFormat:@"%@ %@ %ld°C",
	                 _acBrand == 0 ? [self t:@"格力" en:@"Gree"] : [self t:@"美的" en:@"Coolix"],
	                 powerOn ? [self t:@"开" en:@"ON"] : [self t:@"关" en:@"OFF"],
	                 (long)_acTemp];
	[self transmitFrame:&f irtoolArgs:args label:lbl];
}

- (void)sendCurrentKey:(NSString *)keyName
{
	if (!keyName.length) return;
	[_haptic impactOccurred];

	struct hakios_ir_frame f;
	bool ok = false;
	NSArray<NSString *> *args = nil;
	HKIRTab tab = (HKIRTab)_tabSeg.selectedSegmentIndex;
	const char *k = keyName.UTF8String;

	if (tab == HKIRTabMiTV) {
		if (strcmp(k, "power_long") == 0) {
			ok = ir_encode_mitv(&f, 0x3cu, 0xccu, 18u);
			args = @[ @"tv", @"power", @"18" ];
		} else {
			const struct ir_mitv_key *mk = ir_find_mitv_key(k);
			if (mk) {
				ok = ir_encode_mitv(&f, mk->addr, mk->cmd, mk->default_repeats);
				args = @[ @"tv", keyName ];
			}
		}
	} else if (tab == HKIRTabTV) {
		for (size_t i = 0; i < sizeof(k_lg_tv_keys) / sizeof(k_lg_tv_keys[0]); i++) {
			if (strcmp(k_lg_tv_keys[i].name, k) == 0) {
				uint8_t cmd = k_lg_tv_keys[i].cmd;
				ok = ir_encode_nec4(&f, 0x20u, 0xdfu, cmd, (uint8_t)~cmd, 1u);
				args = @[ @"nec", @"20", @"df",
				          [NSString stringWithFormat:@"%02x", cmd],
				          [NSString stringWithFormat:@"%02x", (uint8_t)~cmd] ];
				break;
			}
		}
	} else if (tab == HKIRTabSTB) {
		ok = ir_encode_stb_key(&f, (uint32_t)(_stbPreset + 1u), k, 1u);
		args = @[ @"box", [NSString stringWithFormat:@"%lu", (unsigned long)(_stbPreset + 1)], keyName ];
	}

	if (!ok || !args) {
		[self setStatusOk:NO text:[NSString stringWithFormat:@"%@: %@", [self t:@"未定义按键" en:@"Unknown key"], keyName]];
		return;
	}
	[self transmitFrame:&f irtoolArgs:args label:keyName];
}

/* ---- Unsandboxed /hakios/bin/irtool spawn helper (Seatbelt bypass for Preferences) ---- */

- (int)spawnIrtool:(NSArray<NSString *> *)args output:(NSString **)outText
{
	const char *bin = "/hakios/bin/irtool";
	int pfd[2];
	if (pipe(pfd) != 0) {
		if (outText) *outText = @"pipe() failed";
		return -1;
	}

	NSUInteger n = args.count;
	char **argv = calloc(n + 2, sizeof(char *));
	if (!argv) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	argv[0] = (char *)bin;
	for (NSUInteger i = 0; i < n; i++) {
		argv[i + 1] = strdup(args[i].UTF8String);
	}
	argv[n + 1] = NULL;

	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addclose(&fa, pfd[0]);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);
	posix_spawn_file_actions_addclose(&fa, pfd[1]);

	pid_t pid = 0;
	int rc = posix_spawn(&pid, bin, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(pfd[1]);
	for (NSUInteger i = 0; i < n; i++) {
		free(argv[i + 1]);
	}
	free(argv);

	if (rc != 0) {
		close(pfd[0]);
		if (outText) *outText = [NSString stringWithFormat:@"spawn irtool failed (%d)", rc];
		return -1;
	}

	NSMutableData *buf = [NSMutableData data];
	char chunk[1024];
	struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
	while (buf.length < 16384 && poll(&pf, 1, 3000) > 0) {
		ssize_t r = read(pfd[0], chunk, sizeof(chunk));
		if (r <= 0) break;
		[buf appendBytes:chunk length:(NSUInteger)r];
	}
	close(pfd[0]);

	int st = 0;
	(void)waitpid(pid, &st, 0);
	NSString *s = [[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding] ?: @"";
	s = [s stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
	if (outText) *outText = s;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : (WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}

- (void)setStatusOk:(BOOL)ok text:(NSString *)text
{
	_statusDot.backgroundColor = ok ? UIColor.systemGreenColor : UIColor.systemOrangeColor;
	_statusText.text = text;
}

- (void)runProbe
{
	__weak typeof(self) ws = self;
	dispatch_async(_txQueue, ^{
		int fd = open(HAKIOS_IR_DEV_PATH, O_RDWR);
		if (fd >= 0) {
			struct hakios_ir_probe pi;
			memset(&pi, 0, sizeof(pi));
			int prc = ioctl(fd, HAKIOS_IR_IOC_PROBE, &pi);
			struct hakios_ir_status st;
			memset(&st, 0, sizeof(st));
			(void)ioctl(fd, HAKIOS_IR_IOC_GET_STATUS, &st);
			close(fd);
			dispatch_async(dispatch_get_main_queue(), ^{
				typeof(self) s = ws;
				if (!s) return;
				if (prc == 0 && pi.step == 1u) {
					s->_lastProbeDetail = [NSString stringWithFormat:
					    @"QUP1 SE0 ready (direct)\nstep=%u mode=%u fw=%#x smmu=%u(b%u)\nclk=%uHz/%u g83=%#x g173=%#x/%#x\nsent=%u err=%u",
					    pi.step, pi.tx_mode, pi.fw_rev, pi.smmu_ok, pi.smmu_bank,
					    pi.clk_hz, pi.clk_div, pi.gpio83_cfg, pi.gpio173_cfg, pi.gpio173_io,
					    st.frames_sent, st.errors];
					[s setStatusOk:YES text:[s t:@"硬件就绪 · 发射窗在背面广角旁" en:@"IR Ready · Rear Ultrawide"]];
				} else {
					s->_lastProbeDetail = [NSString stringWithFormat:@"probe rc=%d step=%u err=%d", prc, pi.step, pi.last_errno];
					[s setStatusOk:NO text:[NSString stringWithFormat:@"Probe step=%u (err=%d)", pi.step, pi.last_errno]];
				}
			});
			return;
		}

		/* Sandboxed Preferences fallback -> unsandboxed /hakios/bin/irtool probe */
		NSString *out = nil;
		int rc = [self spawnIrtool:@[ @"probe" ] output:&out];
		dispatch_async(dispatch_get_main_queue(), ^{
			typeof(self) s = ws;
			if (!s) return;
			s->_lastProbeDetail = [NSString stringWithFormat:@"irtool probe (rc=%d):\n%@", rc, out ?: @"(empty)"];
			BOOL ok = (rc == 0 && [out containsString:@"step=1"]);
			[s setStatusOk:ok text:ok
			    ? [s t:@"硬件就绪 · 发射窗在背面广角旁" en:@"IR Ready · Rear Ultrawide"]
			    : (out.length ? out : [s t:@"红外硬件未就绪，点此查看详情" en:@"IR not ready, tap for info"])];
		});
	});
}

- (void)transmitFrame:(const struct hakios_ir_frame *)frame irtoolArgs:(NSArray<NSString *> *)args label:(NSString *)label
{
	struct hakios_ir_frame copy = *frame;
	__weak typeof(self) ws = self;
	dispatch_async(_txQueue, ^{
		int fd = open(HAKIOS_IR_DEV_PATH, O_RDWR);
		if (fd >= 0) {
			int rc = ioctl(fd, HAKIOS_IR_IOC_SEND, &copy);
			int e = errno;
			struct hakios_ir_status st;
			memset(&st, 0, sizeof(st));
			(void)ioctl(fd, HAKIOS_IR_IOC_GET_STATUS, &st);
			close(fd);
			dispatch_async(dispatch_get_main_queue(), ^{
				typeof(self) s = ws;
				if (!s) return;
				if (rc == 0) {
					[s setStatusOk:YES text:[NSString stringWithFormat:@"%@ · %u Hz (%u ms)",
					                         label, copy.carrier_hz, (st.last_tx_us + 500u) / 1000u]];
				} else {
					[s setStatusOk:NO text:[NSString stringWithFormat:@"%@ 失败: %s (err=%d)", label, strerror(e), st.last_errno]];
				}
			});
			return;
		}

		/* Sandboxed Preferences fallback -> unsandboxed /hakios/bin/irtool */
		NSString *out = nil;
		int rc = [self spawnIrtool:args output:&out];
		dispatch_async(dispatch_get_main_queue(), ^{
			typeof(self) s = ws;
			if (!s) return;
			if (rc == 0) {
				[s setStatusOk:YES text:[NSString stringWithFormat:@"✓ %@ (%u Hz)", label, copy.carrier_hz]];
			} else {
				s->_lastProbeDetail = [NSString stringWithFormat:@"irtool %@ (rc=%d):\n%@",
				                       [args componentsJoinedByString:@" "], rc, out ?: @"(empty)"];
				[s setStatusOk:NO text:[NSString stringWithFormat:@"✗ %@: %@", label, out.length ? out : @"failed"]];
			}
		});
	});
}

@end
