// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

typedef void (^X9InstallReply)(BOOL, NSError *);
typedef void (^X9InstallProgress)(NSString *);
typedef void (^X9MICompletion)(BOOL, NSArray *, id, NSError *);

@protocol X9MIObject
- (instancetype)initWithBundleID:(NSString *)identifier;
- (instancetype)initWithLegacyOptionsDictionary:(NSDictionary *)options;
@end
@protocol X9MIClient
+ (instancetype)installerWithProgressBlock:(id)progress;
- (void)installURL:(NSURL *)url identity:(id)identity targetingDomain:(NSUInteger)domain
       withOptions:(id)options returningResultInfo:(BOOL)info completion:(X9MICompletion)completion;
@end

static NSString *X9InstallMessage(BOOL ok, NSError *error) {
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

static void X9SystemInstallWithProgress(NSURL *url, NSString *identifier, X9InstallProgress progress,
                                        X9InstallReply reply, Class identityClass,
                                        Class optionsClass, Class clientClass) {
    id identity = nil, options = nil, client = nil;
    if ([identityClass instancesRespondToSelector:@selector(initWithBundleID:)] &&
        [optionsClass instancesRespondToSelector:@selector(initWithLegacyOptionsDictionary:)] &&
        [clientClass respondsToSelector:@selector(installerWithProgressBlock:)]) {
        identity = [(id<X9MIObject>)[identityClass alloc] initWithBundleID:identifier];
        options = [(id<X9MIObject>)[optionsClass alloc] initWithLegacyOptionsDictionary:
            @{@"ApplicationType": @"User", @"CFBundleIdentifier": identifier}];
        void (^onProgress)(NSDictionary *) = progress ? ^(NSDictionary *info) {
            NSString *status = [info isKindOfClass:NSDictionary.class] ? info[@"Status"] : nil;
            NSNumber *pct = [info isKindOfClass:NSDictionary.class] ? info[@"PercentComplete"] : nil;
            if (status.length) {
                progress(pct ? [NSString stringWithFormat:@"%@ (%@%%)", status, pct] : status);
            }
        } : nil;
        client = [(Class<X9MIClient>)clientClass installerWithProgressBlock:onProgress];
    }
    SEL install = @selector(installURL:identity:targetingDomain:withOptions:returningResultInfo:completion:);
    if (!identity || !options || ![client respondsToSelector:install]) {
        reply(NO, [NSError errorWithDomain:@"X9Installer" code:2 userInfo:
            @{NSLocalizedDescriptionKey: @"系统安装接口不可用。"}]);
        return;
    }
    if (progress) progress(@"已连接 installd，等待回应…");
    // MIInstallationDomainDefault. Keep the client alive through delivery.
    [(id<X9MIClient>)client installURL:url identity:identity targetingDomain:1 withOptions:options
        returningResultInfo:NO completion:^(BOOL success, __unused NSArray *records,
                                            __unused id promise, NSError *error) {
            (void)client;
            reply(success && !error, error);
        }];
}

static __unused void X9SystemInstall(NSURL *url, NSString *identifier, X9InstallReply reply,
                            Class identityClass, Class optionsClass, Class clientClass) {
    X9SystemInstallWithProgress(url, identifier, nil, reply, identityClass, optionsClass, clientClass);
}
