// SPDX-License-Identifier: MIT
// Keep the original IPA. Only the system installer decides whether to accept it.
// Sources of .ipa files: "Open in" / share from Safari or Files (they arrive in
// Documents/Inbox), the Files app's "On My iPhone > PLJ110 Installer" folder,
// the + button (document picker, imported as a copy), and a pasted http(s)
// link downloaded here, so Safari's download storage is not involved.
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import "IPAInfo.h"

@interface NSObject (PLJ110Install)
+ (id)defaultWorkspace;
- (BOOL)installApplication:(NSURL *)url withOptions:(NSDictionary *)options error:(NSError **)error;
@end

static NSString *documents(void) {
    return NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
}

// 24A446 LSApplicationWorkspace returns unimpErr even when its selector exists.
// MIInstallerClient replies asynchronously; its callback owns the staging copy.
#import "SystemInstall.h"

static void installIPA(NSString *ipa, PLJ110InstallProgress progress, PLJ110InstallReply reply) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *dir = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSError *error = nil;
    if (![fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:&error]) {
        reply(NO, error);
        return;
    }
    NSString *copy = [dir stringByAppendingPathComponent:@"install.ipa"];
    @try {
        if (progress) progress(@"正在准备安装包…");
        if ([fm copyItemAtPath:ipa toPath:copy error:&error]) {
            NSString *bundleID = PLJ110IPABundleIdentifier(copy, &error);
            if (bundleID) {
                NSURL *url = [NSURL fileURLWithPath:copy];
                PLJ110InstallReply finish = ^(BOOL ok, NSError *failure) {
                    [fm removeItemAtPath:dir error:NULL];
                    reply(ok, failure);
                };
                if (@available(iOS 27.0, *)) {
                    dlopen("/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation",
                           RTLD_NOW);
                    PLJ110SystemInstallWithProgress(url, bundleID, progress, finish,
                                                NSClassFromString(@"MIAppIdentity"),
                                                NSClassFromString(@"MIInstallOptions"),
                                                NSClassFromString(@"MIInstallerClient"));
                } else {
                    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
                    id ws = [objc_getClass("LSApplicationWorkspace") defaultWorkspace];
                    BOOL ok = [ws installApplication:url withOptions:@{@"ApplicationType": @"User",
                        @"CFBundleIdentifier": bundleID} error:&error];
                    finish(ok, error);
                }
                return;
            }
        }
    } @catch (NSException *e) {
        error = [NSError errorWithDomain:@"PLJ110Installer" code:1 userInfo:@{NSLocalizedDescriptionKey: e.reason ?: e.name}];
    }
    [fm removeItemAtPath:dir error:NULL];
    reply(NO, error);
}

// A name for a downloaded file: the server's suggestion, else the URL's last
// path component, always ending in .ipa and never escaping Documents.
static NSString *downloadName(NSURLResponse *response, NSURL *url) {
    NSString *name = response.suggestedFilename.lastPathComponent;
    if (!name.length || [name isEqual:@"Unknown"]) name = url.lastPathComponent;
    name = [name stringByReplacingOccurrencesOfString:@"/" withString:@"_"];
    if (!name.length || [name hasPrefix:@"."]) name = @"download.ipa";
    if (![name.pathExtension.lowercaseString isEqual:@"ipa"]) name = [name stringByAppendingPathExtension:@"ipa"];
    return name;
}

@interface PLJ110ListController : UITableViewController <UIDocumentPickerDelegate, NSURLSessionDownloadDelegate>
@property (nonatomic, strong) NSArray<NSString *> *files;
@property (nonatomic, strong) NSURLSession *session;
@property (nonatomic, strong) UIAlertController *progressAlert;
@end

@implementation PLJ110ListController

- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"PLJ110 安装器";
    self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
        initWithBarButtonSystemItem:UIBarButtonSystemItemAdd target:self action:@selector(pick)];
    self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc]
        initWithTitle:@"网址下载" style:UIBarButtonItemStylePlain target:self action:@selector(askURL)];
    self.refreshControl = [UIRefreshControl new];
    [self.refreshControl addTarget:self action:@selector(reload) forControlEvents:UIControlEventValueChanged];
    [self reload];
}

- (void)viewWillAppear:(BOOL)animated {
    [super viewWillAppear:animated];
    [self reload];
}

- (void)reload {
    NSMutableArray *found = [NSMutableArray array];
    NSFileManager *fm = NSFileManager.defaultManager;
    for (NSString *dir in @[documents(), [documents() stringByAppendingPathComponent:@"Inbox"]])
        for (NSString *name in [fm contentsOfDirectoryAtPath:dir error:NULL])
            if ([name.pathExtension.lowercaseString isEqual:@"ipa"])
                [found addObject:[dir stringByAppendingPathComponent:name]];
    [found sortUsingSelector:@selector(localizedStandardCompare:)];
    self.files = found;
    [self.tableView reloadData];
    [self.refreshControl endRefreshing];
}

- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)section {
    return self.files.count;
}

- (NSString *)tableView:(UITableView *)tv titleForFooterInSection:(NSInteger)section {
    return self.files.count ? @"点按安装，左滑删除文件。" :
        @"还没有 IPA。\n在 Safari 或「文件」里打开 .ipa，选择「共享 → PLJ110 安装器」；"
        @"或放进「文件 → 我的 iPhone → PLJ110 安装器」；或点右上角 + 选择文件；"
        @"或点左上角「网址下载」粘贴 .ipa 链接。";
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip {
    UITableViewCell *cell = [tv dequeueReusableCellWithIdentifier:@"f"] ?:
        [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"f"];
    NSString *path = self.files[ip.row];
    cell.textLabel.text = path.lastPathComponent;
    unsigned long long size = [[NSFileManager.defaultManager attributesOfItemAtPath:path error:NULL] fileSize];
    cell.detailTextLabel.text = [NSByteCountFormatter stringFromByteCount:(long long)size
                                                               countStyle:NSByteCountFormatterCountStyleFile];
    return cell;
}

- (void)tableView:(UITableView *)tv didSelectRowAtIndexPath:(NSIndexPath *)ip {
    [tv deselectRowAtIndexPath:ip animated:YES];
    NSString *path = self.files[ip.row];
    UIAlertController *ask = [UIAlertController alertControllerWithTitle:@"安装"
        message:path.lastPathComponent preferredStyle:UIAlertControllerStyleAlert];
    [ask addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    [ask addAction:[UIAlertAction actionWithTitle:@"安装" style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *a) {
        [self install:path];
    }]];
    [self presentViewController:ask animated:YES completion:nil];
}

- (void)tableView:(UITableView *)tv commitEditingStyle:(UITableViewCellEditingStyle)style forRowAtIndexPath:(NSIndexPath *)ip {
    if (style != UITableViewCellEditingStyleDelete) return;
    [NSFileManager.defaultManager removeItemAtPath:self.files[ip.row] error:NULL];
    [self reload];
}

- (void)install:(NSString *)path {
    UIAlertController *busy = [UIAlertController alertControllerWithTitle:@"正在安装…"
        message:path.lastPathComponent preferredStyle:UIAlertControllerStyleAlert];
    [self presentViewController:busy animated:YES completion:^{
        PLJ110InstallProgress progress = ^(NSString *status) {
            NSLog(@"[PLJ110 Installer] progress: %@", status);
            dispatch_async(dispatch_get_main_queue(), ^{
                busy.message = [NSString stringWithFormat:@"%@\n%@", path.lastPathComponent, status];
            });
        };
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            installIPA(path, progress, ^(BOOL ok, NSError *error) {
                NSLog(@"[PLJ110 Installer] install result=%d domain=%@ code=%ld", ok, error.domain, (long)error.code);
                NSString *message = PLJ110InstallMessage(ok, error);
                dispatch_async(dispatch_get_main_queue(), ^{
                    [busy dismissViewControllerAnimated:YES completion:^{
                        UIAlertController *done = [UIAlertController alertControllerWithTitle:ok ? @"成功" : @"失败"
                            message:message preferredStyle:UIAlertControllerStyleAlert];
                        [done addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
                        [self presentViewController:done animated:YES completion:nil];
                    }];
                });
            });
        });
    }];
}

#pragma mark - Download from URL (bypasses Safari's download storage)

- (void)askURL {
    UIAlertController *ask = [UIAlertController alertControllerWithTitle:@"从网址下载"
        message:@"粘贴 .ipa 的下载链接（http 或 https）" preferredStyle:UIAlertControllerStyleAlert];
    [ask addTextFieldWithConfigurationHandler:^(UITextField *field) {
        field.placeholder = @"https://example.com/app.ipa";
        field.keyboardType = UIKeyboardTypeURL;
        field.autocapitalizationType = UITextAutocapitalizationTypeNone;
        field.autocorrectionType = UITextAutocorrectionTypeNo;
        field.clearButtonMode = UITextFieldViewModeWhileEditing;
        NSURL *clip = UIPasteboard.generalPasteboard.hasURLs ? UIPasteboard.generalPasteboard.URL : nil;
        NSString *text = clip.absoluteString ?: (UIPasteboard.generalPasteboard.hasStrings ? UIPasteboard.generalPasteboard.string : nil);
        if ([text hasPrefix:@"http://"] || [text hasPrefix:@"https://"]) field.text = text;
    }];
    [ask addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel handler:nil]];
    [ask addAction:[UIAlertAction actionWithTitle:@"下载" style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *a) {
        NSString *text = [ask.textFields.firstObject.text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        NSURL *url = [NSURL URLWithString:text];
        if (![url.scheme.lowercaseString isEqual:@"http"] && ![url.scheme.lowercaseString isEqual:@"https"]) {
            [self showTitle:@"失败" message:@"不是 http/https 链接"];
            return;
        }
        [self download:url];
    }]];
    [self presentViewController:ask animated:YES completion:nil];
}

- (void)showTitle:(NSString *)title message:(NSString *)message {
    UIAlertController *done = [UIAlertController alertControllerWithTitle:title message:message
                                                           preferredStyle:UIAlertControllerStyleAlert];
    [done addAction:[UIAlertAction actionWithTitle:@"好" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:done animated:YES completion:nil];
}

- (void)download:(NSURL *)url {
    if (!self.session)
        self.session = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.defaultSessionConfiguration
                                                     delegate:self delegateQueue:NSOperationQueue.mainQueue];
    NSURLSessionDownloadTask *task = [self.session downloadTaskWithURL:url];
    self.progressAlert = [UIAlertController alertControllerWithTitle:@"正在下载…"
        message:url.lastPathComponent preferredStyle:UIAlertControllerStyleAlert];
    [self.progressAlert addAction:[UIAlertAction actionWithTitle:@"取消" style:UIAlertActionStyleCancel
                                                         handler:^(__unused UIAlertAction *a) { [task cancel]; }]];
    [self presentViewController:self.progressAlert animated:YES completion:nil];
    NSLog(@"[PLJ110 Installer] download %@", url);
    [task resume];
}

- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task
      didWriteData:(int64_t)bytes totalBytesWritten:(int64_t)written totalBytesExpectedToWrite:(int64_t)total {
    NSString *got = [NSByteCountFormatter stringFromByteCount:written countStyle:NSByteCountFormatterCountStyleFile];
    self.progressAlert.message = total > 0 ?
        [NSString stringWithFormat:@"%@ / %@（%d%%）", got,
            [NSByteCountFormatter stringFromByteCount:total countStyle:NSByteCountFormatterCountStyleFile],
            (int)(written * 100 / total)] : got;
}

// The temporary file disappears when this returns, so it is moved here.
- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task
    didFinishDownloadingToURL:(NSURL *)location {
    NSInteger status = [task.response isKindOfClass:NSHTTPURLResponse.class] ? ((NSHTTPURLResponse *)task.response).statusCode : 200;
    if (status < 200 || status >= 300) {
        objc_setAssociatedObject(task, "plj110err", [NSString stringWithFormat:@"服务器返回 HTTP %ld", (long)status], OBJC_ASSOCIATION_RETAIN);
        return;
    }
    NSString *dest = [documents() stringByAppendingPathComponent:downloadName(task.response, task.originalRequest.URL)];
    NSError *error = nil;
    [NSFileManager.defaultManager removeItemAtPath:dest error:NULL];
    if (![NSFileManager.defaultManager moveItemAtURL:location toURL:[NSURL fileURLWithPath:dest] error:&error])
        objc_setAssociatedObject(task, "plj110err", error.localizedDescription ?: @"保存失败", OBJC_ASSOCIATION_RETAIN);
    else
        objc_setAssociatedObject(task, "plj110dest", dest, OBJC_ASSOCIATION_RETAIN);
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    NSString *dest = objc_getAssociatedObject(task, "plj110dest");
    NSString *message = objc_getAssociatedObject(task, "plj110err") ?: error.localizedDescription;
    NSLog(@"[PLJ110 Installer] download done %@ error=%@", dest, message);
    UIAlertController *progress = self.progressAlert;
    self.progressAlert = nil;
    [self reload];
    void (^after)(void) = ^{
        if (error.code == NSURLErrorCancelled) return;
        if (!dest) { [self showTitle:@"下载失败" message:message ?: @"未知错误"]; return; }
        UIAlertController *ask = [UIAlertController alertControllerWithTitle:@"下载完成"
            message:dest.lastPathComponent preferredStyle:UIAlertControllerStyleAlert];
        [ask addAction:[UIAlertAction actionWithTitle:@"稍后" style:UIAlertActionStyleCancel handler:nil]];
        [ask addAction:[UIAlertAction actionWithTitle:@"安装" style:UIAlertActionStyleDefault handler:^(__unused UIAlertAction *a) {
            [self install:dest];
        }]];
        [self presentViewController:ask animated:YES completion:nil];
    };
    if (progress.presentingViewController) [progress dismissViewControllerAnimated:YES completion:after];
    else after();
}

- (void)pick {
    NSMutableArray<UTType *> *types = [NSMutableArray arrayWithObjects:UTTypeZIP, UTTypeData, nil];
    UTType *ipa = [UTType typeWithIdentifier:@"com.apple.itunes.ipa"];
    if (ipa) [types insertObject:ipa atIndex:0];
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc]
        initForOpeningContentTypes:types asCopy:YES];
    picker.delegate = self;
    [self presentViewController:picker animated:YES completion:nil];
}

- (void)documentPicker:(UIDocumentPickerViewController *)controller didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    for (NSURL *url in urls) {
        NSString *dest = [documents() stringByAppendingPathComponent:url.lastPathComponent];
        [NSFileManager.defaultManager removeItemAtPath:dest error:NULL];
        [NSFileManager.defaultManager copyItemAtURL:url toURL:[NSURL fileURLWithPath:dest] error:NULL];
    }
    [self reload];
}

@end

@interface PLJ110AppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@property (nonatomic, strong) PLJ110ListController *list;
@end

@implementation PLJ110AppDelegate

- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    [NSFileManager.defaultManager createDirectoryAtPath:documents() withIntermediateDirectories:YES attributes:nil error:NULL];
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.list = [[PLJ110ListController alloc] initWithStyle:UITableViewStyleInsetGrouped];
    self.window.rootViewController = [[UINavigationController alloc] initWithRootViewController:self.list];
    [self.window makeKeyAndVisible];
    return YES;
}

// "Open in" / share: the system has already copied the file into Documents/Inbox.
- (BOOL)application:(UIApplication *)app openURL:(NSURL *)url options:(NSDictionary *)options {
    if (url.isFileURL && ![url.path hasPrefix:documents()]) {
        NSString *dest = [documents() stringByAppendingPathComponent:url.lastPathComponent];
        [NSFileManager.defaultManager removeItemAtPath:dest error:NULL];
        BOOL scoped = [url startAccessingSecurityScopedResource];
        [NSFileManager.defaultManager copyItemAtURL:url toURL:[NSURL fileURLWithPath:dest] error:NULL];
        if (scoped) [url stopAccessingSecurityScopedResource];
    }
    [self.list reload];
    return YES;
}

@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(PLJ110AppDelegate.class));
    }
}
