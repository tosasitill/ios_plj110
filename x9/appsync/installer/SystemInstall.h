// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

typedef void (^PLJ110InstallReply)(BOOL, NSError *);
typedef void (^PLJ110InstallProgress)(NSString *);
typedef void (^PLJ110MICompletion)(BOOL, NSArray *, id, NSError *);

@protocol PLJ110MIObject
- (instancetype)initWithBundleID:(NSString *)identifier;
- (instancetype)initWithLegacyOptionsDictionary:(NSDictionary *)options;
@end
@protocol PLJ110MIClient
+ (instancetype)installerWithProgressBlock:(id)progress;
- (void)installURL:(NSURL *)url identity:(id)identity targetingDomain:(NSUInteger)domain
       withOptions:(id)options returningResultInfo:(BOOL)info completion:(PLJ110MICompletion)completion;
@end

static NSString *PLJ110InstallMessage(BOOL ok, NSError *error) {
    if (ok) return @"安装完成，回到主屏幕即可看到。";
    if (!error) return @"系统未确认安装成功。";
    NSMutableString *message = [NSMutableString string];
    for (unsigned i = 0; error && i < 4; ++i) {
        [message appendFormat:@"%@%@（%@ %ld）", i ? @"\n" : @"", error.localizedDescription,
                              error.domain, (long)error.code];
        id cause = error.userInfo[NSUnderlyingErrorKey];
        error = [cause isKindOfClass:NSError.class] ? cause : nil;
    }
    return message;
}

static void PLJ110SystemInstallWithProgress(NSURL *url, NSString *identifier, PLJ110InstallProgress progress,
                                        PLJ110InstallReply reply, Class identityClass,
                                        Class optionsClass, Class clientClass) {
    id identity = nil, options = nil, client = nil;
    if ([identityClass instancesRespondToSelector:@selector(initWithBundleID:)] &&
        [optionsClass instancesRespondToSelector:@selector(initWithLegacyOptionsDictionary:)] &&
        [clientClass respondsToSelector:@selector(installerWithProgressBlock:)]) {
        identity = [(id<PLJ110MIObject>)[identityClass alloc] initWithBundleID:identifier];
        options = [(id<PLJ110MIObject>)[optionsClass alloc] initWithLegacyOptionsDictionary:
            @{@"ApplicationType": @"User", @"CFBundleIdentifier": identifier}];
        void (^onProgress)(NSDictionary *) = progress ? ^(NSDictionary *info) {
            NSString *status = [info isKindOfClass:NSDictionary.class] ? info[@"Status"] : nil;
            NSNumber *pct = [info isKindOfClass:NSDictionary.class] ? info[@"PercentComplete"] : nil;
            if (status.length) {
                progress(pct ? [NSString stringWithFormat:@"%@ (%@%%)", status, pct] : status);
            }
        } : nil;
        client = [(Class<PLJ110MIClient>)clientClass installerWithProgressBlock:onProgress];
    }
    SEL install = @selector(installURL:identity:targetingDomain:withOptions:returningResultInfo:completion:);
    if (!identity || !options || ![client respondsToSelector:install]) {
        reply(NO, [NSError errorWithDomain:@"PLJ110Installer" code:2 userInfo:
            @{NSLocalizedDescriptionKey: @"系统安装接口不可用。"}]);
        return;
    }
    if (progress) progress(@"已连接 installd，等待回应…");
    // MIInstallationDomainDefault. Keep the client alive through delivery.
    [(id<PLJ110MIClient>)client installURL:url identity:identity targetingDomain:1 withOptions:options
        returningResultInfo:NO completion:^(BOOL success, __unused NSArray *records,
                                            __unused id promise, NSError *error) {
            (void)client;
            reply(success && !error, error);
        }];
}

static __unused void PLJ110SystemInstall(NSURL *url, NSString *identifier, PLJ110InstallReply reply,
                            Class identityClass, Class optionsClass, Class clientClass) {
    PLJ110SystemInstallWithProgress(url, identifier, nil, reply, identityClass, optionsClass, clientClass);
}
