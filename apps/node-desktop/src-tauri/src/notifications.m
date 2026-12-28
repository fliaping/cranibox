#import <AppKit/AppKit.h>
#import <UserNotifications/UserNotifications.h>

// The system retains the notification but only weakly references its delegate.
typedef void (*ApprovalHandler)(const char *, const char *, const char *);
@interface CBApprovalDelegate : NSObject <UNUserNotificationCenterDelegate>
@property(nonatomic, assign) ApprovalHandler handler;
@end

@implementation CBApprovalDelegate
- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))complete {
    UNNotificationPresentationOptions options = UNNotificationPresentationOptionSound;
    if (@available(macOS 11.0, *)) {
        options |= UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList;
    } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        options |= UNNotificationPresentationOptionAlert;
#pragma clang diagnostic pop
    }
    complete(options);
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
 didReceiveNotificationResponse:(UNNotificationResponse *)response
         withCompletionHandler:(void (^)(void))complete {
    NSDictionary *data = response.notification.request.content.userInfo;
    NSString *action = response.actionIdentifier;
    if (data[@"kind"] && data[@"id"] && ![action isEqualToString:UNNotificationDismissActionIdentifier]) {
        self.handler([data[@"kind"] UTF8String], [data[@"id"] UTF8String], action.UTF8String);
    }
    complete();
}
@end

static CBApprovalDelegate *delegate;
// Only the main queue touches this list. A request may expire while the initial
// system permission dialog is open.
static NSMutableDictionary<NSString *, UNNotificationRequest *> *waiting;

static void attention(void) {
    dispatch_async(dispatch_get_main_queue(), ^{ [NSApp requestUserAttention:NSInformationalRequest]; });
}

static void deliver(UNNotificationRequest *request) {
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
        if (settings.authorizationStatus == UNAuthorizationStatusDenied) { attention(); return; }
        [center addNotificationRequest:request withCompletionHandler:^(NSError *error) {
            if (error) {
                NSLog(@"Approval notification failed: %@", error.localizedDescription);
                attention();
            }
        }];
    }];
}

void cb_notifications_setup(ApprovalHandler handler, const char *allow, const char *deny) {
    if (!NSBundle.mainBundle.bundleIdentifier) return; // Unbundled CLI/dev binary.
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    delegate = [CBApprovalDelegate new];
    waiting = [NSMutableDictionary dictionary];
    delegate.handler = handler;
    center.delegate = delegate;
    UNNotificationActionOptions auth = UNNotificationActionOptionAuthenticationRequired;
    NSArray *actions = @[
        [UNNotificationAction actionWithIdentifier:@"allow_once" title:@(allow) options:auth],
        [UNNotificationAction actionWithIdentifier:@"deny" title:@(deny) options:auth | UNNotificationActionOptionDestructive]
    ];
    UNNotificationCategory *category = [UNNotificationCategory categoryWithIdentifier:@"approval"
        actions:actions intentIdentifiers:@[] options:UNNotificationCategoryOptionNone];
    [center setNotificationCategories:[NSSet setWithObject:category]];
    [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert | UNAuthorizationOptionSound | UNAuthorizationOptionBadge
                        completionHandler:^(BOOL granted, NSError *error) {
        if (error) NSLog(@"Notification authorization failed: %@", error.localizedDescription);
        NSLog(@"CraniBox notification authorization granted=%d", granted);
        dispatch_async(dispatch_get_main_queue(), ^{
            for (UNNotificationRequest *request in waiting.allValues) deliver(request);
            waiting = nil;
        });
    }];
}

void cb_notify(const char *kind, const char *requestId, const char *title, const char *body, bool actionable) {
    @autoreleasepool {
        if (!delegate) { attention(); return; }
        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        content.title = @(title);
        content.body = @(body);
        content.sound = UNNotificationSound.defaultSound;
        content.userInfo = @{@"kind": @(kind), @"id": @(requestId)};
        if (actionable) content.categoryIdentifier = @"approval";
        NSString *key = [NSString stringWithFormat:@"%s:%s", kind, requestId];
        UNNotificationRequest *request = [UNNotificationRequest requestWithIdentifier:key content:content trigger:nil];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (waiting) waiting[key] = request;
            else deliver(request);
        });
    }
}

void cb_notification_remove(const char *key) {
    @autoreleasepool {
        if (!delegate) return;
        NSString *identifier = @(key);
        dispatch_async(dispatch_get_main_queue(), ^{
            [waiting removeObjectForKey:identifier];
            UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
            [center removePendingNotificationRequestsWithIdentifiers:@[identifier]];
            [center removeDeliveredNotificationsWithIdentifiers:@[identifier]];
        });
    }
}

void cb_badge(uint64_t count) {
    dispatch_async(dispatch_get_main_queue(), ^{
        NSApp.dockTile.badgeLabel = count ? [NSString stringWithFormat:@"%llu", count] : nil;
    });
}
