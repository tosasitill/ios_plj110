// SPDX-License-Identifier: MIT
// User-operated AVFoundation smoke app, not a service plug-in or installer.
#import <AVKit/AVKit.h>
#import <Photos/Photos.h>
#import <UIKit/UIKit.h>
#import "../record27.h"

@interface PLJ110PreviewView : UIView
@end
@implementation PLJ110PreviewView
+ (Class)layerClass { return AVCaptureVideoPreviewLayer.class; }
@end

@interface PLJ110Check : UIViewController
@end

@implementation PLJ110Check {
    PLJ110ForegroundCamera27 *_camera;
    PLJ110PreviewView *_preview;
    PLJ110CameraAsset27 *_asset;
    UILabel *_status;
    UISegmentedControl *_mode, *_lens;
    UISwitch *_mic;
    UIButton *_open, *_shutter, *_record, *_stop, *_show, *_save;
    BOOL _active, _pending, _recording, _saved, _saving;
    NSUInteger _generation;
}

- (UIButton *)button:(NSString *)title action:(SEL)action
{
    UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
    [b setTitle:title forState:UIControlStateNormal];
    [b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
    return b;
}

- (void)refresh
{
    BOOL ready = _active && !_pending && !_recording;
    _open.enabled = !_pending && !_recording && !_saving;
    _lens.enabled = _mode.enabled = _open.enabled;
    _shutter.enabled = _record.enabled = ready;
    _mic.enabled = !_pending && !_recording;
    _stop.enabled = _active || _pending || _recording;
    [_stop setTitle:_recording ? @"结束录像" : @"关闭相机" forState:UIControlStateNormal];
    _show.enabled = _asset && !_pending && !_recording && !_saving;
    _save.enabled = _show.enabled && !_saved;
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    NSURL *cache = [NSFileManager.defaultManager URLForDirectory:NSCachesDirectory inDomain:NSUserDomainMask
                    appropriateForURL:nil create:YES error:NULL];
    // Fresh app-private folder. Never enumerate Photos or store real captures on Mac.
    NSURL *directory = [[cache URLByAppendingPathComponent:@"CameraCheck" isDirectory:YES]
                        URLByAppendingPathComponent:NSUUID.UUID.UUIDString isDirectory:YES];
    if (directory && [NSFileManager.defaultManager createDirectoryAtURL:directory
                       withIntermediateDirectories:YES attributes:nil error:NULL])
        _camera = [[PLJ110ForegroundCamera27 alloc] initWithDirectory:directory];
    _camera.presentationRotationDegrees = 90;
    _preview = [PLJ110PreviewView new];
    _preview.backgroundColor = UIColor.blackColor;
    ((AVCaptureVideoPreviewLayer *)_preview.layer).videoGravity = AVLayerVideoGravityResizeAspect;
    [_preview.heightAnchor constraintGreaterThanOrEqualToConstant:128].active = YES;
    _lens = [[UISegmentedControl alloc] initWithItems:@[@"后摄",@"前摄"]];
    _lens.selectedSegmentIndex = 0;
    _mode = [[UISegmentedControl alloc] initWithItems:@[@"1080p30",@"1080p60",@"后摄 4K30"]];
    _mode.selectedSegmentIndex = 0;
    _mic = [UISwitch new];
    UILabel *micLabel = [UILabel new];
    micLabel.text = @"录制音频";
    micLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    _open = [self button:@"打开／切换" action:@selector(openCamera)];
    _shutter = [self button:@"拍照" action:@selector(shutter)];
    _record = [self button:@"录像" action:@selector(record)];
    _stop = [self button:@"关闭相机" action:@selector(stop)];
    _show = [self button:@"回看" action:@selector(show)];
    _save = [self button:@"存入照片" action:@selector(save)];
    _status = [UILabel new];
    _status.numberOfLines = 3;
    _status.text = _camera ? @"选择镜头和档位，再打开。未自动启动或向照片写入。" : @"无法建立 App 私有输出目录。";
    _status.font = [UIFont preferredFontForTextStyle:UIFontTextStyleFootnote];
    UIStackView *capture = [[UIStackView alloc] initWithArrangedSubviews:@[_open,_shutter,_record,_stop]];
    capture.distribution = UIStackViewDistributionFillEqually;
    UIStackView *controls = [[UIStackView alloc] initWithArrangedSubviews:@[micLabel,_mic,_show,_save]];
    controls.distribution = UIStackViewDistributionEqualSpacing;
    controls.alignment = UIStackViewAlignmentCenter;
    UIStackView *content = [[UIStackView alloc] initWithArrangedSubviews:@[_preview,_lens,_mode,capture,controls,_status]];
    content.axis = UILayoutConstraintAxisVertical;
    content.spacing = 8;
    content.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:content];
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[[content.topAnchor constraintEqualToAnchor:safe.topAnchor constant:8],
        [content.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-8],
        [content.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:12],
        [content.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-12]]];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(background:)
        name:UIApplicationDidEnterBackgroundNotification object:nil];
    [self refresh];
}

- (void)replaceAsset:(PLJ110CameraAsset27 *)asset
{
    if (_asset && ![_asset.url isEqual:asset.url])
        [NSFileManager.defaultManager removeItemAtURL:_asset.url error:NULL];
    _asset = asset;
    _saved = NO;
}

- (void)sessionStopped:(NSNotification *)note
{
    // Other sessions and intentionally closed/replaced sessions never retire
    // the current preview. UIKit always updates from the main queue.
    dispatch_async(dispatch_get_main_queue(), ^{
        AVCaptureVideoPreviewLayer *preview = (AVCaptureVideoPreviewLayer *)self->_preview.layer;
        if (note.object == preview.session) {
            [self closeCamera];
            self->_status.text = @"系统相机会话已停止。可重新选择档位打开。";
        }
    });
}

- (void)closeCamera
{
    AVCaptureVideoPreviewLayer *preview = (AVCaptureVideoPreviewLayer *)_preview.layer;
    if (preview.session)
        [NSNotificationCenter.defaultCenter removeObserver:self name:AVCaptureSessionDidStopRunningNotification
                                                      object:preview.session];
    ++_generation;
    [_camera close];
    preview.session = nil;
    _active = _pending = _recording = NO;
    [self refresh];
}

- (void)background:(NSNotification *)n
{
    (void)n;
    [self closeCamera];
    _status.text = @"相机已关闭。回到前台后可手动打开。";
}

- (void)afterConsent:(AVMediaType)kind action:(void (^)(BOOL))action
{
    AVAuthorizationStatus auth = [AVCaptureDevice authorizationStatusForMediaType:kind];
    if (auth != AVAuthorizationStatusNotDetermined) { action(auth==AVAuthorizationStatusAuthorized); return; }
    [AVCaptureDevice requestAccessForMediaType:kind completionHandler:^(BOOL granted){
        dispatch_async(dispatch_get_main_queue(),^{ action(granted); });
    }];
}

- (void)openCamera
{
    if (!_camera || _pending || _recording) return;
    AVCaptureDevicePosition position = _lens.selectedSegmentIndex ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack;
    CMVideoDimensions size = _mode.selectedSegmentIndex == 2 ? (CMVideoDimensions){3840,2160} : (CMVideoDimensions){1920,1080};
    int fps = _mode.selectedSegmentIndex == 1 ? 60 : 30;
    if (!PLJ110CameraModeEligible27(position,size,fps)) { _status.text = @"此镜头不支持所选分辨率。相机保持原档。"; return; }
    [self closeCamera];
    NSUInteger request = _generation;
    _pending = YES;
    [self refresh];
    void (^open)(BOOL) = ^(BOOL granted) {
        if (request != self->_generation) return;
        if (!granted) {
            self->_pending = NO;
            self->_status.text = @"相机未授权。可在系统设置打开相机访问。";
            [self refresh];
            return;
        }
        self->_status.text = @"等待系统返回第一帧…";
        [self->_camera openFacing:position size:size fps:fps completion:^(AVCaptureSession *session,NSError *error) {
            if (request != self->_generation) return;
            self->_pending = NO;
            self->_active = session != nil;
            AVCaptureVideoPreviewLayer *preview = (AVCaptureVideoPreviewLayer *)self->_preview.layer;
            preview.session = session;
            if (session) {
                [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(sessionStopped:)
                    name:AVCaptureSessionDidStopRunningNotification object:session];
                if (!session.isRunning) {
                    [self closeCamera];
                    self->_status.text = @"相机会话未持续运行。";
                    return;
                }
            }
            if ([preview.connection isVideoRotationAngleSupported:90]) preview.connection.videoRotationAngle = 90;
            self->_status.text = session ? [NSString stringWithFormat:@"%@ %dx%d/%d 已收到首帧，持续帧率未验收。",
                position == AVCaptureDevicePositionBack ? @"后摄" : @"前摄",size.width,size.height,fps] :
                [NSString stringWithFormat:@"没有首帧（%ld）：%@",(long)error.code,error.localizedDescription];
            [self refresh];
        }];
    };
    [self afterConsent:AVMediaTypeVideo action:^(BOOL granted) {
        // If selected, request mic access *before* starting the camera.
        // A first-time permission alert interrupts a running session.
        if (granted && self->_mic.on &&
            [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio] == AVAuthorizationStatusNotDetermined) {
            [self afterConsent:AVMediaTypeAudio action:^(BOOL mic) {
                if (request != self->_generation) return;
                if (!mic) [self->_mic setOn:NO animated:NO];
                open(YES);
            }];
        } else open(granted);
    }];
}

- (void)finished:(PLJ110CameraAsset27 *)asset error:(NSError *)error forRequest:(NSUInteger)generation
{
    if (generation != _generation) {
        if (asset) [NSFileManager.defaultManager removeItemAtURL:asset.url error:NULL];
        return;
    }
    _pending = _recording = NO;
    if (asset) [self replaceAsset:asset];
    _status.text = asset ? @"已保存到 App 私有目录。可回看或显式存入照片。" :
        [NSString stringWithFormat:@"未生成媒体（%ld）：%@",(long)error.code,error.localizedDescription];
    [self refresh];
}

- (void)shutter
{
    _pending = YES;
    [self refresh];
    NSUInteger request = _generation;
    [_camera takePhoto:^(PLJ110CameraAsset27 *asset,NSError *error) { [self finished:asset error:error forRequest:request]; }];
}

- (void)record
{
    BOOL mic = _mic.on;
    _pending = YES;
    [self refresh];
    NSUInteger request = _generation;
    void (^start)(BOOL) = ^(BOOL ok) {
        if (request != self->_generation) return;
        self->_pending = NO;
        if (!ok) { self->_status.text = @"未获麦克风授权，未开始录像。"; [self refresh]; return; }
        self->_recording = YES;
        self->_status.text = @"已请求录像。结束后检查是否生成有效文件。";
        [self refresh];
        [self->_camera beginRecordingWithAudio:mic completion:^(PLJ110CameraAsset27 *asset,NSError *error) {
            [self finished:asset error:error forRequest:request];
        }];
    };
    if (mic && [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio] == AVAuthorizationStatusNotDetermined) {
        [self closeCamera];
        _status.text = @"首次录音请先勾选音频，再打开相机授权。";
    } else if (mic) [self afterConsent:AVMediaTypeAudio action:start];
    else start(YES);
}

- (void)stop
{
    if (_recording) {
        _stop.enabled = NO;
        _status.text = @"正在结束录像…";
        [_camera endRecording];
    } else {
        [self closeCamera];
        _status.text = @"相机已关闭。";
    }
}

- (void)show
{
    if (!_asset) return;
    [self closeCamera];
    AVPlayerItem *item = _asset.playbackItem;
    if (item) {
        AVPlayerViewController *player = [AVPlayerViewController new];
        player.player = [AVPlayer playerWithPlayerItem:item];
        [self presentViewController:player animated:YES completion:nil];
        return; // User presses Play, no automatic audio.
    }
    UIImage *image = [UIImage imageWithContentsOfFile:_asset.url.path];
    if (!image) { _status.text = @"原生图像无法解码。"; return; }
    UIViewController *controller = [UIViewController new];
    UIImageView *photo = [[UIImageView alloc] initWithImage:image];
    photo.backgroundColor = UIColor.blackColor;
    photo.contentMode = UIViewContentModeScaleAspectFit;
    controller.view = photo;
    [self presentViewController:controller animated:YES completion:nil];
}

- (void)save
{
    PLJ110CameraAsset27 *asset = _asset;
    if (!asset || _saved) return;
    [self closeCamera];
    _saving = YES;
    [self refresh];
    [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelAddOnly handler:^(PHAuthorizationStatus status) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (status != PHAuthorizationStatusAuthorized) {
                self->_status.text = @"未获仅添加权限，保留 App 内原件。";
                self->_saving = NO;
                [self refresh];
                return;
            }
            [asset saveToPhotos:^(BOOL ok,NSError *error) {
                dispatch_async(dispatch_get_main_queue(),^{
                    if (self->_asset == asset) self->_saved = ok;
                    self->_saving = NO;
                    self->_status.text = ok ? @"照片确认已写入。请打开系统照片回看确认。" :
                        [NSString stringWithFormat:@"写入失败：%@",error.localizedDescription ?: @"未知错误"];
                    [self refresh];
                });
            }];
        });
    }];
}
@end

@interface PLJ110CameraCheckDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic) UIWindow *window;
@end
@implementation PLJ110CameraCheckDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options
{
    (void)application; (void)options;
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [PLJ110Check new];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc,char *argv[])
{
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(PLJ110CameraCheckDelegate.class)); }
}
