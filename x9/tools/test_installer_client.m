// Host-only mock of the 24A446 client. No mobile framework or install request.
#import "../appsync/installer/SystemInstall.h"
#include <assert.h>

@interface MockAppIdentity : NSObject
@end
@implementation MockAppIdentity
- (instancetype)initWithBundleID:(NSString *)identifier {
    assert([identifier isEqual:@"org.example.demo"]);
    return [super init];
}
@end

@interface MockInstallOptions : NSObject
@end
@implementation MockInstallOptions
- (instancetype)initWithLegacyOptionsDictionary:(NSDictionary *)options {
    assert([options[@"CFBundleIdentifier"] isEqual:@"org.example.demo"]);
    assert([options[@"ApplicationType"] isEqual:@"User"]);
    return [super init];
}
@end

static PLJ110MICompletion pending;
static BOOL unavailable;
@interface MockInstallerClient : NSObject <PLJ110MIClient>
@end
@implementation MockInstallerClient
+ (instancetype)installerWithProgressBlock:(id)progress {
    assert(!progress);
    return unavailable ? nil : [self new];
}
- (void)installURL:(NSURL *)url identity:(id)identity targetingDomain:(NSUInteger)domain
       withOptions:(id)options returningResultInfo:(BOOL)info completion:(PLJ110MICompletion)completion {
    assert(url.isFileURL && domain==1 && !info);
    assert([identity isKindOfClass:MockAppIdentity.class] && [options isKindOfClass:MockInstallOptions.class]);
    pending = [completion copy];
}
@end

int main(void) {
    @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:@"/mock/demo.ipa"];
        NSError *inner = [NSError errorWithDomain:@"test" code:42 userInfo:nil];
        NSError *error = [NSError errorWithDomain:@"mock" code:7 userInfo:@{NSUnderlyingErrorKey:inner}];
        assert([PLJ110InstallMessage(NO, error) containsString:@"test 42"]);
        for (int i=0; i<4; ++i) {
            __block unsigned replies = 0;
            unavailable = i==3;
            PLJ110SystemInstall(url, @"org.example.demo", ^(BOOL ok, NSError *err) {
                ++replies;
                assert(ok == (i==0));
                if (i==1) assert(err==error);
                if (i==3) assert(err.code==2);
            }, MockAppIdentity.class, MockInstallOptions.class, MockInstallerClient.class);
            if (!unavailable) {
                assert(!replies && pending);
                pending(i!=2, nil, nil, i==1 ? error : nil);
                pending = nil;
            }
            assert(replies==1);
        }
    }
    return 0;
}
