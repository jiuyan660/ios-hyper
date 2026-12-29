/*
 * diag_vc.m -- On-device Diagnostics & Log Collector UI (0 PrivateFrameworks).
 *
 * Invokes setuid-root /hakios/bin/hakios-diag to collect Fingerprint (gfus_summary/qtee_sm8850),
 * Infrared (/dev/hakios-ir probe + dmesg), 2FA (redwood_anisetted /health), AWDL & CarPlay status,
 * with 1-tap Copy to Clipboard and iOS Share Sheet export.
 *
 * Copyright (c) 2026 Hyper-IOS contributors. MIT License.
 */
#import "diag_vc.h"

#include <errno.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

@implementation HKDiagController {
	BOOL _zh;
	BOOL _loadedOnce;
	UISegmentedControl *_secSeg;
	UILabel *_hintLabel;
	UITextView *_textView;
	UIButton *_refreshBtn;
	NSString *_lastOutput;
}

- (instancetype)initWithChinese:(BOOL)zh
{
	self = [super initWithNibName:nil bundle:nil];
	if (self) {
		_zh = zh;
		_lastOutput = @"";
		self.title = zh ? @"诊断与日志" : @"Diagnostics & Logs";
	}
	return self;
}

- (NSString *)t:(NSString *)zh en:(NSString *)en
{
	return _zh ? zh : en;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemGroupedBackgroundColor;

	UIStackView *root = [UIStackView new];
	root.axis = UILayoutConstraintAxisVertical;
	root.spacing = 12;
	root.translatesAutoresizingMaskIntoConstraints = NO;
	[self.view addSubview:root];

	[NSLayoutConstraint activateConstraints:@[
		[root.topAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.topAnchor constant:12],
		[root.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor constant:16],
		[root.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor constant:-16],
		[root.bottomAnchor constraintEqualToAnchor:self.view.safeAreaLayoutGuide.bottomAnchor constant:-12],
	]];

	_secSeg = [[UISegmentedControl alloc] initWithItems:@[
		[self t:@"全部" en:@"All"],
		[self t:@"指纹" en:@"FP"],
		[self t:@"红外" en:@"IR"],
		[self t:@"2FA/网络" en:@"2FA/Net"],
	]];
	_secSeg.selectedSegmentIndex = 0;
	[_secSeg addTarget:self action:@selector(onRefresh) forControlEvents:UIControlEventValueChanged];
	[root addArrangedSubview:_secSeg];

	UIStackView *btnRow = [UIStackView new];
	btnRow.axis = UILayoutConstraintAxisHorizontal;
	btnRow.distribution = UIStackViewDistributionFillEqually;
	btnRow.spacing = 8;

	_refreshBtn = [self makeBtn:[self t:@"重新采集" en:@"Refresh"] color:UIColor.systemBlueColor action:@selector(onRefresh)];
	UIButton *copyBtn = [self makeBtn:[self t:@"一键复制" en:@"Copy"] color:UIColor.systemGreenColor action:@selector(onCopy)];
	UIButton *shareBtn = [self makeBtn:[self t:@"分享导出" en:@"Share"] color:UIColor.systemIndigoColor action:@selector(onShare)];
	[btnRow addArrangedSubview:_refreshBtn];
	[btnRow addArrangedSubview:copyBtn];
	[btnRow addArrangedSubview:shareBtn];
	[root addArrangedSubview:btnRow];

	_hintLabel = [UILabel new];
	_hintLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
	_hintLabel.textColor = UIColor.secondaryLabelColor;
	_hintLabel.numberOfLines = 0;
	_hintLabel.text = [self t:@"采集时会自动同步摘要到 boot_b 离线日志（切回澎湃 OS 用工具箱 APK 也可读取）。"
	                       en:@"Summary is also mirrored to boot_b ring log for SwitchToIos APK."];
	[root addArrangedSubview:_hintLabel];

	_textView = [UITextView new];
	_textView.editable = NO;
	_textView.selectable = YES;
	_textView.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightRegular];
	_textView.backgroundColor = UIColor.secondarySystemGroupedBackgroundColor;
	_textView.textColor = UIColor.labelColor;
	_textView.layer.cornerRadius = 14;
	_textView.textContainerInset = UIEdgeInsetsMake(12, 10, 12, 10);
	_textView.text = [self t:@"正在采集诊断信息..." en:@"Collecting diagnostics..."];
	[root addArrangedSubview:_textView];
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	if (!_loadedOnce) {
		_loadedOnce = YES;
		[self onRefresh];
	}
}

- (UIButton *)makeBtn:(NSString *)title color:(UIColor *)bg action:(SEL)sel
{
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	[b setTitle:title forState:UIControlStateNormal];
	[b setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
	b.titleLabel.font = [UIFont systemFontOfSize:13.5 weight:UIFontWeightSemibold];
	b.backgroundColor = bg;
	b.layer.cornerRadius = 11;
	[b.heightAnchor constraintEqualToConstant:40].active = YES;
	[b addTarget:self action:sel forControlEvents:UIControlEventTouchUpInside];
	return b;
}

- (NSString *)sectionArg
{
	switch (_secSeg.selectedSegmentIndex) {
	case 1: return @"fp";
	case 2: return @"ir";
	case 3: return @"net";
	default: return @"all";
	}
}

- (void)onRefresh
{
	NSString *sec = [self sectionArg];
	_refreshBtn.enabled = NO;
	_textView.text = [self t:@"正在运行 /hakios/bin/hakios-diag..." en:@"Running /hakios/bin/hakios-diag..."];

	__weak typeof(self) ws = self;
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		NSString *out = [self runDiagWithSection:sec];
		dispatch_async(dispatch_get_main_queue(), ^{
			typeof(self) s = ws;
			if (!s) return;
			s->_refreshBtn.enabled = YES;
			s->_lastOutput = out ?: @"";
			s->_textView.text = s->_lastOutput;
		});
	});
}

- (NSString *)runDiagWithSection:(NSString *)sec
{
	const char *bin = "/hakios/bin/hakios-diag";
	if (access(bin, X_OK) != 0) {
		return [NSString stringWithFormat:@"Error: %s not found or not executable (errno=%d)", bin, errno];
	}
	int pfd[2];
	if (pipe(pfd) != 0) {
		return [NSString stringWithFormat:@"Error: pipe() failed (%d)", errno];
	}

	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addclose(&fa, pfd[0]);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], STDERR_FILENO);
	posix_spawn_file_actions_addclose(&fa, pfd[1]);

	char secBuf[16];
	strlcpy(secBuf, sec.UTF8String, sizeof(secBuf));
	char *argv[] = { (char *)bin, "--section", secBuf, "--to-console", NULL };

	pid_t pid = 0;
	int rc = posix_spawn(&pid, bin, &fa, NULL, argv, environ);
	posix_spawn_file_actions_destroy(&fa);
	close(pfd[1]);
	if (rc != 0) {
		close(pfd[0]);
		return [NSString stringWithFormat:@"Error: posix_spawn(%s) failed (%d)", bin, rc];
	}

	NSMutableData *data = [NSMutableData data];
	char chunk[4096];
	struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
	while (data.length < 512 * 1024 && poll(&pf, 1, 5000) > 0) {
		ssize_t n = read(pfd[0], chunk, sizeof(chunk));
		if (n <= 0) {
			break;
		}
		[data appendBytes:chunk length:(NSUInteger)n];
	}
	close(pfd[0]);
	int st = 0;
	(void)waitpid(pid, &st, 0);

	NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
	if (!text) {
		text = [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
	}
	return text.length ? text : @"(no output)";
}

- (void)onCopy
{
	if (_lastOutput.length == 0) {
		return;
	}
	UIPasteboard.generalPasteboard.string = _lastOutput;
	_hintLabel.text = [NSString stringWithFormat:@"✓ %@ (%lu %@)",
	                   [self t:@"已复制到剪贴板" en:@"Copied to clipboard"],
	                   (unsigned long)_lastOutput.length,
	                   [self t:@"字符" en:@"chars"]];
	_hintLabel.textColor = UIColor.systemGreenColor;
}

- (void)onShare
{
	if (_lastOutput.length == 0) {
		return;
	}
	UIActivityViewController *avc = [[UIActivityViewController alloc] initWithActivityItems:@[ _lastOutput ]
	                                                                  applicationActivities:nil];
	avc.popoverPresentationController.sourceView = self.view;
	avc.popoverPresentationController.sourceRect = CGRectMake(self.view.bounds.size.width / 2, 80, 1, 1);
	[self presentViewController:avc animated:YES completion:nil];
}

@end
