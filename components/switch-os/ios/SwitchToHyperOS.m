/*
 * SwitchToHyperOS.m — Minimal native arm64e UIKit app (0 PrivateFrameworks) to reboot straight
 * from iOS 27 into HyperOS via /hakios/bin/hakios-reboot-hyperos.
 */
#import <UIKit/UIKit.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;

@interface HKSwitchVC : UIViewController
@end

@implementation HKSwitchVC {
	BOOL _presented;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor colorWithRed:0.05 green:0.07 blue:0.10 alpha:1.0];
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	if (_presented) {
		return;
	}
	_presented = YES;

	UIAlertController *ac = [UIAlertController
	    alertControllerWithTitle:@"切回澎湃 OS"
	                     message:@"手机将立即重启并跳过启动菜单直接进入澎湃 OS。"
	              preferredStyle:UIAlertControllerStyleAlert];

	[ac addAction:[UIAlertAction actionWithTitle:@"取消"
	                                       style:UIAlertActionStyleCancel
	                                     handler:^(UIAlertAction *a) {
		(void)a;
		exit(0);
	}]];

	[ac addAction:[UIAlertAction actionWithTitle:@"立即切回澎湃 OS"
	                                       style:UIAlertActionStyleDestructive
	                                     handler:^(UIAlertAction *a) {
		(void)a;
		pid_t pid = 0;
		char *argv[] = { "/hakios/bin/hakios-reboot-hyperos", NULL };
		int rc = posix_spawn(&pid, argv[0], NULL, NULL, argv, environ);
		if (rc == 0) {
			int st = 0;
			(void)waitpid(pid, &st, 0);
		}
		UIAlertController *err = [UIAlertController
		    alertControllerWithTitle:@"切换失败"
		                     message:[NSString stringWithFormat:@"无法执行 %s (rc=%d)", argv[0], rc]
		              preferredStyle:UIAlertControllerStyleAlert];
		[err addAction:[UIAlertAction actionWithTitle:@"确定"
		                                        style:UIAlertActionStyleDefault
		                                      handler:^(UIAlertAction *b) {
			(void)b;
			exit(1);
		}]];
		[self presentViewController:err animated:YES completion:nil];
	}]];

	[self presentViewController:ac animated:YES completion:nil];
}
@end

@interface HKSwitchAppDelegate : UIResponder <UIApplicationDelegate>
@property (strong, nonatomic) UIWindow *window;
@end

@implementation HKSwitchAppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions
{
	(void)application;
	(void)launchOptions;
	self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
	self.window.rootViewController = [HKSwitchVC new];
	[self.window makeKeyAndVisible];
	return YES;
}
@end

int
main(int argc, char *argv[])
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([HKSwitchAppDelegate class]));
	}
}
