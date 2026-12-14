// SPDX-License-Identifier: MIT
#import "export27.h"
#if TARGET_OS_IOS
#import <Photos/Photos.h>

void X9AddExportToPhotos27(NSURL *url, void (^done)(BOOL, NSError *))
{
    NSString *ext = url.pathExtension.lowercaseString;
    BOOL video = [ext isEqualToString:@"mov"];
    NSNumber *regular = nil;
    if (!url.isFileURL || (!video && ![ext isEqualToString:@"heic"]) ||
        ![url getResourceValue:&regular forKey:NSURLIsRegularFileKey error:NULL] || !regular.boolValue) {
        done(NO, [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadInvalidFileNameError userInfo:nil]);
        return;
    }
    NSString *purpose = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSPhotoLibraryAddUsageDescription"];
    if (!purpose.length ||
        [PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelAddOnly] != PHAuthorizationStatusAuthorized) {
        done(NO, [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileWriteNoPermissionError userInfo:nil]);
        return;
    }
    [PHPhotoLibrary.sharedPhotoLibrary performChanges:^{
        PHAssetCreationRequest *request = [PHAssetCreationRequest creationRequestForAsset];
        [request addResourceWithType:video ? PHAssetResourceTypeVideo : PHAssetResourceTypePhoto
                             fileURL:url options:nil];
    } completionHandler:done];
}
#endif
